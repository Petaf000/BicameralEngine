// gpu_world_pages_test.cpp — GpuWorld の真実の置き場をページへ移す段 2(T-1652・ADR-0648・design-gpuworld-pages §4)を GPU で確かめる。
// 場面は world_pages_scene.h(空気 + 木の塊の組み立て・箱は根 2 × 2 × 2)。合格:
//   1. Pages の道の世界を作って最初のフレームの後に読み戻すと、表・プール・一様の値・器の見出しと置き場の束が CPU の像(BuildGpuWorldPages)と
//      ビット単位で同じ
//   2. セーブポイント: 刻み 0 で row 0・置き場を書き換えて刻み 4 で row 1 → さらに書き換えて row 1 へ戻すと row 1 の像・row 0 へ戻すと初めの像
//   3. 早送り(adoptFrom): 別の Pages の世界が写すと写す元の置き場と同じ像
//   4. 木の道は変わらない: 同じ場面(火を付ける)を Tree と Pages で 16 刻み流すと要約(状態のハッシュ・帳簿)が同じ
//      (段 2 は刻む段がページを読まない・書かない。既定の Tree の世界のハッシュは gpu_world・window_newworld_* が守る)
// 引数は gpu_test_options.h。HW だけ(置き場の写しだけで、端末で変わる式は無い)。
#include <algorithm>
#include <array>
#include <format>
#include <span>
#include <utility>
#include <vector>

#include "core/log.h"
#include "core/singleton.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"
#include "sim/gpu_world.h"
#include "sim/gpu_world_pages.h"
#include "sim/lab_box.h"
#include "sim/world_command.h"
#include "world_pages_scene.h"

using namespace bicameral;

namespace {

    constexpr uint32_t TICKS_PER_FRAME = 4;
    constexpr uint32_t FRAME_COUNT = 4;  // 16 刻み
    constexpr lab::LabBoxShape SHAPE = {.rootsX = 2, .rootsY = 2, .rootsZ = 2, .refineBlocks = 0};
    constexpr uint32_t POOL_PAGES = 6;
    constexpr uint32_t UNIFORM_SLOTS = 3;
    constexpr uint64_t IGNITE_TICK = 3;
    constexpr uint32_t IGNITE_MILLIKELVIN = 1500000;
    constexpr sim::LabCellPosition IGNITE_CELL = {.x = 3, .y = 3, .z = 3};

    // 置き場の 5 つ(表・プール・一様の値・器の見出し + 密な並び・器の置き場の束)
    struct PageImages {
        std::vector<uint32_t> table;
        std::vector<uint32_t> pool;
        std::vector<uint32_t> uniform;
        std::vector<uint32_t> side;
        std::vector<uint32_t> bundle;
        bool operator==(const PageImages&) const = default;
    };

    PageImages ImagesOf(const sim::GpuWorldPagesImage& image) {
        return {image.table, image.pool, image.uniform, image.side, image.bundle};
    }

    std::array<std::pair<ID3D12Resource*, uint64_t>, 5> Buffers(const sim::GpuWorld& world) {
        return {{{world.PageTable(), world.PageTableBytes()},
                 {world.PagePool(), world.PagePoolBytes()},
                 {world.PageUniform(), world.PageUniformBytes()},
                 {world.CellPageSide(), world.CellPageSideBytes()},
                 {world.CellPageBundle(), world.CellPageBundleBytes()}}};
    }

    std::array<std::vector<uint32_t>*, 5> Parts(PageImages& images) {
        return {&images.table, &images.pool, &images.uniform, &images.side, &images.bundle};
    }

    std::expected<PageImages, std::string> ReadPages(ID3D12Device5* device, gpu::ImmediateQueue& queue,
                                                     const sim::GpuWorld& world) {
        const auto buffers = Buffers(world);
        std::array<ComPtr<ID3D12Resource>, 5> readbacks;
        ID3D12GraphicsCommandList10* list = queue.Begin();
        if (list == nullptr)
            return std::unexpected("読み戻しのリストを作れない");

        for (size_t i = 0; i < buffers.size(); ++i) {
            if (buffers.at(i).first == nullptr)
                return std::unexpected("ページの道の置き場が無い");

            readbacks.at(i) = gpu::CreateBuffer(device, buffers.at(i).second, gpu::BufferKind::Readback);
            if (!readbacks.at(i))
                return std::unexpected("読み戻しを作れない");

            list->CopyBufferRegion(readbacks.at(i).Get(), 0, buffers.at(i).first, 0, buffers.at(i).second);
        }

        if (!queue.ExecuteAndWait())
            return std::unexpected("ページの道を読み戻せない");

        PageImages images;
        const auto parts = Parts(images);
        for (size_t i = 0; i < buffers.size(); ++i) {
            parts.at(i)->resize(buffers.at(i).second / 4);
            if (!gpu::ReadBuffer(readbacks.at(i).Get(), std::as_writable_bytes(std::span(*parts.at(i)))))
                return std::unexpected("ページの道を読めない");
        }

        return images;
    }

    // 中身を書く段の代わりに、CPU の像の表・プール・一様の値をそのまま世界の置き場へ写す(フレームの間)。
    // 器の見出しと置き場の束は写さない(器の段が毎ティック読むので、意味の無い値を入れると範囲の外を書きうる。器の写しは gpu_world_test)
    constexpr size_t TRUTH_PARTS = 3;

    bool WritePages(ID3D12Device5* device, gpu::ImmediateQueue& queue, const sim::GpuWorld& world, PageImages images) {
        const auto buffers = Buffers(world);
        const auto parts = Parts(images);
        std::array<ComPtr<ID3D12Resource>, TRUTH_PARTS> uploads;
        ID3D12GraphicsCommandList10* list = queue.Begin();
        if (list == nullptr)
            return false;

        for (size_t i = 0; i < TRUTH_PARTS; ++i) {
            uploads.at(i) = gpu::CreateFilledUpload(device, std::as_bytes(std::span(*parts.at(i))));
            if (!uploads.at(i) || parts.at(i)->size() * 4 != buffers.at(i).second)
                return false;

            list->CopyBufferRegion(buffers.at(i).first, 0, uploads.at(i).Get(), 0, buffers.at(i).second);
        }

        return queue.ExecuteAndWait();
    }

    // 表・プール・一様の値を書き換えた像(seed ごとに違う。中身の意味は無い = 置き場の写しだけを見る。段 2 は刻む段が読まない)
    PageImages Scrambled(PageImages images, uint32_t seed) {
        const auto parts = Parts(images);
        for (std::vector<uint32_t>* part : std::span(parts).first(TRUTH_PARTS)) {
            for (size_t i = 0; i < part->size(); i += 1 + (seed % 3))
                (*part)[i] ^= cell_page::CpsFillValue(seed, static_cast<uint32_t>(i), 0x51, 7);
        }

        return images;
    }

    void WaitFence(ID3D12Fence* fence, uint64_t value) {
        if (fence->GetCompletedValue() < value)
            static_cast<void>(fence->SetEventOnCompletion(value, nullptr));  // nullptr = 終わるまで待つ
    }

    struct Driver {
        gpu::ImmediateQueue* queue = nullptr;
        ID3D12Fence* fence = nullptr;
        sim::GpuWorld* world = nullptr;
        uint64_t fenceValue = 0;
        uint32_t frame = 0;

        std::expected<void, std::string> Step(uint64_t firstTick, std::span<const sim::Command> commands,
                                              uint32_t saveTo, uint32_t restoreFrom, const sim::World* adoptFrom,
                                              std::vector<sim::WorldTickSummary>& summaries) {
            const uint32_t slot = frame++ % world->FrameSlotCount();
            const sim::WorldFrameInput input{.firstTick = firstTick,
                                             .unitCount = TICKS_PER_FRAME * world->UnitsPerTick(),
                                             .commands = commands,
                                             .saveTo = saveTo,
                                             .restoreFrom = restoreFrom,
                                             .adoptFrom = adoptFrom};
            ID3D12CommandList* list = world->RecordFrame(slot, input);
            if (list == nullptr)
                return std::unexpected(std::format("刻み {} のフレームを記録できない", firstTick));

            queue->Native()->ExecuteCommandLists(1, &list);
            if (FAILED(queue->Native()->Signal(fence, ++fenceValue)))
                return std::unexpected("フェンスを打てない");

            WaitFence(fence, fenceValue);
            const sim::WorldFrameReadback readback = world->ReadFrame(slot);
            if (readback.debugAssertCount != 0)
                return std::unexpected("GPU の FX_ASSERT が落ちた");

            summaries.insert(summaries.end(), readback.summaries.begin(), readback.summaries.end());
            return {};
        }
    };

    sim::GpuWorldOptions PagesOptions(const test::GpuTestOptions& options, sim::GpuWorldTruth truth) {
        sim::GpuWorldOptions world{.listType = options.queueType, .shape = SHAPE, .start = sim::GpuWorldStart::Layout};
        world.truth = truth;
        if (truth == sim::GpuWorldTruth::Pages) {
            world.cellPages.poolPages = POOL_PAGES;
            world.cellPages.fieldCapacity[cell_page::CPS_FIELD_BOUNDARY_FRACTION] = 2;
            world.cellPages.fieldCapacity[cell_page::CPS_FIELD_MINUS_FACE_SPEED] = 2;
            world.cellPages.fieldCapacity[cell_page::CPS_FIELD_PUSH_FLOW] = 2;
            world.uniformSlots = UNIFORM_SLOTS;
        }

        return world;
    }

    // --- 1〜3: 写す・セーブポイント・早送り ---
    std::expected<void, std::string> CheckStore(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                const sim::BakedReactionTable& table) {
        auto queue = gpu::ImmediateQueue::Create(device, options.queueType);
        ComPtr<ID3D12Fence> fence;
        if (!queue || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("キューかフェンスを作れない");

        const sim::GpuWorldOptions worldOptions = PagesOptions(options, sim::GpuWorldTruth::Pages);
        const auto cpu = sim::BuildGpuWorldPages(sim::MakeGpuWorldNest(table, worldOptions), table, SHAPE,
                                                 sim::GpuWorld::CELL_SIZE_MM, worldOptions.cellPages,
                                                 worldOptions.uniformSlots);
        auto created = sim::GpuWorld::Create(device, table, worldOptions);
        if (!cpu || !created || !(*created)->CreateSavePoints(device, 2))
            return std::unexpected("ページの道の世界か像を作れない");

        Log(Channel::Gpu, Level::Info, "gpu_world_pages_test: 初めの世界 プール {} / {}・一様 {} / {}", cpu->usedPages,
            cpu->poolPages, cpu->usedUniform, cpu->uniformSlots);
        if (cpu->usedPages != 1 || cpu->usedUniform != 1)
            return std::unexpected("場面の像が木のページ 1・空気の一様の値 1 でない");

        sim::GpuWorld& world = **created;
        Driver driver{.queue = &*queue, .fence = fence.Get(), .world = &world};
        std::vector<sim::WorldTickSummary> summaries;
        const PageImages initial = ImagesOf(*cpu);

        // --- 1. 最初のフレームで写した像(row 0 へ)---
        if (auto stepped = driver.Step(0, {}, 0, sim::WORLD_NO_SAVE_POINT, nullptr, summaries); !stepped)
            return stepped;

        auto start = ReadPages(device, *queue, world);
        if (!start)
            return std::unexpected(start.error());

        if (*start != initial)
            return std::unexpected("最初のフレームの後の置き場が CPU の像とビット単位で違う");

        // --- 2. セーブポイント ---
        const PageImages first = Scrambled(initial, 1);
        const PageImages second = Scrambled(initial, 2);
        if (!WritePages(device, *queue, world, first))
            return std::unexpected("置き場を写せない");

        if (auto stepped = driver.Step(TICKS_PER_FRAME, {}, 1, sim::WORLD_NO_SAVE_POINT, nullptr, summaries); !stepped)
            return stepped;

        // 刻む間に器の段が見出しの計器を変えうるので、写した直後(保存点の像)を読んで比べの元にする
        auto saved = ReadPages(device, *queue, world);
        if (!saved)
            return std::unexpected(saved.error());

        const sim::GpuWorld::SavePointUsage usage = world.SavePointUse();
        Log(Channel::Gpu, Level::Info, "gpu_world_pages_test: 保存点 2 個で使ったチャンク {} / 丸ごと写すと {}",
            usage.usedChunks, usage.stateChunks * 2);

        if (!WritePages(device, *queue, world, second))
            return std::unexpected("置き場を写せない");

        world.DiscardSavePointsAfter(TICKS_PER_FRAME);
        if (auto stepped = driver.Step(TICKS_PER_FRAME, {}, sim::WORLD_NO_SAVE_POINT, 1, nullptr, summaries); !stepped)
            return stepped;

        // 戻した後に 1 フレーム刻んでいる = 刻む段がページを書かないなら row 1 の像(器の段の計器も同じ入力なので同じ)
        auto restored = ReadPages(device, *queue, world);
        if (!restored || *restored != *saved)
            return std::unexpected("row 1 へ戻して刻んだ置き場が row 1 から刻んだ像と違う");

        if (restored->table != first.table || restored->pool != first.pool || restored->uniform != first.uniform)
            return std::unexpected("row 1 へ戻した表・プール・一様の値が写した時の像でない");

        world.DiscardSavePointsAfter(0);
        if (auto stepped = driver.Step(0, {}, sim::WORLD_NO_SAVE_POINT, 0, nullptr, summaries); !stepped)
            return stepped;

        auto restoredStart = ReadPages(device, *queue, world);
        if (!restoredStart || *restoredStart != *start)
            return std::unexpected("row 0 へ戻して刻んだ置き場が初めの像と違う");

        // --- 3. 早送り: 写す元に second を写し、別の世界が刻み 4 で写す ---
        if (!WritePages(device, *queue, world, second))
            return std::unexpected("置き場を写せない");

        auto copy = sim::GpuWorld::Create(device, table, worldOptions);
        if (!copy)
            return std::unexpected("写す側の世界を作れない");

        Driver copyDriver{.queue = &*queue, .fence = fence.Get(), .world = &**copy, .fenceValue = driver.fenceValue};
        if (auto stepped = copyDriver.Step(0, {}, sim::WORLD_NO_SAVE_POINT, sim::WORLD_NO_SAVE_POINT, nullptr,
                                           summaries);
            !stepped)
            return stepped;

        auto source = ReadPages(device, *queue, world);
        if (!source)
            return std::unexpected(source.error());

        if (auto stepped = copyDriver.Step(TICKS_PER_FRAME, {}, sim::WORLD_NO_SAVE_POINT, sim::WORLD_NO_SAVE_POINT,
                                           &world, summaries);
            !stepped)
            return stepped;

        // 写した後に 1 フレーム刻んでいる = 写す元も同じ 1 フレームを刻めば同じ像
        driver.fenceValue = copyDriver.fenceValue;
        if (auto stepped = driver.Step(TICKS_PER_FRAME, {}, sim::WORLD_NO_SAVE_POINT, sim::WORLD_NO_SAVE_POINT, nullptr,
                                       summaries);
            !stepped)
            return stepped;

        auto adopted = ReadPages(device, *queue, **copy);
        auto sourceAfter = ReadPages(device, *queue, world);
        if (!adopted || !sourceAfter || *adopted != *sourceAfter)
            return std::unexpected("早送りで写した置き場が写す元と違う");

        if (adopted->table != second.table || adopted->pool != second.pool || adopted->uniform != second.uniform)
            return std::unexpected("早送りで写した表・プール・一様の値が写す元の像でない");

        Log(Channel::Gpu, Level::Info,
            "gpu_world_pages_test: 置き場は CPU の像と同じ・セーブポイントに戻る・早送りで写る(OK)");
        return {};
    }

    // --- 4. 木の道は変わらない ---
    std::expected<std::vector<sim::WorldTickSummary>, std::string> RunSummaries(ID3D12Device5* device,
                                                                                const test::GpuTestOptions& options,
                                                                                const sim::BakedReactionTable& table,
                                                                                sim::GpuWorldTruth truth) {
        auto queue = gpu::ImmediateQueue::Create(device, options.queueType);
        ComPtr<ID3D12Fence> fence;
        if (!queue || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("キューかフェンスを作れない");

        auto created = sim::GpuWorld::Create(device, table, PagesOptions(options, truth));
        if (!created)
            return std::unexpected(created.error());

        const std::array<sim::Command, 1> ignite = {
            sim::MakeLabTemperatureCommand(IGNITE_TICK, 0, IGNITE_CELL, IGNITE_MILLIKELVIN)};
        Driver driver{.queue = &*queue, .fence = fence.Get(), .world = &**created};
        std::vector<sim::WorldTickSummary> summaries;
        for (uint32_t frame = 0; frame < FRAME_COUNT; ++frame) {
            const auto commands = frame == 0 ? std::span<const sim::Command>(ignite) : std::span<const sim::Command>{};
            if (auto stepped = driver.Step(uint64_t{frame} * TICKS_PER_FRAME, commands, sim::WORLD_NO_SAVE_POINT,
                                           sim::WORLD_NO_SAVE_POINT, nullptr, summaries);
                !stepped)
                return std::unexpected(stepped.error());
        }

        return summaries;
    }

    int Run(std::span<char*> arguments) {
        const auto options = test::ParseGpuTestOptions(arguments);
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_world_pages_test [--warp] [--queue direct|compute] [--no-gbv]");
            return 2;
        }

        const auto table = test::MakeWorldPagesTable();
        const auto device = gpu::Device::Create(options->adapter, test::TestDeviceOptions(*options));
        if (!table || !device) {
            Log(Channel::Gpu, Level::Error, "gpu_world_pages_test: FAILED(表かデバイスを作れない)");
            return 1;
        }

        if (auto stored = CheckStore(device->Get(), *options, *table); !stored) {
            Log(Channel::Gpu, Level::Error, "gpu_world_pages_test: FAILED({})", stored.error());
            return 1;
        }

        const auto tree = RunSummaries(device->Get(), *options, *table, sim::GpuWorldTruth::Tree);
        const auto pages = RunSummaries(device->Get(), *options, *table, sim::GpuWorldTruth::Pages);
        if (!tree || !pages || tree->size() != size_t{FRAME_COUNT} * TICKS_PER_FRAME) {
            Log(Channel::Gpu, Level::Error, "gpu_world_pages_test: FAILED(木の道の比べを流せない: {})",
                !tree ? tree.error() : (!pages ? pages.error() : "要約の数"));
            return 1;
        }

        const bool same = std::ranges::equal(*tree, *pages,
                                             [](const sim::WorldTickSummary& a, const sim::WorldTickSummary& b) {
                                                 return a.tick == b.tick && a.WorldHash() == b.WorldHash() &&
                                                        a.energy == b.energy && a.liquidAmount == b.liquidAmount;
                                             });
        if (!same || tree->front().WorldHash() == tree->back().WorldHash()) {
            Log(Channel::Gpu, Level::Error,
                "gpu_world_pages_test: FAILED(Tree と Pages で木の道の要約が違う・または動かない)");
            return 1;
        }

        if (!test::PassesValidation(*device, "gpu_world_pages_test"))
            return 1;

        Log(Channel::Gpu, Level::Info,
            "gpu_world_pages_test: OK(Tree と Pages の要約が 16 刻み同じ・最後のハッシュ {:016x})",
            tree->back().WorldHash());
        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::span(argv, static_cast<size_t>(argc)));
    SingletonFinalizer::Finalize();
    return exitCode;
}
