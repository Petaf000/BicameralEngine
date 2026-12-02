// gpu_world_test.cpp — 新しい世界の骨組み GpuWorld(sim/gpu_world。R-6・T-1434・ADR-0557)を、窓のフレームのループと同じ形で回す:
// 枠 4 つに 1 フレーム 4 刻みずつ記録して投げ、毎刻みは待たず、フェンスで枠の数だけ遅れて読む(design-rehome §2.3)。
// 刻み 0 に箱を酸素の多い空気で満たして真ん中に木を 8 セル置き、刻み 6 に 1 セルへ火を付けて
// (フレーム 0 で渡し、GPU のコマンドのリングで刻みまで待つ。T-1436)64 刻み。
// 合格: 要約が刻みの順に欠けずに読める・火を付けた刻みでハッシュとエネルギーが変わる・見る体積に置いた物と火の温度が見える・
// 燃えた(火のセルのセルロースが減った)・刻みを過ぎたコマンドは出来事として捨てられる・
// 当てたコマンドが GPU の出来事(置いた 9・つついた 1。場所は世界の mm の形の真ん中のセルの中心。T-1435)になる・
// 同じ機械で 2 回流すと要約の列と見る体積が同じ(D-709)。
// CPU とのビット一致は比べない(D-709。CPU とは許容誤差で比べる試験は gpu_world_reference。T-1436)。引数は gpu_test_options.h。
#include <algorithm>
#include <array>
#include <format>
#include <span>
#include <vector>

#include "core/log.h"
#include "core/singleton.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"
#include "reaction_test_table.h"
#include "sim/gpu_world.h"
#include "sim/lab_box.h"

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

    struct Scene {
        std::vector<sim::Command> placeCommands;  // フレーム 0 で渡す(火を付けるのは刻み IGNITE_TICK)
        sim::Command lateCommand;
        uint32_t oxygen = 0;
        uint32_t cellulose = 0;
        uint32_t nitrogen = 0;
        uint64_t woodCellulose = 0;  // 木 1 セルのセルロース(µmol)
    };

    struct RunResult {
        std::vector<sim::WorldTickSummary> summaries;
        std::vector<sim::WorldEvent> events;
        std::vector<uint32_t> view;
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
        const size_t cells = size_t{volume.cellsPerSide} * volume.cellsPerSide * volume.cellsPerSide;
        std::vector<uint32_t> words(cells * gpuworld::GW_VIEW_CELL_WORDS);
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

        const sim::GpuWorldOptions worldOptions{.listType = options.queueType,
                                                .viewSpecies = {scene.oxygen, scene.cellulose, scene.nitrogen}};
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
                                             .unitCount = TICKS_PER_FRAME,
                                             .extract = frame == FRAME_COUNT - 1,
                                             .extractionTarget = viewTarget,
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

        if (runs[0].summaries != runs[1].summaries || runs[0].view != runs[1].view) {
            Log(Channel::Gpu, Level::Error, "gpu_world_test: FAILED(同じ機械の 2 回で要約か見る体積が違う)");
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
