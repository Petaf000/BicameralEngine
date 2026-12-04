// gpu_world_test.cpp — 新しい世界の骨組み GpuWorld(sim/gpu_world。R-6・T-1434・ADR-0557)を、窓のフレームのループと同じ形で回す:
// 枠 4 つに 1 フレーム 4 刻みずつ記録して投げ、毎刻みは待たず、フェンスで枠の数だけ遅れて読む(design-rehome §2.3)。
// 刻み 0 に箱を酸素の多い空気で満たして真ん中に木を 8 セル置き、刻み 6 に 1 セルへ火を付けて
// (フレーム 0 で渡し、GPU のコマンドのリングで刻みまで待つ。T-1436)64 刻み。
// 合格: 要約が刻みの順に欠けずに読める・火を付けた刻みでハッシュとエネルギーが変わる・見る体積に置いた物と火の温度が見える・
// 燃えた(火のセルのセルロースが減った)・刻みを過ぎたコマンドは出来事として捨てられる・
// 当てたコマンドが GPU の出来事(置いた 9・つついた 1。場所は世界の mm の形の真ん中のセルの中心。T-1435)になる・
// 同じ機械で 2 回流すと要約の列と見る体積が同じ(D-709)。
// 世界の長さのコマンド(T-1500): 箱 16³ を世界のセル (8, 8, 8) に置き、見る体積 32³(世界の原点から)で、世界の mm の置く・つつくが
// 箱のセルに当たる(箱の外は当たらない)・出来事の場所が世界の mm・見る体積の箱の外は空・描画の抽出の並びの残り(活性の印・覗き・物の数)。
// 保存点(R-8a・T-1512): 刻み 0・8・16 で写しても要約は同じ・戻して同じコマンドを足し直すと最初から流した要約と同じ・使ったチャンクは丸ごと × 3 以下・
// プールが尽きた保存点は戻れない印になる。
// 細かくする(T-1557・ADR-0614): 細かくできる箱(根 1・枠 LAB_DEFAULT_REFINE_BLOCKS)で刻み 0 に木の周りを 2 段細かくする印を足すと、
// 見る体積の細かくした所に穴が無い(覆われたセルを葉の平均で書く)・細かくした空気のセルの窒素が細かくしない空気と同じ・
// 固い物の印は木にあり空気に無い・同じ機械で 2 回 = 同じ要約と見る体積。
// CPU とのビット一致は比べない(D-709。CPU とは許容誤差で比べる試験は gpu_world_reference。T-1436)。引数は gpu_test_options.h。
#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <span>
#include <utility>
#include <vector>

#include "core/log.h"
#include "core/singleton.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"
#include "reaction_test_table.h"
#include "sim/cell_coarsen.h"
#include "sim/cell_page_store.h"
#include "sim/gpu_world.h"
#include "sim/lab_box.h"
#include "sim/world_command.h"

using namespace bicameral;

namespace {

    constexpr uint32_t TICKS_PER_FRAME = 4;
    constexpr uint32_t FRAME_COUNT = 16;  // 64 刻み
    constexpr uint32_t TICK_COUNT = TICKS_PER_FRAME * FRAME_COUNT;
    constexpr uint64_t IGNITE_TICK = 6;
    constexpr uint32_t LATE_FRAME = 5;  // このフレームで刻みを過ぎたコマンドを 1 つ渡す
    constexpr uint64_t LATE_TICK = 10;
    constexpr uint32_t ROOM_MILLIKELVIN = 300000;
    constexpr uint32_t IGNITE_MILLIKELVIN = 1500000;
    constexpr sim::LabCellPosition IGNITE_CELL = {.x = 3, .y = 3, .z = 3};

    // --- 世界の長さのコマンドの場面(T-1500)---
    constexpr uint32_t WC_BOX_ORIGIN = 8;    // 箱の角(世界のセル)
    constexpr uint32_t WC_VIEW_SIDE = 32;    // 見る体積の 1 辺(世界の原点から)
    constexpr uint32_t WC_CENTER_CELL = 12;  // 木の直方体の中心(世界のセル)
    constexpr int64_t WC_CENTER_MM = (int64_t{WC_CENTER_CELL} * 500) + 250;
    // 根が立方体に並ばない箱(T-1558): 16×8×16 セル = 世界のセル [8, 24) × [8, 16) × [8, 24)
    constexpr lab::LabBoxShape WC_SHAPE = {.rootsX = 2, .rootsY = 1, .rootsZ = 2, .refineBlocks = 0};
    constexpr uint32_t WC_ABOVE_BOX_CELL = 20;  // 箱の上(y)の外・x と z は箱の中
    // 細かくした空気のセルの窒素の量の、細かくしない空気との差の許し(葉へ配る時の端数。µmol)
    constexpr uint32_t REFINED_AMOUNT_SLACK = 64;

    struct Scene {
        std::vector<sim::Command> placeCommands;  // フレーム 0 で渡す(火を付けるのは刻み IGNITE_TICK)
        sim::Command lateCommand;
        uint32_t oxygen = 0;
        uint32_t cellulose = 0;
        uint32_t nitrogen = 0;
        uint64_t woodCellulose = 0;         // 木 1 セルのセルロース(µmol)
        sim::GpuWorldOptions worldOptions;  // listType は試験の引数で上書き
    };

    struct RunResult {
        std::vector<sim::WorldTickSummary> summaries;
        std::vector<sim::WorldEvent> events;
        std::vector<uint32_t> view;
        uint64_t viewBytes = 0;  // 見る体積の書き先の大きさ(固い物の印の区画を持つかを見る。T-1441)
        uint32_t assertCount = 0;
        uint32_t droppedEvents = 0;
        uint64_t summaryGpuTicks = 0;  // 要約の段の GPU の時間の和(計測。T-1435)
        uint64_t unitGpuTicks = 0;
        uint64_t timestampFrequency = 0;
    };

    std::expected<Scene, std::string> MakeScene(const sim::BakedReactionTable& table) {
        Scene scene;
        scene.oxygen = table.SpeciesId("oxygen");
        scene.cellulose = table.SpeciesId("cellulose");
        scene.nitrogen = table.SpeciesId("nitrogen");

        const std::vector<sim::LabMaterial> materials = sim::MakeLabMaterials(table);
        const auto wood = std::ranges::find_if(materials, [](const sim::LabMaterial& m) { return m.name == "木"; });
        if (wood == materials.end())
            return std::unexpected("木の材料が無い");

        for (const sim::SpeciesAmount& entry : wood->contents)
            scene.woodCellulose += entry.species == scene.cellulose ? entry.amount : 0;

        // --- 刻み 0: 箱全体を酸素の多い 200 kPa の空気に・真ん中に木を 8 セル。刻み IGNITE_TICK: 1 セルに火 ---
        const std::array<sim::SpeciesAmount, 2> atmosphere = {
            sim::SpeciesAmount{.species = scene.oxygen, .amount = sim::LabGasMicromoles(60000, ROOM_MILLIKELVIN)},
            sim::SpeciesAmount{.species = scene.nitrogen, .amount = sim::LabGasMicromoles(140000, ROOM_MILLIKELVIN)}};
        uint32_t sequence = 0;
        scene.placeCommands.push_back(
            sim::MakeLabFillRegionCommand(0, sequence++, sim::LabWholeBox(), atmosphere, ROOM_MILLIKELVIN));
        for (uint32_t i = 0; i < 8; ++i) {
            const sim::LabCellPosition cell{.x = 3 + (i & 1u), .y = 3 + ((i >> 1) & 1u), .z = 3 + (i >> 2)};
            scene.placeCommands.push_back(
                sim::MakeLabFillCommand(0, sequence++, cell, wood->contents, ROOM_MILLIKELVIN));
        }

        scene.placeCommands.push_back(
            sim::MakeLabTemperatureCommand(IGNITE_TICK, sequence++, IGNITE_CELL, IGNITE_MILLIKELVIN));
        scene.lateCommand = sim::MakeLabTemperatureCommand(LATE_TICK, sequence++, IGNITE_CELL, ROOM_MILLIKELVIN);
        scene.worldOptions.viewSpecies = {scene.oxygen, scene.cellulose, scene.nitrogen};

        return scene;
    }

    // 細かくする場面(T-1557): MakeScene の刻み 0 のコマンドの後ろに、(4..5)³ を 2 段細かくする印を足す(並びの番号はその後ろの
    // コマンドを 1 つずつずらす)。細かくなるのは八分の一ごと = 箱のセル (4..7)³(木の 1 セル (4, 4, 4) を含み、火のセル (3, 3, 3)と
    // 角 (0, 0, 0) は細かくならない)。固い物の印の区画も持つ
    constexpr sim::LabCellRange REFINE_RANGE = {.low = {.x = 4, .y = 4, .z = 4}, .high = {.x = 5, .y = 5, .z = 5}};
    constexpr sim::LabCellPosition REFINED_AIR_CELL = {.x = 6, .y = 6, .z = 6};

    std::expected<Scene, std::string> MakeRefineScene(const sim::BakedReactionTable& table) {
        auto scene = MakeScene(table);
        if (!scene)
            return scene;

        scene->worldOptions.shape = {
            .rootsX = 1, .rootsY = 1, .rootsZ = 1, .refineBlocks = sim::LAB_DEFAULT_REFINE_BLOCKS};
        scene->worldOptions.viewSolidMark = true;
        const auto later = std::ranges::find_if(scene->placeCommands,
                                                [](const sim::Command& command) { return command.targetTick > 0; });
        if (later == scene->placeCommands.end())
            return std::unexpected("場面に刻み 0 より後のコマンドが無い");

        const uint32_t sequence = later->sequence;
        for (auto command = later; command != scene->placeCommands.end(); ++command)
            command->sequence += 1;

        scene->lateCommand.sequence += 1;
        scene->placeCommands.insert(later,
                                    sim::MakeLabRefineCommand(0, sequence, REFINE_RANGE, lab::LAB_MAX_REFINE_LEVELS));

        return scene;
    }

    // 細かくする場面の合格: 箱のどのセルも温度と窒素がある(細かくした所に穴が無い)・細かくした空気のセルの窒素が細かくしない角の
    // 空気とほぼ同じ(細かくしても濃度は同じ。葉への配り方の端数だけ)・火のセルは熱い・固い物の印は木にあり空気に無い
    std::expected<void, std::string> CheckRefineView(const RunResult& run, const Scene& scene) {
        constexpr uint32_t SIDE = sim::LAB_BOX_EDGE;
        if (run.assertCount != 0 || run.summaries.size() != TICK_COUNT)
            return std::unexpected(std::format("assert {} 件・要約 {} 個", run.assertCount, run.summaries.size()));

        const auto cell = [&](uint32_t x, uint32_t y, uint32_t z) {
            return std::span(run.view).subspan(size_t{x + (SIDE * (y + (SIDE * z)))} * gpuworld::GW_VIEW_CELL_WORDS,
                                               gpuworld::GW_VIEW_CELL_WORDS);
        };
        for (uint32_t index = 0; index < SIDE * SIDE * SIDE; ++index) {
            const auto values = cell(index % SIDE, (index / SIDE) % SIDE, index / (SIDE * SIDE));
            if (values[0] == 0 || values[3] == 0)
                return std::unexpected(
                    std::format("見る体積のセル {} の温度 {} mK・窒素 {}(穴)", index, values[0], values[3]));
        }

        const uint32_t cornerNitrogen = cell(0, 0, 0)[3];
        const uint32_t refinedNitrogen = cell(REFINED_AIR_CELL.x, REFINED_AIR_CELL.y, REFINED_AIR_CELL.z)[3];
        const uint32_t difference = cornerNitrogen > refinedNitrogen ? cornerNitrogen - refinedNitrogen
                                                                     : refinedNitrogen - cornerNitrogen;
        if (difference > REFINED_AMOUNT_SLACK) {
            return std::unexpected(std::format("細かくした空気の窒素 {}・角の空気 {}(差 {})", refinedNitrogen,
                                               cornerNitrogen, difference));
        }

        const auto fire = cell(IGNITE_CELL.x, IGNITE_CELL.y, IGNITE_CELL.z);
        if (fire[0] <= ROOM_MILLIKELVIN + 100000 || fire[2] >= scene.woodCellulose)
            return std::unexpected(std::format("火のセルの温度 {} mK・セルロース {}", fire[0], fire[2]));

        // --- 固い物の印(木の 8 セルのどれか・細かくした空気のセルと角は無い)---
        const uint32_t offset = gpuworld::GwViewSolidMarkOffset(SIDE);
        if (run.view.size() != offset + gpuworld::GwViewSolidMarkWords(SIDE))
            return std::unexpected("固い物の印の区画が無い");

        const auto solid = [&](uint32_t x, uint32_t y, uint32_t z) {
            const uint32_t index = x + (SIDE * (y + (SIDE * z)));
            return ((run.view[offset + (index / 32)] >> (index % 32)) & 1u) != 0;
        };
        uint32_t woodSolid = 0;
        for (uint32_t i = 0; i < 8; ++i)
            woodSolid += solid(3 + (i & 1u), 3 + ((i >> 1) & 1u), 3 + (i >> 2)) ? 1 : 0;

        if (woodSolid == 0 || solid(0, 0, 0) || solid(REFINED_AIR_CELL.x, REFINED_AIR_CELL.y, REFINED_AIR_CELL.z))
            return std::unexpected(std::format("固い物の印: 木 {} / 8・空気の角 {}", woodSolid, solid(0, 0, 0)));

        return {};
    }

    // 世界の長さのコマンドの場面(T-1500): 刻み 0 に箱を空気で満たし(実験室の範囲のコマンドはそのまま当たる)、世界の mm で木の直方体
    // (中心 = 世界のセル WC_CENTER_CELL・半幅 1 セル = 3³)と箱の外の直方体(当たらない)を置く。刻み IGNITE_TICK に中心をつつく
    std::expected<Scene, std::string> MakeWorldCommandScene(const sim::BakedReactionTable& table) {
        auto scene = MakeScene(table);
        if (!scene)
            return scene;

        scene->worldOptions.shape = WC_SHAPE;
        scene->worldOptions.boxOriginCells = {WC_BOX_ORIGIN, WC_BOX_ORIGIN, WC_BOX_ORIGIN};
        scene->worldOptions.viewCellsPerSide = WC_VIEW_SIDE;
        scene->worldOptions.viewSolidMark = true;  // エディタの形(固い物の印の区画を持つ。T-1441・D-733)

        const std::vector<sim::LabMaterial> materials = sim::MakeLabMaterials(table);
        const auto wood = std::ranges::find_if(materials, [](const sim::LabMaterial& m) { return m.name == "木"; });
        std::vector<sim::WorldPlaceAmount> woodDensity;
        for (const sim::SpeciesAmount& entry : wood->contents) {
            woodDensity.push_back(
                {.species = entry.species, .micromolesPerCubicMeter = sim::DensityFromCellAmount(entry.amount, 500)});
        }

        const std::array<sim::SpeciesAmount, 2> atmosphere = {
            sim::SpeciesAmount{.species = scene->oxygen, .amount = sim::LabGasMicromoles(60000, ROOM_MILLIKELVIN)},
            sim::SpeciesAmount{.species = scene->nitrogen, .amount = sim::LabGasMicromoles(140000, ROOM_MILLIKELVIN)}};
        const sim::WorldPointMm center{.x = WC_CENTER_MM, .y = WC_CENTER_MM, .z = WC_CENTER_MM};
        const sim::WorldPlace woodBox{.center = center,
                                      .size1Mm = 500,
                                      .size2Mm = 500,
                                      .size3Mm = 500,
                                      .kind = sim::WorldPlaceKind::Box,
                                      .temperatureMilliKelvin = ROOM_MILLIKELVIN};
        sim::WorldPlace outside = woodBox;
        outside.center = {.x = 100, .y = 100, .z = 100};

        uint32_t sequence = 0;
        scene->placeCommands = {
            sim::MakeLabFillRegionCommand(0, sequence++, sim::LabWholeBox(WC_SHAPE), atmosphere, ROOM_MILLIKELVIN)};
        scene->placeCommands.push_back(sim::MakeWorldPlaceCommand(0, sequence++, woodBox, woodDensity));
        scene->placeCommands.push_back(sim::MakeWorldPlaceCommand(0, sequence++, outside, woodDensity));
        scene->placeCommands.push_back(sim::MakeWorldPokeCommand(IGNITE_TICK, sequence++, center));
        scene->lateCommand = sim::MakeWorldPokeCommand(LATE_TICK, sequence++, center);

        return scene;
    }

    void WaitFence(ID3D12Fence* fence, uint64_t value) {
        if (fence->GetCompletedValue() < value)
            static_cast<void>(fence->SetEventOnCompletion(value, nullptr));  // nullptr = 終わるまで待つ
    }

    void Collect(sim::GpuWorld& world, uint32_t slot, RunResult& result) {
        const sim::WorldFrameReadback readback = world.ReadFrame(slot);
        result.summaries.insert(result.summaries.end(), readback.summaries.begin(), readback.summaries.end());
        result.events.insert(result.events.end(), readback.events.begin(), readback.events.end());
        result.assertCount += readback.debugAssertCount;
        result.droppedEvents += readback.droppedEventCount;
        for (const uint64_t ticks : world.LastSummaryGpuTicks())
            result.summaryGpuTicks += ticks;

        for (const uint64_t ticks : readback.unitGpuTicks)
            result.unitGpuTicks += ticks;
    }

    // 見る体積の書き先を読む(描画と同じく、書いたリストが終わった後に別のリストで写す)
    std::expected<std::vector<uint32_t>, std::string> ReadView(ID3D12Device5* device, gpu::ImmediateQueue& queue,
                                                               const sim::World& world, uint32_t target) {
        const sim::WorldViewVolume volume = world.ViewVolume();
        const uint32_t solidMarkWords = volume.solidMark ? gpuworld::GwViewSolidMarkWords(volume.cellsPerSide) : 0;
        std::vector<uint32_t> words(gpuworld::GwViewWords(volume.cellsPerSide) + solidMarkWords);
        const auto readback = gpu::CreateBuffer(device, words.size() * 4, gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = queue.Begin();
        if (!readback || list == nullptr)
            return std::unexpected("見る体積の読み戻しを作れない");

        list->CopyBufferRegion(readback.Get(), 0, world.ViewTarget(target), 0, words.size() * 4);
        if (!queue.ExecuteAndWait() || !gpu::ReadBuffer(readback.Get(), std::as_writable_bytes(std::span(words))))
            return std::unexpected("見る体積を読めない");

        return words;
    }

    // フレーム frame に渡すコマンド
    std::span<const sim::Command> FrameCommands(const Scene& scene, uint32_t frame) {
        if (frame == 0)
            return scene.placeCommands;

        if (frame == LATE_FRAME)
            return {&scene.lateCommand, 1};

        return {};
    }

    // 世界を作り、FRAME_COUNT フレームを待たずに投げて、枠の数だけ遅れて読む
    std::expected<RunResult, std::string> RunWorld(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                   const sim::BakedReactionTable& table, const Scene& scene) {
        auto queue = gpu::ImmediateQueue::Create(device, options.queueType);
        if (!queue)
            return std::unexpected(queue.error());

        ComPtr<ID3D12Fence> fence;
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("フェンスを作れない");

        sim::GpuWorldOptions worldOptions = scene.worldOptions;
        worldOptions.listType = options.queueType;
        auto created = sim::GpuWorld::Create(device, table, worldOptions);
        if (!created)
            return std::unexpected(created.error());

        sim::GpuWorld& world = **created;
        const uint32_t slots = world.FrameSlotCount();
        const uint32_t viewTarget = (FRAME_COUNT - 1) % world.ViewVolume().targetCount;
        RunResult result;
        if (FAILED(queue->Native()->GetTimestampFrequency(&result.timestampFrequency)))
            return std::unexpected("タイムスタンプの周波数を読めない");
        for (uint32_t frame = 0; frame < FRAME_COUNT; ++frame) {
            const uint32_t slot = frame % slots;
            if (frame >= slots) {
                WaitFence(fence.Get(), frame - slots + 1);  // この枠の前のフレームだけ待つ(毎刻みは待たない)
                Collect(world, slot, result);
            }

            const sim::WorldFrameInput input{.firstTick = uint64_t{frame} * TICKS_PER_FRAME,
                                             .unitCount = TICKS_PER_FRAME * world.UnitsPerTick(),
                                             .extract = frame == FRAME_COUNT - 1,
                                             .extractionTarget = viewTarget,
                                             .writeSolidMark = world.ViewVolume().solidMark,
                                             .commands = FrameCommands(scene, frame)};
            ID3D12CommandList* list = world.RecordFrame(slot, input);
            if (list == nullptr)
                return std::unexpected(std::format("フレーム {} を記録できない", frame));

            queue->Native()->ExecuteCommandLists(1, &list);
            if (FAILED(queue->Native()->Signal(fence.Get(), frame + 1)))
                return std::unexpected("フェンスを打てない");
        }

        // --- 残りの枠を順に読む ---
        WaitFence(fence.Get(), FRAME_COUNT);
        for (uint32_t frame = FRAME_COUNT - slots; frame < FRAME_COUNT; ++frame)
            Collect(world, frame % slots, result);

        auto view = ReadView(device, *queue, world, viewTarget);
        if (!view)
            return std::unexpected(view.error());

        result.view = std::move(*view);
        result.viewBytes = world.ViewTarget(viewTarget)->GetDesc().Width;

        return result;
    }

    // GPU の時間の和 ticks を 1 刻みの平均(ns)に
    uint64_t PerTickNs(const RunResult& run, uint64_t ticks) {
        return ticks * 1000000000 / std::max<uint64_t>(run.timestampFrequency, 1) / TICK_COUNT;
    }

    // 出来事: 刻みを過ぎたコマンド 1・置いた 9(刻み 0)・つついた 1(刻み IGNITE_TICK・火のセルの中心)。場所は世界の mm(T-1435)
    std::expected<void, std::string> CheckEvents(const RunResult& run) {
        const auto count = [&](sim::WorldEventType type) {
            return std::ranges::count_if(run.events, [&](const sim::WorldEvent& event) { return event.type == type; });
        };
        if (run.droppedEvents != 0 || count(sim::WorldEventType::CommandLate) != 1 ||
            count(sim::WorldEventType::PlaceApplied) != 9 || count(sim::WorldEventType::PokeApplied) != 1) {
            return std::unexpected(std::format("出来事が {} 件(落とした {})", run.events.size(), run.droppedEvents));
        }

        const auto cellCenterMm = [](uint32_t cell) {
            return int64_t{cell} * 500 + 250;
        };
        const sim::WorldPointMm fire{
            .x = cellCenterMm(IGNITE_CELL.x), .y = cellCenterMm(IGNITE_CELL.y), .z = cellCenterMm(IGNITE_CELL.z)};
        for (const sim::WorldEvent& event : run.events) {
            const bool poke = event.type == sim::WorldEventType::PokeApplied;
            const bool place = event.type == sim::WorldEventType::PlaceApplied;
            if (poke && (event.tick != IGNITE_TICK || event.place != fire))
                return std::unexpected(std::format("つついた出来事の刻み {}", event.tick));

            if (place && (event.tick != 0 || !event.place))
                return std::unexpected(std::format("置いた出来事の刻み {}", event.tick));
        }

        // 箱全体を満たす範囲の中心は真ん中のセル(3, 3, 3)= 火のセルと同じ中心
        const bool wholeBox = std::ranges::any_of(run.events, [&](const sim::WorldEvent& event) {
            return event.type == sim::WorldEventType::PlaceApplied && event.place == fire;
        });
        if (!wholeBox)
            return std::unexpected("箱全体を満たした出来事の場所が真ん中のセルでない");

        return {};
    }

    // 要約の列: 刻みの順に欠けない・火を付けた刻みでハッシュとエネルギーが変わる・刻みを過ぎたコマンドの出来事
    std::expected<void, std::string> CheckSummaries(const RunResult& run) {
        if (run.assertCount != 0)
            return std::unexpected(std::format("シェーダーの assert が {} 件", run.assertCount));

        if (run.summaries.size() != TICK_COUNT)
            return std::unexpected(std::format("要約の数が {}(期待 {})", run.summaries.size(), TICK_COUNT));

        for (uint32_t i = 0; i < TICK_COUNT; ++i) {
            if (run.summaries[i].tick != i + 1 || run.summaries[i].scheduledBlocks != 1)
                return std::unexpected(std::format("要約 {} の刻み {}・ブロック {}", i, run.summaries[i].tick,
                                                   run.summaries[i].scheduledBlocks));
        }

        // S(IGNITE_TICK) は火の前・S(IGNITE_TICK + 1) は火を当てた刻みの後
        const sim::WorldTickSummary& before = run.summaries[IGNITE_TICK - 1];
        const sim::WorldTickSummary& after = run.summaries[IGNITE_TICK];
        if (before.cellHash == after.cellHash ||
            static_cast<int64_t>(after.energy) <= static_cast<int64_t>(before.energy)) {
            return std::unexpected("火を付けた刻みでハッシュかエネルギーが変わらない");
        }

        return CheckEvents(run);
    }

    // 見る体積: 火のセルは熱く、セルロースが減った・空気のセルに酸素と窒素・セルロースは木の所だけ
    std::expected<void, std::string> CheckView(const RunResult& run, const Scene& scene, uint32_t side) {
        // エディタでない形(ゲームの実行)は固い物の印の区画を持たない = 書き先は前と同じ大きさ(T-1441・D-733)
        if (run.viewBytes != uint64_t{gpuworld::GwViewWords(side)} * 4)
            return std::unexpected(
                std::format("見る体積の書き先 {} バイト(区画を持たない形の大きさでない)", run.viewBytes));

        const auto cell = [&](uint32_t x, uint32_t y, uint32_t z) {
            return std::span(run.view).subspan(size_t{x + (side * (y + (side * z)))} * gpuworld::GW_VIEW_CELL_WORDS,
                                               gpuworld::GW_VIEW_CELL_WORDS);
        };

        const auto fire = cell(IGNITE_CELL.x, IGNITE_CELL.y, IGNITE_CELL.z);
        if (fire[0] <= ROOM_MILLIKELVIN + 100000 || fire[2] >= scene.woodCellulose) {
            return std::unexpected(
                std::format("火のセルの温度 {} mK・セルロース {}(置いた量 {})", fire[0], fire[2], scene.woodCellulose));
        }

        const auto air = cell(0, 0, 0);
        if (air[0] == 0 || air[1] == 0 || air[2] != 0 || air[3] == 0) {
            return std::unexpected(
                std::format("空気のセルが {} mK・酸素 {}・セルロース {}・窒素 {}", air[0], air[1], air[2], air[3]));
        }

        return {};
    }

    // 世界の長さのコマンドの場面の合格(T-1500)
    // 固い物の印の区画(T-1441・D-733。エディタの形の世界だけ持つ): 箱の外と空気のセルは 0・置いた木(燃え残り)は 1
    std::expected<void, std::string> CheckSolidMark(const RunResult& run, uint32_t side) {
        const uint32_t offset = gpuworld::GwViewSolidMarkOffset(side);
        if (run.view.size() != offset + gpuworld::GwViewSolidMarkWords(side) ||
            run.viewBytes != uint64_t{run.view.size()} * 4) {
            return std::unexpected(std::format("固い物の印の区画が無い(書き先 {} バイト)", run.viewBytes));
        }

        const auto solid = [&](uint32_t x, uint32_t y, uint32_t z) {
            const uint32_t index = x + (side * (y + (side * z)));
            return ((run.view[offset + (index / 32)] >> (index % 32)) & 1u) != 0;
        };
        const std::array<uint32_t, 3> boxCells = sim::GpuWorldBoxCells(WC_SHAPE);
        const auto inBox = [&](uint32_t value, size_t axis) {
            return value >= WC_BOX_ORIGIN && value < WC_BOX_ORIGIN + boxCells.at(axis);
        };
        uint32_t solidCells = 0;
        for (uint32_t z = 0; z < side; ++z) {
            for (uint32_t y = 0; y < side; ++y) {
                for (uint32_t x = 0; x < side; ++x) {
                    if (!solid(x, y, z))
                        continue;

                    if (!inBox(x, 0) || !inBox(y, 1) || !inBox(z, 2))
                        return std::unexpected(std::format("箱の外のセル ({}, {}, {}) に固い物の印", x, y, z));

                    ++solidCells;
                }
            }
        }

        const bool air = solid(WC_BOX_ORIGIN, WC_BOX_ORIGIN, WC_BOX_ORIGIN);
        const bool wood = solid(WC_CENTER_CELL + 1, WC_CENTER_CELL - 1, WC_CENTER_CELL);
        if (air || !wood || solidCells > 27) {
            return std::unexpected(
                std::format("固い物の印: 空気の角 {}・木 {}・印のセル {}(木の直方体は 27)", air, wood, solidCells));
        }

        return {};
    }

    std::expected<void, std::string> CheckWorldCommands(const RunResult& run, const Scene& scene) {
        if (run.assertCount != 0 || run.summaries.size() != TICK_COUNT)
            return std::unexpected(std::format("assert {} 件・要約 {} 個", run.assertCount, run.summaries.size()));

        // --- 出来事: 満たす・木を置く(箱の外は無し)・つつく・刻みを過ぎた。場所は世界の mm ---
        const sim::WorldPointMm center{.x = WC_CENTER_MM, .y = WC_CENTER_MM, .z = WC_CENTER_MM};
        const auto count = [&](sim::WorldEventType type, bool atCenter) {
            return std::ranges::count_if(run.events, [&](const sim::WorldEvent& event) {
                return event.type == type && (!atCenter || event.place == center);
            });
        };
        if (count(sim::WorldEventType::PlaceApplied, false) != 2 ||
            count(sim::WorldEventType::PlaceApplied, true) != 1 || count(sim::WorldEventType::PokeApplied, true) != 1 ||
            count(sim::WorldEventType::CommandLate, false) != 1) {
            return std::unexpected(std::format("世界のコマンドの出来事が {} 件", run.events.size()));
        }

        // --- 見る体積(32³・世界の原点から): 木の中心は燃えた・箱の外は空・箱の中は空気 ---
        const uint32_t side = WC_VIEW_SIDE;
        const auto cell = [&](uint32_t x, uint32_t y, uint32_t z) {
            return std::span(run.view).subspan(size_t{x + (side * (y + (side * z)))} * gpuworld::GW_VIEW_CELL_WORDS,
                                               gpuworld::GW_VIEW_CELL_WORDS);
        };
        const auto fire = cell(WC_CENTER_CELL, WC_CENTER_CELL, WC_CENTER_CELL);
        const auto wood = cell(WC_CENTER_CELL + 1, WC_CENTER_CELL - 1, WC_CENTER_CELL);
        if (fire[0] <= ROOM_MILLIKELVIN + 100000 || fire[2] >= scene.woodCellulose || wood[2] == 0) {
            return std::unexpected(std::format("木の中心の温度 {} mK・セルロース {}(置いた量 {})・隣の木 {}", fire[0],
                                               fire[2], scene.woodCellulose, wood[2]));
        }

        // 箱の上の外(根が立方体に並ばない箱 = 見る体積は箱より広い。T-1558)も空
        const auto outside = cell(0, 0, 0);
        const auto above = cell(WC_CENTER_CELL, WC_ABOVE_BOX_CELL, WC_CENTER_CELL);
        const auto air = cell(WC_BOX_ORIGIN, WC_BOX_ORIGIN, WC_BOX_ORIGIN);
        if (outside[0] != 0 || outside[1] != 0 || above[0] != 0 || above[1] != 0 || air[0] == 0 || air[1] == 0 ||
            air[2] != 0) {
            return std::unexpected(
                std::format("箱の外 {} mK・箱の上 {} mK・箱の角 {} mK・酸素 {}", outside[0], above[0], air[0], air[1]));
        }

        // --- 描画の抽出の並びの残り: 活性の印(箱に掛かるブロックだけ)・覗きの段の数 0・物の数 0 ---
        const uint32_t blocks = gpuworld::GwViewBlocksPerSide(side);
        const auto block = [&](uint32_t x, uint32_t y, uint32_t z) {
            return run.view[gpuworld::GwViewBlockOffset(side) + x + (blocks * (y + (blocks * z)))];
        };
        const uint32_t inBox = WC_CENTER_CELL / gpuworld::GW_VIEW_BLOCK_EDGE;
        const uint32_t aboveBox = WC_ABOVE_BOX_CELL / gpuworld::GW_VIEW_BLOCK_EDGE;
        if (block(0, 0, 0) != 0 || block(inBox, inBox, inBox) != 1 || block(inBox, aboveBox, inBox) != 0 ||
            run.view[gpuworld::GwViewPeekOffset(side)] != 0 || run.view[gpuworld::GwViewBodyOffset(side)] != 0) {
            return std::unexpected("見る体積の活性の印・覗き・物の欄が描画の並びでない");
        }

        return CheckSolidMark(run, side);
    }

    // --- 保存点と戻す(R-8a・T-1512)---

    // 1 フレームずつ投げて待つ(保存点の試験は待ってよい。読む形は窓と同じ ReadFrame)
    struct SaveDriver {
        gpu::ImmediateQueue* queue = nullptr;
        ID3D12Fence* fence = nullptr;
        sim::GpuWorld* world = nullptr;
        uint64_t fenceValue = 0;
        uint32_t frame = 0;
        uint64_t endTick = TICK_COUNT;          // Run が止まる刻み
        const sim::World* adoptNext = nullptr;  // 次のフレームで写す元(スナップショットの早送り。1 回だけ)

        // 刻み firstTick から TICKS_PER_FRAME 刻み。要約を summaries へ
        std::expected<void, std::string> Step(uint64_t firstTick, std::span<const sim::Command> commands,
                                              uint32_t saveTo, uint32_t restoreFrom,
                                              std::vector<sim::WorldTickSummary>& summaries) {
            const uint32_t slot = frame++ % world->FrameSlotCount();
            const sim::WorldFrameInput input{.firstTick = firstTick,
                                             .unitCount = TICKS_PER_FRAME * world->UnitsPerTick(),
                                             .commands = commands,
                                             .saveTo = saveTo,
                                             .restoreFrom = restoreFrom,
                                             .adoptFrom = std::exchange(adoptNext, nullptr)};
            ID3D12CommandList* list = world->RecordFrame(slot, input);
            if (list == nullptr)
                return std::unexpected(std::format("刻み {} のフレームを記録できない", firstTick));

            queue->Native()->ExecuteCommandLists(1, &list);
            if (FAILED(queue->Native()->Signal(fence, ++fenceValue)))
                return std::unexpected("フェンスを打てない");

            WaitFence(fence, fenceValue);
            const sim::WorldFrameReadback readback = world->ReadFrame(slot);
            summaries.insert(summaries.end(), readback.summaries.begin(), readback.summaries.end());

            return {};
        }

        // 刻み from から TICK_COUNT まで(最初のフレームだけ commands・saveTo・restoreFrom。saveAt の刻みで saveRow へ写す)
        std::expected<std::vector<sim::WorldTickSummary>, std::string> Run(
            uint64_t from, std::span<const sim::Command> commands, uint32_t restoreFrom,
            std::span<const std::pair<uint64_t, uint32_t>> saves = {}) {
            std::vector<sim::WorldTickSummary> summaries;
            for (uint64_t tick = from; tick < endTick; tick += TICKS_PER_FRAME) {
                uint32_t saveTo = sim::WORLD_NO_SAVE_POINT;
                for (const auto& [saveTick, row] : saves)
                    saveTo = saveTick == tick ? row : saveTo;

                const bool first = tick == from;
                auto stepped = Step(tick, first ? commands : std::span<const sim::Command>{}, saveTo,
                                    first ? restoreFrom : sim::WORLD_NO_SAVE_POINT, summaries);
                if (!stepped)
                    return std::unexpected(stepped.error());
            }

            return summaries;
        }
    };

    // reference(最初から流した要約。刻み 1 から)のうち刻み from より後と同じか
    std::expected<void, std::string> SameAfter(const std::vector<sim::WorldTickSummary>& reference,
                                               const std::vector<sim::WorldTickSummary>& summaries, uint64_t from,
                                               const char* label) {
        const auto expected = std::span(reference).subspan(from);
        if (!std::ranges::equal(expected, summaries)) {
            const auto mismatch = std::ranges::mismatch(expected, summaries);
            const uint64_t tick = mismatch.in1 != expected.end() ? mismatch.in1->tick : UINT64_MAX;
            return std::unexpected(std::format("{}: 刻み {} から最初から流した要約と違う({} / {} 刻み)", label, tick,
                                               summaries.size(), expected.size()));
        }

        return {};
    }

    // 保存点を写しても結果が変わらない・戻して同じコマンドを足し直すと最初から流した要約と同じ(D-709 の同じ機械)・
    // 前の保存点と同じチャンクは共有する・プールが尽きた保存点は戻れない印になる
    std::expected<void, std::string> CheckSavePoints(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                     const sim::BakedReactionTable& table, const Scene& scene,
                                                     const RunResult& reference) {
        auto queue = gpu::ImmediateQueue::Create(device, options.queueType);
        ComPtr<ID3D12Fence> fence;
        if (!queue || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("キューかフェンスを作れない");

        sim::GpuWorldOptions worldOptions = scene.worldOptions;
        worldOptions.listType = options.queueType;
        auto created = sim::GpuWorld::Create(device, table, worldOptions);
        if (!created || !(*created)->CreateSavePoints(device, 3))
            return std::unexpected("保存点のある世界を作れない");

        // --- 最初から: 刻み 0・8・16 で写す(写しても要約は保存点なしと同じ)---
        sim::GpuWorld& world = **created;
        SaveDriver driver{.queue = &*queue, .fence = fence.Get(), .world = &world};
        const std::array<std::pair<uint64_t, uint32_t>, 3> saves = {{{0, 0}, {8, 1}, {16, 2}}};
        auto first = driver.Run(0, scene.placeCommands, sim::WORLD_NO_SAVE_POINT, saves);
        if (!first)
            return std::unexpected(first.error());

        if (auto same = SameAfter(reference.summaries, *first, 0, "写しながら"); !same)
            return same;

        const sim::GpuWorld::SavePointUsage usage = world.SavePointUse();
        Log(Channel::Gpu, Level::Info,
            "gpu_world_test: 保存点 3 個(刻み 0・8・16)で使ったチャンク {} / 丸ごと写すと {}(状態 {} チャンク × "
            "3)・置き場 {} KiB",
            usage.usedChunks, usage.stateChunks * 3, usage.stateChunks, usage.storeBytes >> 10);
        if (usage.usedChunks < usage.stateChunks || usage.usedChunks > usage.stateChunks * 3)
            return std::unexpected(std::format("使ったチャンクの数がおかしい({})", usage.usedChunks));

        // --- 戻す: 刻み 16(前の保存点とチャンクを共有)→ 刻み 8 → 捨てて刻み 0(コマンドを足し直す)---
        const auto commandsFrom = [&](uint64_t tick) {
            std::vector<sim::Command> kept;
            std::ranges::copy_if(scene.placeCommands, std::back_inserter(kept),
                                 [&](const sim::Command& command) { return command.targetTick >= tick; });
            return kept;
        };
        for (const auto& [tick, row] : std::array<std::pair<uint64_t, uint32_t>, 3>{{{16, 2}, {8, 1}, {0, 0}}}) {
            world.DiscardSavePointsAfter(tick);
            if (world.SavePointTick(row) != tick)
                return std::unexpected(std::format("保存点 {} の刻みが {} でない", row, tick));

            const std::vector<sim::Command> commands = commandsFrom(tick);
            auto rerun = driver.Run(tick, commands, row);
            if (!rerun)
                return std::unexpected(rerun.error());

            if (auto same = SameAfter(reference.summaries, *rerun, tick, "戻して流し直す"); !same)
                return same;
        }

        if (world.SavePointTick(1) != UINT64_MAX || world.SavePointTick(2) != UINT64_MAX)
            return std::unexpected("刻み 0 へ戻した後に、後ろの保存点が残っている");

        // --- 小さいプール(1 個を丸ごと写す分だけ): 刻み 0 は写せ、変わった刻み 8 は尽きて戻れない印 → 刻み 0 へは戻れる ---
        worldOptions.savePointPoolChunks = usage.stateChunks;
        auto tight = sim::GpuWorld::Create(device, table, worldOptions);
        if (!tight || !(*tight)->CreateSavePoints(device, 2))
            return std::unexpected("小さいプールの世界を作れない");

        // 同じフェンスを使うので値は続きから(0 から数えると前の値で待たずに読んでしまう)
        SaveDriver tightDriver{
            .queue = &*queue, .fence = fence.Get(), .world = &**tight, .fenceValue = driver.fenceValue};
        const std::array<std::pair<uint64_t, uint32_t>, 2> tightSaves = {{{0, 0}, {8, 1}}};
        auto tightFirst = tightDriver.Run(0, scene.placeCommands, sim::WORLD_NO_SAVE_POINT, tightSaves);
        if (!tightFirst)
            return std::unexpected(tightFirst.error());

        if ((*tight)->SavePointTick(0) != 0 || (*tight)->SavePointTick(1) != UINT64_MAX)
            return std::unexpected("プールが尽きた保存点が戻れない印にならない");

        auto tightRerun = tightDriver.Run(0, scene.placeCommands, 0);
        if (!tightRerun)
            return std::unexpected(tightRerun.error());

        return SameAfter(reference.summaries, *tightRerun, 0, "小さいプールで刻み 0 へ戻す");
    }

    // --- セルのページの器をセーブポイントと早送りに入れる(T-1541・ADR-0598)---

    struct CellPageImages {
        std::vector<uint32_t> side;
        std::vector<uint32_t> bundle;
        bool operator==(const CellPageImages&) const = default;
    };

    CellPageImages ImagesOf(const sim::CellPageStore& store) {
        return {store.SideImage(), store.BundleImage()};
    }

    std::expected<CellPageImages, std::string> ReadCellPages(ID3D12Device5* device, gpu::ImmediateQueue& queue,
                                                             const sim::GpuWorld& world) {
        const ComPtr<ID3D12Resource> sideBack = gpu::CreateBuffer(device, world.CellPageSideBytes(),
                                                                  gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> bundleBack = gpu::CreateBuffer(device, world.CellPageBundleBytes(),
                                                                    gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = queue.Begin();
        if (!sideBack || !bundleBack || list == nullptr)
            return std::unexpected("セルのページの読み戻しを作れない");

        list->CopyBufferRegion(sideBack.Get(), 0, world.CellPageSide(), 0, world.CellPageSideBytes());
        list->CopyBufferRegion(bundleBack.Get(), 0, world.CellPageBundle(), 0, world.CellPageBundleBytes());
        if (!queue.ExecuteAndWait())
            return std::unexpected("セルのページを読み戻せない");

        CellPageImages images{std::vector<uint32_t>(world.CellPageSideBytes() / 4),
                              std::vector<uint32_t>(world.CellPageBundleBytes() / 4)};
        if (!gpu::ReadBuffer(sideBack.Get(), std::as_writable_bytes(std::span(images.side))) ||
            !gpu::ReadBuffer(bundleBack.Get(), std::as_writable_bytes(std::span(images.bundle))))
            return std::unexpected("セルのページを読めない");

        return images;
    }

    // 中身を書く段の代わりに、CPU の器の像をそのまま世界のバッファへ写す(フレームの間)
    bool WriteCellPages(ID3D12Device5* device, gpu::ImmediateQueue& queue, const sim::GpuWorld& world,
                        const sim::CellPageStore& store) {
        const ComPtr<ID3D12Resource> side = gpu::CreateFilledUpload(device,
                                                                    std::as_bytes(std::span(store.SideImage())));
        const ComPtr<ID3D12Resource> bundle = gpu::CreateFilledUpload(device,
                                                                      std::as_bytes(std::span(store.BundleImage())));
        ID3D12GraphicsCommandList10* list = queue.Begin();
        if (!side || !bundle || list == nullptr)
            return false;

        list->CopyBufferRegion(world.CellPageSide(), 0, side.Get(), 0, world.CellPageSideBytes());
        list->CopyBufferRegion(world.CellPageBundle(), 0, bundle.Get(), 0, world.CellPageBundleBytes());
        return queue.ExecuteAndWait();
    }

    // 器を使い始めて両方のフィールドを取り、決まった値を書いた像(seed ごとに違う)
    sim::CellPageStore FilledCellPages(const sim::CellPageStoreSizes& sizes, uint32_t seed) {
        sim::CellPageStore store(sizes);
        std::vector<uint32_t> requests(sizes.poolPages, 0);
        for (uint32_t page = 0; page < sizes.poolPages; page += 1 + (seed % 2))
            requests[page] = cell_page::CPS_REQUEST_USE_PAGE | 1u | 2u;
        store.Step(requests);
        for (uint32_t page = 0; page < sizes.poolPages; ++page) {
            store.SetSideWord(page, cell_page::CP_SIDE_FROZEN + (page % 70),
                              cell_page::CpsFillValue(seed, page, 0, 0xFF));
            store.SetFieldWord(cell_page::CPS_FIELD_BOUNDARY_FRACTION, page, page * 7, seed + page);
            store.SetFieldWord(cell_page::CPS_FIELD_MINUS_FACE_SPEED, page, page, seed * 3 + page);
        }

        return store;
    }

    // セーブポイント: 刻み 0 で空の器(row 0)・器を書き換えて刻み 4 で row 1 → さらに書き換えて row 1 へ戻すと row 1 の像・row 0 へ戻すと空の像。
    // 早送り: 別の世界が写すと写す元の器と同じ像
    std::expected<void, std::string> CheckCellPageSavePoints(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                             const sim::BakedReactionTable& table, const Scene& scene) {
        auto queue = gpu::ImmediateQueue::Create(device, options.queueType);
        ComPtr<ID3D12Fence> fence;
        if (!queue || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("キューかフェンスを作れない");

        sim::GpuWorldOptions worldOptions = scene.worldOptions;
        worldOptions.listType = options.queueType;
        worldOptions.cellPages.poolPages = 16;
        worldOptions.cellPages.fieldCapacity[cell_page::CPS_FIELD_BOUNDARY_FRACTION] = 4;
        worldOptions.cellPages.fieldCapacity[cell_page::CPS_FIELD_MINUS_FACE_SPEED] = 8;
        auto created = sim::GpuWorld::Create(device, table, worldOptions);
        if (!created || !(*created)->CreateSavePoints(device, 2))
            return std::unexpected("セルのページの器と保存点のある世界を作れない");

        sim::GpuWorld& world = **created;
        SaveDriver driver{.queue = &*queue, .fence = fence.Get(), .world = &world};
        std::vector<sim::WorldTickSummary> summaries;
        const CellPageImages empty = ImagesOf(sim::CellPageStore(worldOptions.cellPages));
        const sim::CellPageStore first = FilledCellPages(worldOptions.cellPages, 1);
        const sim::CellPageStore second = FilledCellPages(worldOptions.cellPages, 2);

        // 刻み 0: 最初のフレームが空の器を写してから row 0 へ
        if (auto stepped = driver.Step(0, {}, 0, sim::WORLD_NO_SAVE_POINT, summaries); !stepped)
            return stepped;

        auto start = ReadCellPages(device, *queue, world);
        if (!start || *start != empty)
            return std::unexpected("最初のフレームの後の器が空の像でない");

        // 刻み 4: 書き換えた器を row 1 へ
        if (!WriteCellPages(device, *queue, world, first))
            return std::unexpected("器を写せない");
        if (auto stepped = driver.Step(TICKS_PER_FRAME, {}, 1, sim::WORLD_NO_SAVE_POINT, summaries); !stepped)
            return stepped;

        const sim::GpuWorld::SavePointUsage usage = world.SavePointUse();
        Log(Channel::Gpu, Level::Info, "gpu_world_test: 器ありの保存点 2 個で使ったチャンク {} / 丸ごと写すと {}",
            usage.usedChunks, usage.stateChunks * 2);

        // さらに書き換えて row 1 へ戻す → row 1 の像
        if (!WriteCellPages(device, *queue, world, second))
            return std::unexpected("器を写せない");
        world.DiscardSavePointsAfter(TICKS_PER_FRAME);
        if (auto stepped = driver.Step(TICKS_PER_FRAME, {}, sim::WORLD_NO_SAVE_POINT, 1, summaries); !stepped)
            return stepped;

        auto restored = ReadCellPages(device, *queue, world);
        if (!restored || *restored != ImagesOf(first))
            return std::unexpected("row 1 へ戻した器が写した時の像でない");

        // row 0 へ戻す → 空の像
        world.DiscardSavePointsAfter(0);
        if (auto stepped = driver.Step(0, {}, sim::WORLD_NO_SAVE_POINT, 0, summaries); !stepped)
            return stepped;

        auto restoredEmpty = ReadCellPages(device, *queue, world);
        if (!restoredEmpty || *restoredEmpty != empty)
            return std::unexpected("row 0 へ戻した器が空の像でない");

        // --- 早送り: 写す元(world)に second を写し、別の世界が刻み 4 で写す → second の像 ---
        if (!WriteCellPages(device, *queue, world, second))
            return std::unexpected("器を写せない");

        auto copy = sim::GpuWorld::Create(device, table, worldOptions);
        if (!copy)
            return std::unexpected("写す側の世界を作れない");

        SaveDriver copyDriver{
            .queue = &*queue, .fence = fence.Get(), .world = &**copy, .fenceValue = driver.fenceValue};
        if (auto stepped = copyDriver.Step(0, {}, sim::WORLD_NO_SAVE_POINT, sim::WORLD_NO_SAVE_POINT, summaries);
            !stepped)
            return stepped;

        copyDriver.adoptNext = &world;
        if (auto stepped = copyDriver.Step(TICKS_PER_FRAME, {}, sim::WORLD_NO_SAVE_POINT, sim::WORLD_NO_SAVE_POINT,
                                           summaries);
            !stepped)
            return stepped;

        auto adopted = ReadCellPages(device, *queue, **copy);
        if (!adopted || *adopted != ImagesOf(second))
            return std::unexpected("早送りで写した器が写す元の像でない");

        Log(Channel::Gpu, Level::Info, "gpu_world_test: セルのページの器はセーブポイントに戻る・早送りで写る(OK)");
        return {};
    }

    // --- C-6 の制御を世界の中で回す(T-1565・ADR-0607)---

    // 要求の語を世界のバッファへ写す(フレームの間。法則の段の代わり = フレームの最初のティックの器の段が当てる)
    bool WriteCellPageRequests(ID3D12Device5* device, gpu::ImmediateQueue& queue, const sim::GpuWorld& world,
                               std::span<const uint32_t> requests) {
        const ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(device, std::as_bytes(requests));
        ID3D12GraphicsCommandList10* list = queue.Begin();
        if (!upload || list == nullptr)
            return false;

        list->CopyBufferRegion(world.CellPageRequests(), 0, upload.Get(), 0, requests.size_bytes());
        return queue.ExecuteAndWait();
    }

    std::expected<std::vector<uint32_t>, std::string> ReadCellCoarsen(ID3D12Device5* device, gpu::ImmediateQueue& queue,
                                                                      const sim::GpuWorld& world) {
        const ComPtr<ID3D12Resource> back = gpu::CreateBuffer(device, world.CellCoarsenBytes(),
                                                              gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = queue.Begin();
        if (!back || list == nullptr)
            return std::unexpected("制御の読み戻しを作れない");

        list->CopyBufferRegion(back.Get(), 0, world.CellCoarsenState(), 0, world.CellCoarsenBytes());
        std::vector<uint32_t> words(world.CellCoarsenBytes() / 4);
        if (!queue.ExecuteAndWait() || !gpu::ReadBuffer(back.Get(), std::as_writable_bytes(std::span(words))))
            return std::unexpected("制御を読み戻せない");

        return words;
    }

    // フレーム 1〜7 の最初のティックで全部のページが境目の端数を取りたがり(容量 4 → 毎回 12 を断る)、フレーム 8 で全部返す。
    // CPU の参照(CellPageStore::Step + CellCoarsenControl::Step)とティックごとの計器・最後の器と制御の像がビット単位で同じ。
    // 粗くする 6 段(輪 {4, 16, 40} → {2, 8, 16}。遠い境から縮められる所を順に)・もう粗くできない 1 回・返した後に 6 段とも戻す
    std::expected<void, std::string> CheckCellCoarsen(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                      const sim::BakedReactionTable& table, const Scene& scene) {
        constexpr uint32_t POOL = 16;
        constexpr uint32_t TAKE_FRAMES = 8;  // フレーム 1〜7 で取る(0 は空の器を写すフレーム)
        auto queue = gpu::ImmediateQueue::Create(device, options.queueType);
        ComPtr<ID3D12Fence> fence;
        if (!queue || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("キューかフェンスを作れない");

        sim::GpuWorldOptions worldOptions = scene.worldOptions;
        worldOptions.listType = options.queueType;
        worldOptions.cellPages.poolPages = POOL;
        worldOptions.cellPages.fieldCapacity[cell_page::CPS_FIELD_BOUNDARY_FRACTION] = 4;
        worldOptions.coarsen = {
            .enabled = true, .holdTicks = 6, .holdMaxTicks = 64, .calmTicks = 40, .oscillationWindowTicks = 20};
        auto created = sim::GpuWorld::Create(device, table, worldOptions);
        if (!created)
            return std::unexpected("C-6 の制御を持つ世界を作れない");

        sim::GpuWorld& world = **created;
        SaveDriver driver{.queue = &*queue, .fence = fence.Get(), .world = &world};
        sim::CellPageStore cpuStore(worldOptions.cellPages);
        sim::CellCoarsenControl cpuControl(worldOptions.coarsen);
        std::vector<sim::WorldTickSummary> summaries;
        for (uint32_t frame = 0; frame < FRAME_COUNT; ++frame) {
            const uint32_t pattern = frame < TAKE_FRAMES    ? (1u << cell_page::CPS_FIELD_BOUNDARY_FRACTION)
                                     : frame == TAKE_FRAMES ? (1u << (cell_page::CPS_REQUEST_RELEASE_SHIFT +
                                                                      cell_page::CPS_FIELD_BOUNDARY_FRACTION))
                                                            : 0u;
            const std::vector<uint32_t> requests(POOL, pattern);
            if (frame > 0 && !WriteCellPageRequests(device, *queue, world, requests))
                return std::unexpected("要求を写せない");

            // 最初のフレームは器を空の像で写すので、要求は 2 つ目のフレームから(CPU も同じ)
            const uint64_t first = uint64_t{frame} * TICKS_PER_FRAME;
            if (auto stepped = driver.Step(first, {}, sim::WORLD_NO_SAVE_POINT, sim::WORLD_NO_SAVE_POINT, summaries);
                !stepped)
                return stepped;

            for (uint32_t index = 0; index < TICKS_PER_FRAME; ++index) {
                std::vector<uint32_t> tickRequests(POOL, 0);
                if (index == 0 && frame > 0)
                    tickRequests = requests;

                cpuStore.AddPushFlowReleases(tickRequests);
                cpuStore.Step(tickRequests);
                const sim::CellCoarsenTick expected = cpuControl.Step(first + index, cpuStore);
                const sim::WorldTickSummary& got = summaries[first + index];
                const sim::CellCoarsenTick actual{
                    .steps = got.coarsenSteps, .shortage = got.pageShortage, .change = got.coarsenChange};
                if (actual != expected)
                    return std::unexpected(
                        std::format("刻み {} の計器が CPU と違う(段 {} / {}・断った {} / {}・したこと {} / {})",
                                    first + index, actual.steps, expected.steps, actual.shortage, expected.shortage,
                                    actual.change, expected.change));
            }
        }

        auto pages = ReadCellPages(device, *queue, world);
        auto control = ReadCellCoarsen(device, *queue, world);
        if (!pages || *pages != ImagesOf(cpuStore))
            return std::unexpected("最後の器の像が CPU と違う");
        if (!control || *control != cpuControl.Image())
            return std::unexpected("最後の制御の像が CPU と違う");

        using namespace cell_coarsen;
        const std::vector<uint32_t>& w = cpuControl.Image();
        const bool shape = w[CC_W_COARSEN_EVENTS] == 6 && w[CC_W_CANNOT] == 1 && w[CC_W_RESTORE_EVENTS] == 6 &&
                           w[CC_W_STEPS] == 0 && w[CC_W_RADIUS] == 4 && w[CC_W_RADIUS + 1] == 16 &&
                           w[CC_W_RADIUS + 2] == 40 && w[CC_W_OSCILLATIONS] == 0;
        if (!shape)
            return std::unexpected(std::format("制御の流れが見込みと違う(粗く {}・もう粗くできない {}・戻す {}・段 {})",
                                               w[CC_W_COARSEN_EVENTS], w[CC_W_CANNOT], w[CC_W_RESTORE_EVENTS],
                                               w[CC_W_STEPS]));

        Log(Channel::Gpu, Level::Info,
            "gpu_world_test: C-6 の制御(粗く 6・もう粗くできない 1・戻す 6・断った累計 {})が {} 刻みで CPU と同じ(OK)",
            w[CC_W_SHORTAGE_TOTAL], summaries.size());
        return {};
    }

    // --- スナップショットの早送り(R-8b・T-1528)---

    // 本物を刻み ADOPT_TICK まで流し、写しが本物の S(ADOPT_TICK) を写して同じコマンドで終わりまで流す → 写しの要約は最初から流した要約と同じ
    // (写し = 本物・同じ機械)。本物はその後も同じ(写す元は読むだけ)。写しは本物と別の世界(同じ作り)
    std::expected<void, std::string> CheckAdopt(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                const sim::BakedReactionTable& table, const Scene& scene,
                                                const RunResult& reference) {
        constexpr uint64_t ADOPT_TICK = 8;

        auto queue = gpu::ImmediateQueue::Create(device, options.queueType);
        ComPtr<ID3D12Fence> fence;
        if (!queue || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("キューかフェンスを作れない");

        sim::GpuWorldOptions worldOptions = scene.worldOptions;
        worldOptions.listType = options.queueType;
        auto real = sim::GpuWorld::Create(device, table, worldOptions);
        auto copy = sim::GpuWorld::Create(device, table, worldOptions);
        if (!real || !copy)
            return std::unexpected("世界を作れない");

        // --- 本物: 刻み ADOPT_TICK まで ---
        SaveDriver realDriver{.queue = &*queue, .fence = fence.Get(), .world = &**real, .endTick = ADOPT_TICK};
        auto before = realDriver.Run(0, scene.placeCommands, sim::WORLD_NO_SAVE_POINT);
        if (!before)
            return std::unexpected(before.error());

        // --- 写し: 本物の S(ADOPT_TICK) を写し、刻み ADOPT_TICK からのコマンドで終わりまで(最初のフレームで初めの箱も写すが上書きされる)---
        std::vector<sim::Command> commands;
        std::ranges::copy_if(scene.placeCommands, std::back_inserter(commands),
                             [&](const sim::Command& command) { return command.targetTick >= ADOPT_TICK; });
        SaveDriver copyDriver{.queue = &*queue,
                              .fence = fence.Get(),
                              .world = &**copy,
                              .fenceValue = realDriver.fenceValue,
                              .adoptNext = &**real};
        auto copied = copyDriver.Run(ADOPT_TICK, commands, sim::WORLD_NO_SAVE_POINT);
        if (!copied)
            return std::unexpected(copied.error());

        if (auto same = SameAfter(reference.summaries, *copied, ADOPT_TICK, "写し"); !same)
            return same;

        // --- 本物の続き: 写されても変わらない ---
        realDriver.fenceValue = copyDriver.fenceValue;
        realDriver.endTick = TICK_COUNT;
        auto after = realDriver.Run(ADOPT_TICK, {}, sim::WORLD_NO_SAVE_POINT);
        if (!after)
            return std::unexpected(after.error());

        return SameAfter(reference.summaries, *after, ADOPT_TICK, "写された本物の続き");
    }

    // --- 刻みの途中で区切る(T-1513: 1 刻み = 当てる単位 + 刻む単位)---

    // 3 単位ずつ投げる(フレームが (E, 1) から始まる・(E, 1) で終わるのが交互に来る = 窓の編集の状態の止まり方)。
    // 要約は刻みの順に最初から流した要約と同じ・単位ごとの GPU の時間は投げた単位の数・読み戻しの最初の単位が投げた単位
    std::expected<void, std::string> CheckUnitSplit(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                    const sim::BakedReactionTable& table, const Scene& scene,
                                                    const RunResult& reference) {
        constexpr uint32_t UNITS_PER_FRAME = 3;

        auto queue = gpu::ImmediateQueue::Create(device, options.queueType);
        ComPtr<ID3D12Fence> fence;
        if (!queue || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("キューかフェンスを作れない");

        sim::GpuWorldOptions worldOptions = scene.worldOptions;
        worldOptions.listType = options.queueType;
        auto created = sim::GpuWorld::Create(device, table, worldOptions);
        if (!created)
            return std::unexpected("世界を作れない");

        sim::GpuWorld& world = **created;
        const uint32_t unitsPerTick = world.UnitsPerTick();
        if (unitsPerTick != 2)
            return std::unexpected(std::format("1 刻みの単位が {}(当てる単位 + 刻む単位の 2 のはず)", unitsPerTick));

        const uint64_t totalUnits = uint64_t{TICK_COUNT} * unitsPerTick;
        std::vector<sim::WorldTickSummary> summaries;
        uint64_t fenceValue = 0;
        uint32_t frame = 0;
        for (uint64_t position = 0; position < totalUnits; position += UNITS_PER_FRAME) {
            const auto units = static_cast<uint32_t>(std::min<uint64_t>(UNITS_PER_FRAME, totalUnits - position));
            const uint32_t slot = frame++ % world.FrameSlotCount();
            const sim::WorldFrameInput input{.firstTick = position / unitsPerTick,
                                             .firstUnit = static_cast<uint32_t>(position % unitsPerTick),
                                             .unitCount = units,
                                             .commands = position == 0
                                                             ? std::span<const sim::Command>(scene.placeCommands)
                                                             : std::span<const sim::Command>{}};
            ID3D12CommandList* list = world.RecordFrame(slot, input);
            if (list == nullptr)
                return std::unexpected(std::format("単位 {} からのフレームを記録できない", position));

            queue->Native()->ExecuteCommandLists(1, &list);
            if (FAILED(queue->Native()->Signal(fence.Get(), ++fenceValue)))
                return std::unexpected("フェンスを打てない");

            WaitFence(fence.Get(), fenceValue);
            const sim::WorldFrameReadback readback = world.ReadFrame(slot);
            if (readback.unitGpuTicks.size() != units || readback.firstUnit != input.firstUnit) {
                return std::unexpected(
                    std::format("単位 {} からのフレーム: 時間 {} 個(期待 {})・最初の単位 {}(期待 {})", position,
                                readback.unitGpuTicks.size(), units, readback.firstUnit, input.firstUnit));
            }

            summaries.insert(summaries.end(), readback.summaries.begin(), readback.summaries.end());
        }

        return SameAfter(reference.summaries, summaries, 0, "3 単位ずつ(刻みの途中で区切る)");
    }

    int Run(std::span<char*> arguments) {
        const auto options = test::ParseGpuTestOptions(arguments);
        if (!options) {
            Log(Channel::Gpu, Level::Error, "使い方: gpu_world_test [--warp] [--queue direct|compute] [--no-gbv]");
            return 2;
        }

        const auto table = sim::BakeReactionTable(sim::MakeCombustionTestTable());
        const auto device = gpu::Device::Create(options->adapter, test::TestDeviceOptions(*options));
        if (!table || !device) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(表かデバイスを作れない)");
            return 1;
        }

        const auto scene = MakeScene(*table);
        if (!scene) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED({})", scene.error());
            return 1;
        }

        // --- 同じ機械で 2 回(別の世界)---
        std::array<RunResult, 2> runs;
        for (RunResult& run : runs) {
            auto result = RunWorld(device->Get(), *options, *table, *scene);
            if (!result) {
                Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED({})", result.error());
                return 1;
            }

            Log(Channel::Gpu, Level::Info, "gpu_world_test: 1 刻みの GPU 時間 {} ns のうち要約の段 {} ns",
                PerTickNs(*result, result->unitGpuTicks), PerTickNs(*result, result->summaryGpuTicks));
            auto checked = CheckSummaries(*result);
            if (checked)
                checked = CheckView(*result, *scene, sim::LAB_BOX_EDGE);

            if (!checked) {
                Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED({})", checked.error());
                return 1;
            }

            run = std::move(*result);
        }

        // 器を持たない既定の世界は C-6 の計器を書かない(T-1565)
        const bool quiet = std::ranges::all_of(runs[0].summaries, [](const sim::WorldTickSummary& summary) {
            return summary.coarsenSteps == 0 && summary.pageShortage == 0 && summary.coarsenChange == 0;
        });
        if (!quiet) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(器を持たない世界に C-6 の計器が出た)");
            return 1;
        }

        if (runs[0].summaries != runs[1].summaries || runs[0].view != runs[1].view) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(同じ機械の 2 回で要約か見る体積が違う)");
            return 1;
        }

        // --- 保存点と戻す(R-8a・T-1512)---
        if (auto saved = CheckSavePoints(device->Get(), *options, *table, *scene, runs[0]); !saved) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(保存点: {})", saved.error());
            return 1;
        }

        // --- セルのページの器をセーブポイントと早送りに(T-1541)---
        if (auto pages = CheckCellPageSavePoints(device->Get(), *options, *table, *scene); !pages) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(セルのページの器: {})", pages.error());
            return 1;
        }

        // --- C-6 の制御を世界の中で回す(T-1565)---
        if (auto coarsen = CheckCellCoarsen(device->Get(), *options, *table, *scene); !coarsen) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(C-6 の制御: {})", coarsen.error());
            return 1;
        }

        // --- スナップショットの早送り(R-8b・T-1528)---
        if (auto adopted = CheckAdopt(device->Get(), *options, *table, *scene, runs[0]); !adopted) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(スナップショットの早送り: {})", adopted.error());
            return 1;
        }

        // --- 刻みの途中で区切る(T-1513)---
        if (auto split = CheckUnitSplit(device->Get(), *options, *table, *scene, runs[0]); !split) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(単位: {})", split.error());
            return 1;
        }

        // --- 世界の長さのコマンド・箱の場所・見る体積(T-1500)---
        const auto worldScene = MakeWorldCommandScene(*table);
        auto worldRun = worldScene ? RunWorld(device->Get(), *options, *table, *worldScene)
                                   : std::expected<RunResult, std::string>(std::unexpected(worldScene.error()));
        auto worldChecked = worldRun ? CheckWorldCommands(*worldRun, *worldScene)
                                     : std::expected<void, std::string>(std::unexpected(worldRun.error()));
        if (!worldChecked) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(世界の長さのコマンド: {})", worldChecked.error());
            return 1;
        }

        // --- 細かくする(T-1557)。同じ機械で 2 回 ---
        const auto refineScene = MakeRefineScene(*table);
        std::array<RunResult, 2> refineRuns;
        for (RunResult& run : refineRuns) {
            auto refineRun = refineScene ? RunWorld(device->Get(), *options, *table, *refineScene)
                                         : std::expected<RunResult, std::string>(std::unexpected(refineScene.error()));
            auto refineChecked = refineRun ? CheckRefineView(*refineRun, *refineScene)
                                           : std::expected<void, std::string>(std::unexpected(refineRun.error()));
            if (!refineChecked) {
                Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(細かくする: {})", refineChecked.error());
                return 1;
            }

            run = std::move(*refineRun);
        }

        if (refineRuns[0].summaries != refineRuns[1].summaries || refineRuns[0].view != refineRuns[1].view) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(細かくする場面の 2 回で要約か見る体積が違う)");
            return 1;
        }

        if (!test::PassesValidation(*device, "gpu_world_test"))
            return 1;

        // --- 計測(2 回目 = パイプラインが温まった後)---
        const RunResult& measured = runs[1];
        const sim::WorldTickSummary& last = runs[0].summaries.back();
        Log(Channel::Gpu, Level::Info,
            "gpu_world_test: OK({} 刻みを {} 刻み × {} フレームで待たずに流し、要約と見る体積と出来事が読めた・2 "
            "回で同じ。"
            "最後のハッシュ {:016x}・エネルギー {} mJ・液体 {} µmol。1 刻みの GPU 時間 {} ns のうち要約の段 {} ns)",
            TICK_COUNT, TICKS_PER_FRAME, FRAME_COUNT, last.WorldHash(), static_cast<int64_t>(last.energy),
            last.liquidAmount, PerTickNs(measured, measured.unitGpuTicks),
            PerTickNs(measured, measured.summaryGpuTicks));

        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::span(argv, static_cast<size_t>(argc)));
    SingletonFinalizer::Finalize();

    return exitCode;
}
