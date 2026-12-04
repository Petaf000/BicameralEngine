// gpu_cell_page_store_test.cpp — セルのページの器を GPU で回して CPU の参照(sim/cell_page_store.h)とビット単位で比べる(T-1539・ADR-0593)。
// shaders/sim/cell_page_store.hlsl の 1 つの段(返す → 見出しと密な並び → 取る を前置和の共通の部品で並べて回す 8 つのパス。T-1540・ADR-0601)と
// CpsFill(試験の書く段)を、決まった種の乱数の要求で 60 段。CPU の参照は 1 スレッドでページの番号の順に回す(T-1539 の GPU の段と同じ順)。
// 場面は 2 つ: プール 64 ページ(前置和のグループ 1 つ)と 3000 ページ(グループ 3 つ = グループの始まりをまたぐ順位・容量が尽きる段)。
// 確かめる(合わなければ終了コード 1。ctest の gpu_cell_page_store):
//   - 見出し + 密な並びと疎なフィールドの置き場の束が、10 段ごとに CPU とビット単位で同じ
//   - スリープしたページ(初めに 8 枚)の見出し・密な並び・フィールドのページが最後まで変わらない
//   - GPU から読み戻した像のセーブポイントを新しい器に戻して GPU に写し、元と同じ要求を 20 段当てて元と同じ
//   - 押す物質の流れ(T-1561・D-741): 段の前に CpsPushFlowQuiet(GPU)/ AddPushFlowReleases(CPU)で止まったページに返す要求を足す。
//     CpsFill が止まる / 動くページを混ぜて書くので、返す要求の違いは像の違いとして上の比べに出る。返した数が 0 でないことも確かめる
// 走らせ方: `job.py test -Filter gpu_cell_page_store` / `job.py run -Preset release -Exe gpu_cell_page_store_test`
#include <algorithm>
#include <cstring>
#include <expected>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "core/aliases.h"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"
#include "sim/cell_page_store.h"

using namespace bicameral;
using namespace bicameral::cell_page;
using sim::CellPageStore;
using sim::CellPageStoreSizes;

namespace {

    constexpr uint32_t ASLEEP_PAGES = 8;  // 0〜7 番はスリープ(要求を出さない)
    constexpr uint32_t UAV_COUNT = 4;
    constexpr uint32_t APPLY_THREADS = 64;  // cell_page_store.hlsl の CPS_APPLY_THREADS
    constexpr uint32_t ROOT_CONSTANTS = 2;

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        Log(Channel::Gpu, condition ? Level::Info : Level::Error, "{} {}", condition ? "OK  " : "FAILED", text);
        if (!condition)
            ++failureCount;
    }

    // 場面(プールの大きさとフィールドの容量)
    struct Scene {
        const char* name = "";
        CellPageStoreSizes sizes;
    };

    Scene SmallScene() {
        Scene scene{.name = "64 ページ"};
        scene.sizes.poolPages = 64;
        scene.sizes.fieldCapacity[CPS_FIELD_BOUNDARY_FRACTION] = 20;
        scene.sizes.fieldCapacity[CPS_FIELD_MINUS_FACE_SPEED] = 36;
        scene.sizes.fieldCapacity[CPS_FIELD_PUSH_FLOW] = 24;
        return scene;
    }

    Scene WideScene() {
        Scene scene{.name = "3000 ページ"};
        scene.sizes.poolPages = 3000;
        scene.sizes.fieldCapacity[CPS_FIELD_BOUNDARY_FRACTION] = 700;
        scene.sizes.fieldCapacity[CPS_FIELD_MINUS_FACE_SPEED] = 1600;
        scene.sizes.fieldCapacity[CPS_FIELD_PUSH_FLOW] = 900;
        return scene;
    }

    // --- CPU の写し: CpsFill と同じ値を書く ---
    void FillCpu(CellPageStore& store, uint32_t seed) {
        for (uint32_t page = 0; page < store.PoolPages(); ++page) {
            const uint32_t flags = store.SideWord(page, CP_H_FLAGS);
            if ((flags & CP_FLAG_IN_USE) == 0 || (flags & CP_FLAG_ASLEEP) != 0)
                continue;

            for (uint32_t word = CP_HEADER_WORDS; word < CP_SIDE_WORDS; ++word)
                store.SetSideWord(page, word, CpsFillValue(seed, page, word, 0xFFu));
            for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
                for (uint32_t word = 0; word < CpsFieldPageWords(field); ++word)
                    store.SetFieldWord(field, page, word, CpsFillFieldValue(seed, page, word, field));
            }
        }
    }

    struct Random {
        uint64_t state = 0x0F1E2D3C4B5A6978ull;
        uint32_t Next() {
            state = state * 6364136223846793005ull + 1442695040888963407ull;
            return static_cast<uint32_t>(state >> 33);
        }
    };

    std::vector<uint32_t> RandomRequests(Random& random, uint32_t poolPages) {
        std::vector<uint32_t> requests(poolPages, 0);
        for (uint32_t page = ASLEEP_PAGES; page < poolPages; ++page) {
            const uint32_t roll = random.Next() % 100;
            const uint32_t field = random.Next() % CPS_FIELD_COUNT;
            if (roll < 3)
                requests[page] = CPS_REQUEST_FREE_PAGE;
            else if (roll < 8)
                requests[page] = CPS_REQUEST_USE_PAGE | (1u << (CPS_REQUEST_TAKE_SHIFT + field));
            else if (roll < 35)
                requests[page] = 1u << (CPS_REQUEST_TAKE_SHIFT + field);
            else if (roll < 55)
                requests[page] = 1u << (CPS_REQUEST_RELEASE_SHIFT + field);
        }

        return requests;
    }

    // --- GPU ---
    struct Context {
        ID3D12Device5* device = nullptr;
        gpu::ImmediateQueue* queue = nullptr;
        ComPtr<ID3D12RootSignature> rootSignature;
        gpu::RootSignatureLayout layout;
        // 1 つの段のパス(cell_page_store.hlsl の頭の順)
        ComPtr<ID3D12PipelineState> releaseScan;
        ComPtr<ID3D12PipelineState> releaseGrant;
        ComPtr<ID3D12PipelineState> releaseApply;
        ComPtr<ID3D12PipelineState> side;
        ComPtr<ID3D12PipelineState> takeScan;
        ComPtr<ID3D12PipelineState> takeGrant;
        ComPtr<ID3D12PipelineState> takeApply;
        ComPtr<ID3D12PipelineState> takeClear;
        ComPtr<ID3D12PipelineState> fill;
        ComPtr<ID3D12PipelineState> pushFlowQuiet;  // 押す物質の流れが止まったページに返す要求を足す(段の前)
    };

    struct World {
        CellPageStoreSizes sizes;
        ComPtr<ID3D12Resource> side;
        ComPtr<ID3D12Resource> bundle;
        ComPtr<ID3D12Resource> requests;
        ComPtr<ID3D12Resource> scan;
        uint64_t sideBytes = 0;
        uint64_t bundleBytes = 0;
    };

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = UAV_COUNT, .rootConstantCount = ROOT_CONSTANTS};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        const auto load = [&](const char* name) -> std::expected<ComPtr<ID3D12PipelineState>, std::string> {
            const auto bytecode = gpu::LoadShader(name);
            if (!bytecode)
                return std::unexpected(bytecode.error());

            auto pipeline = gpu::CreateComputePipeline(device, context.rootSignature.Get(), *bytecode);
            if (!pipeline)
                return std::unexpected(std::string("パイプラインを作れない: ") + name);

            return pipeline;
        };

        const std::pair<const char*, ComPtr<ID3D12PipelineState>*> pipelines[] = {
            {"sim/cell_page_store_release_scan.cso", &context.releaseScan},
            {"sim/cell_page_store_release_grant.cso", &context.releaseGrant},
            {"sim/cell_page_store_release_apply.cso", &context.releaseApply},
            {"sim/cell_page_store_side.cso", &context.side},
            {"sim/cell_page_store_take_scan.cso", &context.takeScan},
            {"sim/cell_page_store_take_grant.cso", &context.takeGrant},
            {"sim/cell_page_store_take_apply.cso", &context.takeApply},
            {"sim/cell_page_store_take_clear.cso", &context.takeClear},
            {"sim/cell_page_store_fill.cso", &context.fill},
            {"sim/cell_page_store_push_flow_quiet.cso", &context.pushFlowQuiet},
        };
        for (const auto& [name, target] : pipelines) {
            auto pipeline = load(name);
            if (!pipeline)
                return std::unexpected(pipeline.error());

            *target = *pipeline;
        }

        return context;
    }

    bool Upload(Context& context, ID3D12Resource* target, std::span<const std::byte> bytes) {
        const ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(context.device, bytes);
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!upload || list == nullptr)
            return false;

        list->CopyBufferRegion(target, 0, upload.Get(), 0, bytes.size());
        return context.queue->ExecuteAndWait();
    }

    std::expected<World, std::string> CreateWorld(Context& context, const CellPageStore& store,
                                                  const CellPageStoreSizes& sizes) {
        World world{.sizes = sizes};
        world.sideBytes = store.SideImage().size() * 4;
        world.bundleBytes = store.BundleImage().size() * 4;
        const auto make = [&](uint64_t bytes) {
            return gpu::CreateBuffer(context.device, std::max<uint64_t>(bytes, 256), gpu::BufferKind::UnorderedAccess);
        };
        world.side = make(world.sideBytes);
        world.bundle = make(world.bundleBytes);
        world.requests = make(uint64_t{sizes.poolPages} * 4);
        world.scan = make(uint64_t{CpsScanWords(sizes.poolPages)} * 4);
        if (!world.side || !world.bundle || !world.requests || !world.scan)
            return std::unexpected("バッファを作れない");
        if (!Upload(context, world.side.Get(), std::as_bytes(std::span(store.SideImage()))) ||
            !Upload(context, world.bundle.Get(), std::as_bytes(std::span(store.BundleImage()))))
            return std::unexpected("像を送れない");

        return world;
    }

    // 1 つの段のパスを並べる(cell_page_store.hlsl の頭の表。「+」の 2 つの間はバリアなし)。ルートの引数は呼ぶ側が置く
    void RecordStep(const Context& context, ID3D12GraphicsCommandList10* list, uint32_t poolPages) {
        const uint32_t scanGroups = PsGroupCount(poolPages);
        const uint32_t applyGroups = (poolPages + APPLY_THREADS - 1) / APPLY_THREADS;
        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        const auto dispatch = [&](ID3D12PipelineState* pipeline, uint32_t x, uint32_t y) {
            list->SetPipelineState(pipeline);
            list->Dispatch(x, y, 1);
        };

        // 1. 返す・2. 見出しと密な並び
        dispatch(context.releaseScan.Get(), scanGroups, CPS_FIELD_COUNT);
        list->ResourceBarrier(1, &barrier);
        dispatch(context.releaseGrant.Get(), 1, CPS_FIELD_COUNT);
        list->ResourceBarrier(1, &barrier);
        dispatch(context.releaseApply.Get(), applyGroups, CPS_FIELD_COUNT);
        dispatch(context.side.Get(), applyGroups, 1);
        list->ResourceBarrier(1, &barrier);

        // 3. 取る
        dispatch(context.takeScan.Get(), scanGroups, CPS_FIELD_COUNT);
        list->ResourceBarrier(1, &barrier);
        dispatch(context.takeGrant.Get(), 1, CPS_FIELD_COUNT);
        list->ResourceBarrier(1, &barrier);
        dispatch(context.takeApply.Get(), applyGroups, CPS_FIELD_COUNT);
        dispatch(context.takeClear.Get(), CPS_CLEAR_GROUPS, CPS_FIELD_COUNT);
        list->ResourceBarrier(1, &barrier);
    }

    bool RunStep(Context& context, World& world, std::span<const uint32_t> requests, uint32_t seed) {
        if (!Upload(context, world.requests.Get(), std::as_bytes(requests)))
            return false;

        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        list->SetComputeRootSignature(context.rootSignature.Get());
        list->SetComputeRootUnorderedAccessView(0, world.side->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(1, world.bundle->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, world.requests->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(3, world.scan->GetGPUVirtualAddress());
        const uint32_t pool = world.sizes.poolPages;
        const uint32_t constants[ROOT_CONSTANTS] = {pool, seed};
        list->SetComputeRoot32BitConstants(context.layout.RootConstantIndex(), ROOT_CONSTANTS, constants, 0);

        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->SetPipelineState(context.pushFlowQuiet.Get());
        list->Dispatch(pool, 1, 1);
        list->ResourceBarrier(1, &barrier);
        RecordStep(context, list, pool);
        list->SetPipelineState(context.fill.Get());
        list->Dispatch(pool, 1, 1);
        list->ResourceBarrier(1, &barrier);
        return context.queue->ExecuteAndWait();
    }

    std::expected<CellPageStore, std::string> ReadBack(Context& context, const World& world) {
        const ComPtr<ID3D12Resource> sideBack = gpu::CreateBuffer(context.device, world.sideBytes,
                                                                  gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> bundleBack = gpu::CreateBuffer(context.device, world.bundleBytes,
                                                                    gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!sideBack || !bundleBack || list == nullptr)
            return std::unexpected("読み戻しを作れない");

        list->CopyBufferRegion(sideBack.Get(), 0, world.side.Get(), 0, world.sideBytes);
        list->CopyBufferRegion(bundleBack.Get(), 0, world.bundle.Get(), 0, world.bundleBytes);
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("読み戻しに失敗");

        std::vector<uint32_t> side(world.sideBytes / 4);
        std::vector<uint32_t> bundle(world.bundleBytes / 4);
        if (!gpu::ReadBuffer(sideBack.Get(), std::as_writable_bytes(std::span(side))) ||
            !gpu::ReadBuffer(bundleBack.Get(), std::as_writable_bytes(std::span(bundle))))
            return std::unexpected("読み戻せない");

        CellPageStore store(world.sizes);
        if (!store.LoadImages(side, bundle))
            return std::unexpected("像の大きさが違う");

        return store;
    }

    // スリープしたページの中身(見出し・密な並び・フィールドのページ)
    std::vector<uint32_t> AsleepContents(const CellPageStore& store) {
        std::vector<uint32_t> contents;
        for (uint32_t page = 0; page < ASLEEP_PAGES; ++page) {
            for (uint32_t word = 0; word < CP_SIDE_WORDS; ++word)
                contents.push_back(store.SideWord(page, word));
            for (uint32_t field = 0; field < CPS_FIELD_COUNT; ++field) {
                contents.push_back(store.FieldPage(field, page));
                for (uint32_t word = 0; word < CpsFieldPageWords(field); ++word)
                    contents.push_back(store.FieldWord(field, page, word));
            }
        }

        return contents;
    }

    std::expected<void, std::string> RunScene(Context& context, const Scene& scene) {
        const CellPageStoreSizes& sizes = scene.sizes;
        const uint32_t pool = sizes.poolPages;
        const uint32_t fractionCapacity = sizes.fieldCapacity[CPS_FIELD_BOUNDARY_FRACTION];
        Log(Channel::Gpu, Level::Info, "--- {}(前置和のグループ {})---", scene.name, PsGroupCount(pool));

        // 初め(CPU): 全部のページを使い始めて両方のフィールドを取り、書いてから 0〜7 番をスリープに
        CellPageStore cpu(sizes);
        cpu.Step(std::vector<uint32_t>(pool, CPS_REQUEST_USE_PAGE | (1u << CPS_FIELD_BOUNDARY_FRACTION) |
                                                 (1u << CPS_FIELD_MINUS_FACE_SPEED) | (1u << CPS_FIELD_PUSH_FLOW)));
        FillCpu(cpu, 0);
        for (uint32_t page = 0; page < ASLEEP_PAGES; ++page)
            cpu.SetSideWord(page, CP_H_FLAGS, CP_FLAG_IN_USE | CP_FLAG_ASLEEP);
        const std::vector<uint32_t> asleep = AsleepContents(cpu);
        Expect(cpu.HeaderWord(CPS_FIELD_BOUNDARY_FRACTION, CPS_H_SHORTAGE) == pool - fractionCapacity,
               std::format("初めの段: 容量 {} の端数は {} 枚を断る", fractionCapacity, pool - fractionCapacity));

        auto world = CreateWorld(context, cpu, sizes);
        if (!world)
            return std::unexpected(world.error());

        Random random;
        bool same = true;
        for (uint32_t step = 1; step <= 60; ++step) {
            const std::vector<uint32_t> requests = RandomRequests(random, pool);
            std::vector<uint32_t> withQuiet = requests;  // GPU は CpsPushFlowQuiet が要求のバッファに足す
            cpu.AddPushFlowReleases(withQuiet);
            cpu.Step(withQuiet);
            FillCpu(cpu, step);
            if (!RunStep(context, *world, requests, step))
                return std::unexpected("GPU での実行に失敗");

            if (step % 10 != 0)
                continue;

            auto gpu = ReadBack(context, *world);
            if (!gpu)
                return std::unexpected(gpu.error());

            const bool equal = gpu->SideImage() == cpu.SideImage() && gpu->BundleImage() == cpu.BundleImage();
            if (!equal)
                Log(Channel::Gpu, Level::Error, "{} 段で CPU と違う", step);
            same = same && equal;
        }

        Expect(same, "60 段: 見出し + 密な並びと置き場の束が 10 段ごとに CPU とビット単位で同じ");
        Expect(cpu.HeaderWord(CPS_FIELD_PUSH_FLOW, CPS_H_RELEASED) > 0,
               std::format("押す物質の流れ: 止まったページを返した(取った {}・返した {}・断った {})",
                           cpu.HeaderWord(CPS_FIELD_PUSH_FLOW, CPS_H_TAKEN),
                           cpu.HeaderWord(CPS_FIELD_PUSH_FLOW, CPS_H_RELEASED),
                           cpu.HeaderWord(CPS_FIELD_PUSH_FLOW, CPS_H_SHORTAGE)));
        Expect(cpu.HeaderWord(CPS_FIELD_BOUNDARY_FRACTION, CPS_H_TAKEN) > fractionCapacity &&
                   cpu.HeaderWord(CPS_FIELD_BOUNDARY_FRACTION, CPS_H_RELEASED) > 0,
               std::format("取る・返すが回った(端数: 取った {}・返した {}・断った {})",
                           cpu.HeaderWord(CPS_FIELD_BOUNDARY_FRACTION, CPS_H_TAKEN),
                           cpu.HeaderWord(CPS_FIELD_BOUNDARY_FRACTION, CPS_H_RELEASED),
                           cpu.HeaderWord(CPS_FIELD_BOUNDARY_FRACTION, CPS_H_SHORTAGE)));

        auto gpu = ReadBack(context, *world);
        if (!gpu)
            return std::unexpected(gpu.error());
        Expect(AsleepContents(*gpu) == asleep,
               "スリープした 8 ページの見出し・密な並び・フィールドのページが変わらない");

        // セーブポイント: GPU の像 → 保存 → 新しい器に戻す → GPU に写す → 同じ要求 20 段で元と同じ
        CellPageStore restored(sizes);
        Expect(restored.Restore(gpu->SavePoint()), "GPU の像のセーブポイントを新しい器に戻せる");
        auto copy = CreateWorld(context, restored, sizes);
        if (!copy)
            return std::unexpected(copy.error());

        for (uint32_t step = 61; step <= 80; ++step) {
            const std::vector<uint32_t> requests = RandomRequests(random, pool);
            if (!RunStep(context, *world, requests, step) || !RunStep(context, *copy, requests, step))
                return std::unexpected("GPU での実行に失敗");
        }

        auto original = ReadBack(context, *world);
        auto again = ReadBack(context, *copy);
        if (!original || !again)
            return std::unexpected("読み戻せない");
        Expect(original->SideImage() == again->SideImage() && original->BundleImage() == again->BundleImage(),
               "セーブポイントから戻した器が 20 段の後も元とビット単位で同じ");
        return {};
    }

    std::expected<void, std::string> RunAll(Context& context) {
        for (const Scene& scene : {SmallScene(), WideScene()}) {
            if (auto result = RunScene(context, scene); !result)
                return result;
        }

        return {};
    }

    int Run(std::vector<char*> arguments) {
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_cell_page_store_test [--warp] [--queue direct|compute] [--no-gbv]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_page_store_test: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        auto context = CreateContext(device->Get(), *queue);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_page_store_test: {}", context.error());
            return 1;
        }

        if (auto all = RunAll(*context); !all) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_page_store_test: {}", all.error());
            return 1;
        }

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
