// gpu_cell_page_store_test.cpp — セルのページの器を GPU で回して CPU の参照(sim/cell_page_store.h)とビット単位で比べる(T-1539・ADR-0593)。
// shaders/sim/cell_page_store.hlsl の CpsStep(取る・返す・ページを返す・使い始める)と CpsFill(試験の書く段)を、決まった種の乱数の要求で 60 段。
// 確かめる(合わなければ終了コード 1。ctest の gpu_cell_page_store):
//   - 見出し + 密な並びと疎なフィールドの置き場の束が、10 段ごとに CPU とビット単位で同じ
//   - スリープしたページ(初めに 8 枚)の見出し・密な並び・フィールドのページが最後まで変わらない
//   - GPU から読み戻した像のセーブポイントを新しい器に戻して GPU に写し、元と同じ要求を 20 段当てて元と同じ
// 走らせ方: `job.py test -Filter gpu_cell_page_store` / `job.py run -Preset release -Exe gpu_cell_page_store_test`
#include <algorithm>
#include <cstring>
#include <expected>
#include <format>
#include <string>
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

    constexpr uint32_t POOL_PAGES = 64;
    constexpr uint32_t ASLEEP_PAGES = 8;  // 0〜7 番はスリープ(要求を出さない)
    constexpr uint32_t UAV_COUNT = 3;
    constexpr uint32_t ROOT_CONSTANTS = 2;

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        Log(Channel::Gpu, condition ? Level::Info : Level::Error, "{} {}", condition ? "OK  " : "FAILED", text);
        if (!condition)
            ++failureCount;
    }

    CellPageStoreSizes Sizes() {
        CellPageStoreSizes sizes;
        sizes.poolPages = POOL_PAGES;
        sizes.fieldCapacity[CPS_FIELD_BOUNDARY_FRACTION] = 20;
        sizes.fieldCapacity[CPS_FIELD_MINUS_FACE_SPEED] = 36;
        return sizes;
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
                    store.SetFieldWord(field, page, word, CpsFillValue(seed, page, word, field));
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

    std::vector<uint32_t> RandomRequests(Random& random) {
        std::vector<uint32_t> requests(POOL_PAGES, 0);
        for (uint32_t page = ASLEEP_PAGES; page < POOL_PAGES; ++page) {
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
        ComPtr<ID3D12PipelineState> step;
        ComPtr<ID3D12PipelineState> fill;
    };

    struct World {
        ComPtr<ID3D12Resource> side;
        ComPtr<ID3D12Resource> bundle;
        ComPtr<ID3D12Resource> requests;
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

        auto step = load("sim/cell_page_store_step.cso");
        auto fill = load("sim/cell_page_store_fill.cso");
        if (!step || !fill)
            return std::unexpected(!step ? step.error() : fill.error());

        context.step = *step;
        context.fill = *fill;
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

    std::expected<World, std::string> CreateWorld(Context& context, const CellPageStore& store) {
        World world;
        world.sideBytes = store.SideImage().size() * 4;
        world.bundleBytes = store.BundleImage().size() * 4;
        const auto make = [&](uint64_t bytes) {
            return gpu::CreateBuffer(context.device, std::max<uint64_t>(bytes, 256), gpu::BufferKind::UnorderedAccess);
        };
        world.side = make(world.sideBytes);
        world.bundle = make(world.bundleBytes);
        world.requests = make(uint64_t{POOL_PAGES} * 4);
        if (!world.side || !world.bundle || !world.requests)
            return std::unexpected("バッファを作れない");
        if (!Upload(context, world.side.Get(), std::as_bytes(std::span(store.SideImage()))) ||
            !Upload(context, world.bundle.Get(), std::as_bytes(std::span(store.BundleImage()))))
            return std::unexpected("像を送れない");

        return world;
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
        const uint32_t constants[ROOT_CONSTANTS] = {POOL_PAGES, seed};
        list->SetComputeRoot32BitConstants(context.layout.RootConstantIndex(), ROOT_CONSTANTS, constants, 0);

        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->SetPipelineState(context.step.Get());
        list->Dispatch(1, 1, 1);
        list->ResourceBarrier(1, &barrier);
        list->SetPipelineState(context.fill.Get());
        list->Dispatch(POOL_PAGES, 1, 1);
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

        CellPageStore store(Sizes());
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

    std::expected<void, std::string> RunAll(Context& context) {
        // 初め(CPU): 全部のページを使い始めて両方のフィールドを取り、書いてから 0〜7 番をスリープに
        CellPageStore cpu(Sizes());
        cpu.Step(std::vector<uint32_t>(POOL_PAGES, CPS_REQUEST_USE_PAGE | (1u << CPS_FIELD_BOUNDARY_FRACTION) |
                                                       (1u << CPS_FIELD_MINUS_FACE_SPEED)));
        FillCpu(cpu, 0);
        for (uint32_t page = 0; page < ASLEEP_PAGES; ++page)
            cpu.SetSideWord(page, CP_H_FLAGS, CP_FLAG_IN_USE | CP_FLAG_ASLEEP);
        const std::vector<uint32_t> asleep = AsleepContents(cpu);
        Expect(cpu.HeaderWord(CPS_FIELD_BOUNDARY_FRACTION, CPS_H_SHORTAGE) == POOL_PAGES - 20,
               "初めの段: 容量 20 の端数は 44 枚を断る");

        auto world = CreateWorld(context, cpu);
        if (!world)
            return std::unexpected(world.error());

        Random random;
        bool same = true;
        for (uint32_t step = 1; step <= 60; ++step) {
            const std::vector<uint32_t> requests = RandomRequests(random);
            cpu.Step(requests);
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
        Expect(cpu.HeaderWord(CPS_FIELD_BOUNDARY_FRACTION, CPS_H_TAKEN) > 20 &&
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
        CellPageStore restored(Sizes());
        Expect(restored.Restore(gpu->SavePoint()), "GPU の像のセーブポイントを新しい器に戻せる");
        auto copy = CreateWorld(context, restored);
        if (!copy)
            return std::unexpected(copy.error());

        for (uint32_t step = 61; step <= 80; ++step) {
            const std::vector<uint32_t> requests = RandomRequests(random);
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
