// gpu_world_pages_test.cpp — GpuWorld の真実の置き場をページへ移す段 2(T-1652・ADR-0648・design-gpuworld-pages §4)を GPU で確かめる。
// 場面は world_pages_scene.h(空気 + 木の塊の組み立て・箱は根 2 × 2 × 2)。合格:
//   1. Pages の道の世界を作って最初のフレームの後に読み戻すと、表・プール・一様の値・器の見出しと置き場の束が CPU の像(BuildGpuWorldPages)と
//      ビット単位で同じ
//   2. セーブポイント: 刻み 0 で row 0・置き場を書き換えて刻み 4 で row 1 → さらに書き換えて row 1 へ戻すと row 1 の像・row 0 へ戻すと初めの像
//   3. 早送り(adoptFrom): 別の Pages の世界が写すと写す元の置き場と同じ像
//   4. 段 3(T-1653・ADR-0654): 置く(置き換え・足す・一様なページを使い始める)・つつく・表の差し替えの付け替えを 16 刻み流すと、
//      フレームごとに表・プール・一様の値・器の使う印が CPU の参照(ApplyGpuWorldPagesCommand・RemapGpuWorldPages)とビット単位で同じ・
//      刻みごとの ledger(液体)が CPU の参照と同じで、置いた量(置いた単位 × 覆ったセル)と一致・区画のハッシュ(表・プール・一様の値)が同じ・
//      見る体積が CPU の参照と同じ。同じ入力をもう 1 回流すとハッシュの列が同じ(record/play)。
//      (既定の Tree の世界のハッシュは gpu_world・window_newworld_* が守る)
//   5. 段 4a(T-1654・ADR-0655): 温度の伝導。1〜4 の CPU の参照は刻みごとに StepGpuWorldPagesConduction も回す(GPU の刻む単位と同じ順)。
//      4 の場面を伝導率を 1000 倍にした表(1 ティックで温度が目に見えて動く)でも流し、フレームごとに置き場が CPU の参照とビット単位で同じ・
//      伝導で温度が変わったセルがある・2 回で同じハッシュの列。
// 引数は gpu_test_options.h。HW と WARP(gpu_world_pages_warp = 段 4a の伝導が端末をまたいで同じ。式は整数だけ)。
#include <algorithm>
#include <array>
#include <format>
#include <ranges>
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
#include "sim/species_remap.h"
#include "sim/world_command.h"
#include "world_pages_scene.h"

using namespace bicameral;

namespace {

    constexpr uint32_t TICKS_PER_FRAME = 4;
    constexpr uint32_t FRAME_COUNT = 4;  // 16 刻み
    constexpr lab::LabBoxShape SHAPE = {.rootsX = 2, .rootsY = 2, .rootsZ = 2, .refineBlocks = 0};
    constexpr uint32_t POOL_PAGES = 6;
    constexpr uint32_t CONDUCTIVITY_BOOST = 1000;  // 段 4a の場面の伝導率の倍率(0.5 m のセルで 1 ティックに温度が動く)
    constexpr uint32_t UNIFORM_SLOTS = 3;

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
                                              std::vector<sim::WorldTickSummary>& summaries,
                                              std::span<const sim::WorldTableSwap> swaps = {}, bool extract = false) {
            const uint32_t slot = frame++ % world->FrameSlotCount();
            const sim::WorldFrameInput input{.firstTick = firstTick,
                                             .unitCount = TICKS_PER_FRAME * world->UnitsPerTick(),
                                             .extract = extract,
                                             .commands = commands,
                                             .saveTo = saveTo,
                                             .restoreFrom = restoreFrom,
                                             .adoptFrom = adoptFrom,
                                             .tableSwaps = swaps};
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

        // 刻む単位が温度の伝導を回す(T-1654)ので、CPU の像も同じ 4 ティック進めて比べる
        sim::GpuWorldPagesImage conducted = *cpu;
        const std::vector<uint32_t> heat = sim::MakePageHeatWords(table, sim::GpuWorld::CELL_SIZE_MM);
        for (uint64_t tick = 0; tick < TICKS_PER_FRAME; ++tick)
            static_cast<void>(sim::StepGpuWorldPagesConduction(conducted, heat, tick));

        if (*start != ImagesOf(conducted))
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

        // 戻した後に 1 フレーム刻んでいる = row 1(first)から同じ 1 フレームを刻んだ像(刻む段の伝導も器の段の計器も同じ入力なので同じ。
        // 戻さなければ second から刻んだ像になって違う)
        auto restored = ReadPages(device, *queue, world);
        if (!restored || *restored != *saved)
            return std::unexpected("row 1 へ戻して刻んだ置き場が row 1 から刻んだ像と違う");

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

        // 写した後に 1 フレーム刻んでいる = 写す元も同じ 1 フレームを刻めば同じ像(刻む単位の伝導も同じ入力で同じ = T-1654)
        driver.fenceValue = copyDriver.fenceValue;
        if (auto stepped = driver.Step(TICKS_PER_FRAME, {}, sim::WORLD_NO_SAVE_POINT, sim::WORLD_NO_SAVE_POINT, nullptr,
                                       summaries);
            !stepped)
            return stepped;

        auto adopted = ReadPages(device, *queue, **copy);
        auto sourceAfter = ReadPages(device, *queue, world);
        if (!adopted || !sourceAfter || *adopted != *sourceAfter)
            return std::unexpected("早送りで写した置き場が写す元と違う");

        Log(Channel::Gpu, Level::Info,
            "gpu_world_pages_test: 置き場は CPU の像と同じ・セーブポイントに戻る・早送りで写る(OK)");
        return {};
    }

    // --- 4. 段 3: 置く・つつく・付け替え・要約・見る体積(T-1653)---
    constexpr uint32_t EDIT_POOL_PAGES = 12;  // 空気の一様なページ 7 つを使い始めても入る
    constexpr uint32_t EDIT_TICKS = FRAME_COUNT * TICKS_PER_FRAME;
    constexpr uint64_t SWAP_TICK = 9;
    constexpr int64_t CELL_MM = sim::GpuWorld::CELL_SIZE_MM;

    sim::WorldPointMm CellCenter(uint32_t x, uint32_t y, uint32_t z) {
        return {.x = (int64_t{x} * CELL_MM) + (CELL_MM / 2),
                .y = (int64_t{y} * CELL_MM) + (CELL_MM / 2),
                .z = (int64_t{z} * CELL_MM) + (CELL_MM / 2)};
    }

    // 相が液体で密度のある最初の物質(無ければ 0)
    uint32_t FirstLiquid(const sim::BakedReactionTable& table) {
        for (uint32_t species = 1; species < table.speciesPhase.size(); ++species) {
            const bool liquid = table.speciesPhase[species] == sim::SpeciesPhase::Liquid;
            if (liquid && species < table.speciesMolarVolume.size() && table.speciesMolarVolume[species] != 0)
                return species;
        }

        return 0;
    }

    // 半分の体積を満たす濃さ(µmol/m³ = 0.5 × 10^15 ÷ モル体積 mm³/mol)
    uint64_t HalfFullDensity(const sim::BakedReactionTable& table, uint32_t species) {
        return 500000000000000ULL / table.speciesMolarVolume.at(species);
    }

    struct EditScene {
        std::vector<sim::Command> commands;     // 刻みの順
        uint64_t expectedLiquidAfterTick3 = 0;  // 置いた量(単位 × 覆ったセル)
    };

    std::expected<EditScene, std::string> MakeEditScene(const sim::BakedReactionTable& tableA,
                                                        const sim::BakedReactionTable& tableB,
                                                        const sim::GpuWorldOptions& options) {
        const uint32_t liquidA = FirstLiquid(tableA);
        const uint32_t liquidB = FirstLiquid(tableB);
        if (liquidA == 0 || liquidB == 0)
            return std::unexpected("表に密度のある液体が無い");

        EditScene scene;
        const auto place = [&](uint64_t tick, uint32_t sequence, sim::WorldPlaceKind kind, uint32_t radiusMm,
                               std::array<uint32_t, 3> cell, bool replace, uint32_t species,
                               const sim::BakedReactionTable& table) {
            // 球は大きさ 1 だけ(大きさ 2・3 が 0 でない球は読まない = cell_edit.hlsli の CellEditDecodePlace)
            const uint32_t sideMm = kind == sim::WorldPlaceKind::Sphere ? 0 : radiusMm;
            const sim::WorldPlace shape{.center = CellCenter(cell[0], cell[1], cell[2]),
                                        .size1Mm = radiusMm,
                                        .size2Mm = sideMm,
                                        .size3Mm = sideMm,
                                        .kind = kind,
                                        .replace = replace,
                                        .temperatureMilliKelvin = 350000};
            const std::array<sim::WorldPlaceAmount, 1> amounts = {
                {{.species = species, .micromolesPerCubicMeter = HalfFullDensity(table, species)}}};
            scene.commands.push_back(sim::MakeWorldPlaceCommand(tick, sequence, shape, amounts));
        };

        // 刻み 1: 液体の球(半径 3 セル)を箱の真ん中へ置き換え(8 ページ全部に掛かる = 空気の一様なページを使い始める)
        place(1, 0, sim::WorldPlaceKind::Sphere, 3 * CELL_MM, {8, 8, 8}, true, liquidA, tableA);
        // 刻み 3: 真ん中の 3³ に同じ量を足す
        place(3, 1, sim::WorldPlaceKind::Box, CELL_MM, {8, 8, 8}, false, liquidA, tableA);
        // 刻み 5: 木をつつく・刻み 6: 角のセルに液体を置き換え
        scene.commands.push_back(sim::MakeWorldPokeCommand(5, 2, CellCenter(3, 3, 3)));
        place(6, 3, sim::WorldPlaceKind::Sphere, 0, {15, 15, 15}, true, liquidA, tableA);
        // 刻み 13(差し替えの後のフレーム): 新しい表の ID で足す
        place(13, 4, sim::WorldPlaceKind::Sphere, CELL_MM, {3, 12, 3}, false, liquidB, tableB);

        // --- 置いた量(刻み 3 の後): 覆ったセルの数 × 単位 ---
        const auto units = sim::GpuWorldPlaceUnits(tableA, liquidA, HalfFullDensity(tableA, liquidA),
                                                   sim::GpuWorld::CELL_SIZE_MM);
        if (!units || *units == 0)
            return std::unexpected("液体を体積の単位へ直せない");

        uint64_t sphereCells = 0;
        for (int32_t z = 5; z <= 11; ++z) {
            for (int32_t y = 5; y <= 11; ++y) {
                for (int32_t x = 5; x <= 11; ++x) {
                    const int32_t d2 = ((x - 8) * (x - 8)) + ((y - 8) * (y - 8)) + ((z - 8) * (z - 8));
                    sphereCells += d2 <= 9 ? 1 : 0;
                }
            }
        }

        scene.expectedLiquidAfterTick3 = uint64_t{*units} * (sphereCells + 27);
        static_cast<void>(options);
        return scene;
    }

    std::expected<std::vector<uint32_t>, std::string> ReadWords(ID3D12Device5* device, gpu::ImmediateQueue& queue,
                                                                ID3D12Resource* buffer) {
        const uint64_t bytes = buffer->GetDesc().Width;
        ComPtr<ID3D12Resource> readback = gpu::CreateBuffer(device, bytes, gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = queue.Begin();
        if (!readback || list == nullptr)
            return std::unexpected("読み戻しを作れない");

        list->CopyBufferRegion(readback.Get(), 0, buffer, 0, bytes);
        if (!queue.ExecuteAndWait())
            return std::unexpected("読み戻せない");

        std::vector<uint32_t> words(bytes / 4);
        if (!gpu::ReadBuffer(readback.Get(), std::as_writable_bytes(std::span(words))))
            return std::unexpected("読めない");

        return words;
    }

    // 1 回流す: 刻みごとの要約(と、確かめる時は CPU の参照との比べ)
    std::expected<std::vector<sim::WorldTickSummary>, std::string> RunEdits(
        ID3D12Device5* device, const test::GpuTestOptions& options, const sim::BakedReactionTable& tableA,
        const sim::BakedReactionTable& tableB, bool compare, uint32_t* conducted = nullptr) {
        auto queue = gpu::ImmediateQueue::Create(device, options.queueType);
        ComPtr<ID3D12Fence> fence;
        if (!queue || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("キューかフェンスを作れない");

        sim::GpuWorldOptions worldOptions = PagesOptions(options, sim::GpuWorldTruth::Pages);
        worldOptions.cellPages.poolPages = EDIT_POOL_PAGES;
        const uint32_t liquidA = FirstLiquid(tableA);
        worldOptions.viewSpecies = {liquidA, 0, 0};
        auto created = sim::GpuWorld::Create(device, tableA, worldOptions);
        auto image = sim::BuildGpuWorldPages(sim::MakeGpuWorldNest(tableA, worldOptions), tableA, SHAPE,
                                             sim::GpuWorld::CELL_SIZE_MM, worldOptions.cellPages,
                                             worldOptions.uniformSlots);
        const auto scene = MakeEditScene(tableA, tableB, worldOptions);
        const auto remap = sim::BuildSpeciesRemap(tableA, tableB);
        if (!created || !image || !scene || !remap)
            return std::unexpected("世界・像・場面・付け替えを作れない");

        sim::GpuWorld& world = **created;
        if (auto checked = world.CheckTableSwap(tableB); !checked)
            return std::unexpected(checked.error());

        Driver driver{.queue = &*queue, .fence = fence.Get(), .world = &world};
        const std::array<sim::WorldTableSwap, 1> swaps = {{{.tick = SWAP_TICK, .table = &tableB}}};
        std::vector<sim::WorldTickSummary> summaries;
        const sim::BakedReactionTable* table = &tableA;
        std::array<uint32_t, 3> viewSpecies = {liquidA, 0, 0};
        for (uint32_t frame = 0; frame < FRAME_COUNT; ++frame) {
            const uint64_t first = uint64_t{frame} * TICKS_PER_FRAME;
            std::vector<sim::Command> commands;
            for (const sim::Command& command : scene->commands) {
                if (command.targetTick >= first && command.targetTick < first + TICKS_PER_FRAME)
                    commands.push_back(command);
            }

            const bool swapFrame = SWAP_TICK >= first && SWAP_TICK < first + TICKS_PER_FRAME;
            const size_t before = summaries.size();
            if (auto stepped = driver.Step(
                    first, commands, sim::WORLD_NO_SAVE_POINT, sim::WORLD_NO_SAVE_POINT, nullptr, summaries,
                    swapFrame ? std::span<const sim::WorldTableSwap>(swaps) : std::span<const sim::WorldTableSwap>{},
                    true);
                !stepped)
                return std::unexpected(stepped.error());

            if (!compare)
                continue;

            // --- CPU の参照を同じ刻みだけ進め、刻みごとの ledger を比べる ---
            for (uint64_t tick = first; tick < first + TICKS_PER_FRAME; ++tick) {
                if (tick == SWAP_TICK) {
                    sim::RemapGpuWorldPages(*image, remap->newIds);
                    table = &tableB;
                    viewSpecies[0] = remap->newIds.at(liquidA);
                }

                for (const sim::Command& command : commands) {
                    if (command.targetTick != tick)
                        continue;

                    if (const auto box = sim::ToGpuWorldBoxCommand(command, worldOptions, *table))
                        static_cast<void>(
                            sim::ApplyGpuWorldPagesCommand(*image, *box, static_cast<uint32_t>(table->species.size())));
                }

                // 刻む単位: 温度の伝導(T-1654。熱の表は今の表から)
                const uint32_t changed = sim::StepGpuWorldPagesConduction(
                    *image, sim::MakePageHeatWords(*table, sim::GpuWorld::CELL_SIZE_MM), tick);
                if (conducted != nullptr)
                    *conducted += changed;

                const sim::GpuWorldPagesSummary cpu = sim::SummarizeGpuWorldPages(*image, *table);
                const sim::WorldTickSummary& gpu = summaries.at(before + (tick - first));
                if (gpu.liquidAmount != cpu.liquidUnits || gpu.pushedAmount != cpu.pushedUnits) {
                    return std::unexpected(std::format("刻み {} の ledger が CPU と違う(液体 GPU {} / CPU {})",
                                                       tick + 1, gpu.liquidAmount, cpu.liquidUnits));
                }

                if (tick == 3 && cpu.liquidUnits != scene->expectedLiquidAfterTick3) {
                    return std::unexpected(std::format("刻み 4 の ledger {} が置いた量 {} と違う", cpu.liquidUnits,
                                                       scene->expectedLiquidAfterTick3));
                }
            }

            // --- 置き場(表・プール・一様の値・器の使う印)・区画のハッシュ ---
            auto pages = ReadPages(device, *queue, world);
            if (!pages)
                return std::unexpected(pages.error());

            if (pages->table != image->table || pages->pool != image->pool || pages->uniform != image->uniform)
                return std::unexpected(std::format("フレーム {} の後の表・プール・一様の値が CPU の参照と違う", frame));

            for (uint32_t slot = 0; slot < image->poolPages; ++slot) {
                const uint32_t word = cell_page::CpSideWord(slot, cell_page::CP_H_FLAGS);
                if ((pages->side.at(word) & cell_page::CP_FLAG_IN_USE) !=
                    (image->side.at(word) & cell_page::CP_FLAG_IN_USE))
                    return std::unexpected(std::format("フレーム {} の後のスロット {} の使う印が違う", frame, slot));
            }

            const sim::GpuWorldPagesSummary cpu = sim::SummarizeGpuWorldPages(*image, *table);
            const std::vector<uint64_t>& regions = world.LastRegionHashes();
            if (regions.size() < 3 || !std::ranges::equal(std::span(regions).first(3), cpu.regionHashes))
                return std::unexpected(std::format("フレーム {} の区画のハッシュ(表・プール・一様の値)が違う", frame));

            // --- 見る体積(箱を囲む立方体 = 箱そのもの)---
            auto view = ReadWords(device, *queue, world.ViewTarget(0));
            if (!view)
                return std::unexpected(view.error());

            const uint32_t side = world.ViewVolume().cellsPerSide;
            for (uint32_t index = 0; index < side * side * side; ++index) {
                const auto cell = sim::GpuWorldPagesViewCell(*image, *table, index % side, (index / side) % side,
                                                             index / (side * side), viewSpecies);
                for (uint32_t word = 0; word < 4; ++word) {
                    if (view->at((uint64_t{index} * sim::VIEW_VOLUME_CELL_WORDS) + word) != cell.at(word))
                        return std::unexpected(
                            std::format("フレーム {} の見る体積のセル {} が CPU と違う", frame, index));
                }
            }
        }

        if (compare) {
            Log(Channel::Gpu, Level::Info,
                "gpu_world_pages_test: 段 3 の置き場・ledger・区画・見る体積が 16 刻み CPU の参照とビット単位で同じ"
                "(使ったスロット {} / {}・最後の液体 {} 単位)",
                std::ranges::count_if(std::views::iota(0u, image->poolPages),
                                      [&](uint32_t slot) {
                                          return (image->side.at(cell_page::CpSideWord(slot, cell_page::CP_H_FLAGS)) &
                                                  cell_page::CP_FLAG_IN_USE) != 0;
                                      }),
                image->poolPages, summaries.back().liquidAmount);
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

        const auto rotated = test::MakeWorldPagesRotatedTable();
        if (!rotated) {
            Log(Channel::Gpu, Level::Error, "gpu_world_pages_test: FAILED(差し替えの表を作れない)");
            return 1;
        }

        const auto recorded = RunEdits(device->Get(), *options, *table, *rotated, true);
        const auto played = RunEdits(device->Get(), *options, *table, *rotated, false);
        if (!recorded || !played) {
            Log(Channel::Gpu, Level::Error, "gpu_world_pages_test: FAILED(段 3: {})",
                !recorded ? recorded.error() : played.error());
            return 1;
        }

        const bool same = std::ranges::equal(
            *recorded, *played, [](const sim::WorldTickSummary& a, const sim::WorldTickSummary& b) {
                return a.tick == b.tick && a.WorldHash() == b.WorldHash() && a.liquidAmount == b.liquidAmount;
            });
        if (recorded->size() != EDIT_TICKS || !same || recorded->front().WorldHash() == recorded->back().WorldHash()) {
            Log(Channel::Gpu, Level::Error,
                "gpu_world_pages_test: FAILED(段 3 の 2 回目のハッシュの列が 1 回目と違う・または動かない)");
            return 1;
        }

        // --- 5. 段 4a: 伝導率を 1000 倍にした表で同じ場面(温度が 1 ティックで動く)---
        const auto boosted = test::MakeWorldPagesTable(CONDUCTIVITY_BOOST);
        const auto boostedRotated = test::MakeWorldPagesRotatedTable(CONDUCTIVITY_BOOST);
        if (!boosted || !boostedRotated) {
            Log(Channel::Gpu, Level::Error, "gpu_world_pages_test: FAILED(伝導率を上げた表を作れない)");
            return 1;
        }

        uint32_t conducted = 0;
        const auto hot = RunEdits(device->Get(), *options, *boosted, *boostedRotated, true, &conducted);
        const auto hotPlayed = RunEdits(device->Get(), *options, *boosted, *boostedRotated, false);
        if (!hot || !hotPlayed) {
            Log(Channel::Gpu, Level::Error, "gpu_world_pages_test: FAILED(段 4a: {})",
                !hot ? hot.error() : hotPlayed.error());
            return 1;
        }

        const bool hotSame = std::ranges::equal(*hot, *hotPlayed,
                                                [](const sim::WorldTickSummary& a, const sim::WorldTickSummary& b) {
                                                    return a.tick == b.tick && a.WorldHash() == b.WorldHash();
                                                });
        if (conducted == 0 || !hotSame || hot->back().WorldHash() == recorded->back().WorldHash()) {
            Log(Channel::Gpu, Level::Error,
                "gpu_world_pages_test: FAILED(段 4a: 伝導で温度が変わったセル {}・2 回で同じ {}・伝導率で結果が変わる "
                "{})",
                conducted, hotSame, hot->back().WorldHash() != recorded->back().WorldHash());
            return 1;
        }

        Log(Channel::Gpu, Level::Info,
            "gpu_world_pages_test: 段 4a の伝導が CPU の参照とビット単位で同じ(16 刻みで温度が変わったセルの延べ {})",
            conducted);

        if (!test::PassesValidation(*device, "gpu_world_pages_test"))
            return 1;

        Log(Channel::Gpu, Level::Info,
            "gpu_world_pages_test: OK(段 3 = 置く・つつく・付け替え・要約・見る体積・段 4a = 温度の伝導が CPU "
            "の参照と同じ・2 "
            "回で同じハッシュ {:016x})",
            recorded->back().WorldHash());
        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::span(argv, static_cast<size_t>(argc)));
    SingletonFinalizer::Finalize();
    return exitCode;
}
