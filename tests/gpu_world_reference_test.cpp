// gpu_world_reference_test.cpp — 新しい世界の骨組み GpuWorld(sim/gpu_world。R-6a・T-1436・ADR-0561)を CPU の参照と許容誤差で比べる(D-709)。
// 世界はパッケージの世界の組み立て(world_cells)から作る(GpuWorldStart::Layout。根 2 × 2 × 2 = 16³ セル)。
// コマンドは GPU のリングに先の刻みの分まで足し(フレームをまたいで待つ)、刻みごとに 256 スレッドで当てる:
//   刻み 3: 木の真ん中に火・同じ刻みに同じセルへ「窒素だけを置く → 温度を決める」(順が逆なら室温の窒素)
//   刻み 9: 根 4 つにまたがる範囲の温度(512 セル = スレッドで分ける)と範囲の置く
//   刻み 12: 1 セルの置くを 40 個(同じ刻みの多くのコマンド)
// 32 刻み(8 フレーム × 4 刻み。枠 4 つ・待たずに投げてフェンスで遅れて読む)の後の世界の木を読み戻し、
// CPU の参照(MakeGpuWorldNest → 刻みごとに StepLabBox)と、セルごとのエネルギー・物質の量の差が許容の内かを比べる。
// 合格: 許容の内・初めの世界が組み立てのとおり・同じセルの順が保たれた・リングの空きが戻る・同じ機械で 2 回同じ(要約の列と木)・
// 刻みの要約(T-1435)が CPU の状態の区画の一覧(VisitNestState)と同じ区画から作られ、読み戻した木を同じ関数で要約した値と同じ
// (SummarizeGpuWorldNest。要約の段そのものの答え合わせ)・帳簿の量(エネルギー・液体)が CPU の参照と許容の内。
// 許容の値はこの試験の一旦の決定(今の段は CPU と同じ関数なので差は 0 の見込み。新しいセルの法則が入ると差が出うる)。引数は gpu_test_options.h。
#include <algorithm>
#include <array>
#include <cstdlib>
#include <format>
#include <span>
#include <vector>

#include "core/log.h"
#include "core/singleton.h"
#include "gpu/device.h"
#include "gpu_test_options.h"
#include "reaction_test_table.h"
#include "sim/gpu_world.h"
#include "sim/lab_box.h"
#include "sim/multires_nest.h"

using namespace bicameral;

namespace {

    constexpr uint32_t TICKS_PER_FRAME = 4;
    constexpr uint32_t FRAME_COUNT = 8;  // 32 刻み
    constexpr uint32_t TICK_COUNT = TICKS_PER_FRAME * FRAME_COUNT;
    constexpr lab::LabBoxShape SHAPE = {.rootsX = 2, .rootsY = 2, .rootsZ = 2, .refineBlocks = 0};
    constexpr uint32_t SIDE = sim::LAB_BOX_EDGE * 2;
    constexpr uint32_t ROOM_MILLIKELVIN = 300000;
    constexpr uint32_t IGNITE_MILLIKELVIN = 1500000;
    constexpr uint32_t ORDER_MILLIKELVIN = 900000;  // 同じセルに「置く(室温)→ 温度を決める」の後の温度
    // 32 刻みの伝導で冷えても室温よりこれだけ上に残る(逆の順なら室温)
    constexpr uint32_t ORDER_MARGIN_MILLIKELVIN = 100000;
    constexpr uint32_t WARM_MILLIKELVIN = 350000;
    constexpr uint32_t WOOD_LOW = 9;  // 組み立ての木の塊(9〜12 の 4³)
    constexpr uint32_t WOOD_EDGE = 4;
    constexpr sim::LabCellPosition IGNITE_CELL = {.x = 10, .y = 10, .z = 10};
    constexpr sim::LabCellPosition ORDER_CELL = {.x = 12, .y = 2, .z = 2};
    constexpr uint32_t MANY_COMMANDS = 40;

    // 許容(D-709。この試験の一旦の決定): 差 ≤ 絶対の値か、値の 1/1000 の大きい方
    constexpr int64_t ENERGY_TOLERANCE_MILLIJOULES = 1000;
    constexpr uint64_t AMOUNT_TOLERANCE_MICROMOLES = 1000;
    constexpr uint64_t RELATIVE_TOLERANCE_DIVISOR = 1000;

    struct Scene {
        sim::BakedReactionTable table;
        std::vector<std::vector<sim::Command>> frameCommands;  // フレームごとに渡す(刻みは先の分も)
        std::vector<sim::Command> all;                         // CPU の参照に流す全部((targetTick, sequence) の昇順)
        uint32_t oxygen = 0;
        uint32_t cellulose = 0;
        uint32_t nitrogen = 0;
    };

    struct RunResult {
        std::vector<sim::WorldTickSummary> summaries;
        sim::MultiresNest nest;
        uint32_t assertCount = 0;
        uint32_t freeSlotsAtEnd = 0;
        std::vector<std::string> regions;        // 要約の区画(GpuWorld::SummarizedRegions)
        std::vector<uint64_t> lastRegionHashes;  // 最後の刻みの区画ごとの要約
    };

    std::expected<Scene, std::string> MakeScene() {
        // --- 木の材料を表から(名前に直して組み立てに書く)---
        sim::ReactionTableDefinition definition = sim::MakeCombustionTestTable();
        const auto plain = sim::BakeReactionTable(definition);
        if (!plain)
            return std::unexpected("表を作れない");

        const std::vector<sim::LabMaterial> materials = sim::MakeLabMaterials(*plain);
        const auto wood = std::ranges::find_if(materials, [](const sim::LabMaterial& m) { return m.name == "木"; });
        if (wood == materials.end())
            return std::unexpected("木の材料が無い");

        std::vector<sim::WorldCellAmount> woodContents;
        for (const sim::SpeciesAmount& entry : wood->contents)
            woodContents.push_back({.species = plain->speciesNames[entry.species], .micromoles = entry.amount});

        // --- 組み立て: 世界いっぱいの空気・木の塊 ---
        const uint64_t oxygenAmount = sim::LabGasMicromoles(60000, ROOM_MILLIKELVIN);
        const uint64_t nitrogenAmount = sim::LabGasMicromoles(140000, ROOM_MILLIKELVIN);
        definition.worldLayout.cellRegions = {{.name = "air",
                                               .layer = 0,
                                               .wholeWorld = true,
                                               .contents = {{.species = "oxygen", .micromoles = oxygenAmount},
                                                            {.species = "nitrogen", .micromoles = nitrogenAmount}},
                                               .temperatureMilliKelvin = ROOM_MILLIKELVIN},
                                              {.name = "wood",
                                               .layer = 1,
                                               .wholeWorld = false,
                                               .minCell = {WOOD_LOW, WOOD_LOW, WOOD_LOW},
                                               .sizeCells = {WOOD_EDGE, WOOD_EDGE, WOOD_EDGE},
                                               .contents = woodContents,
                                               .temperatureMilliKelvin = ROOM_MILLIKELVIN}};
        auto baked = sim::BakeReactionTable(definition);
        if (!baked)
            return std::unexpected("組み立てつきの表を作れない");

        Scene scene{.table = std::move(*baked)};
        scene.oxygen = scene.table.SpeciesId("oxygen");
        scene.cellulose = scene.table.SpeciesId("cellulose");
        scene.nitrogen = scene.table.SpeciesId("nitrogen");

        // --- コマンド(フレーム 0 に刻み 3 の分・フレーム 1 に刻み 9 の分・フレーム 2 に刻み 12 の分)---
        scene.frameCommands.resize(FRAME_COUNT);
        uint32_t sequence = 0;
        std::vector<sim::Command>& first = scene.frameCommands[0];
        first.push_back(sim::MakeLabTemperatureCommand(3, sequence++, IGNITE_CELL, IGNITE_MILLIKELVIN));
        const std::array<sim::SpeciesAmount, 1> nitrogenOnly = {
            sim::SpeciesAmount{.species = scene.nitrogen, .amount = nitrogenAmount}};
        first.push_back(sim::MakeLabFillCommand(3, sequence++, ORDER_CELL, nitrogenOnly, ROOM_MILLIKELVIN));
        first.push_back(sim::MakeLabTemperatureCommand(3, sequence++, ORDER_CELL, ORDER_MILLIKELVIN));
        std::vector<sim::Command>& second = scene.frameCommands[1];
        second.push_back(sim::MakeLabTemperatureRegionCommand(
            9, sequence++, {.low = {.x = 0, .y = 0, .z = 0}, .high = {.x = SIDE - 1, .y = 1, .z = SIDE - 1}},
            WARM_MILLIKELVIN));
        second.push_back(sim::MakeLabFillRegionCommand(
            9, sequence++, {.low = {.x = 0, .y = SIDE - 2, .z = 0}, .high = {.x = 3, .y = SIDE - 1, .z = 3}},
            nitrogenOnly, ROOM_MILLIKELVIN));

        std::vector<sim::Command>& third = scene.frameCommands[2];
        for (uint32_t i = 0; i < MANY_COMMANDS; ++i) {
            const sim::LabCellPosition cell{.x = i % SIDE, .y = 4 + (i / SIDE), .z = (i * 7) % SIDE};
            third.push_back(sim::MakeLabFillCommand(12, sequence++, cell, wood->contents, ROOM_MILLIKELVIN));
        }

        for (const std::vector<sim::Command>& commands : scene.frameCommands)
            scene.all.insert(scene.all.end(), commands.begin(), commands.end());

        return scene;
    }

    sim::GpuWorldOptions WorldOptions(const test::GpuTestOptions& options, const Scene& scene) {
        return {.listType = options.queueType,
                .shape = SHAPE,
                .viewSpecies = {scene.oxygen, scene.cellulose, scene.nitrogen},
                .start = sim::GpuWorldStart::Layout};
    }

    void WaitFence(ID3D12Fence* fence, uint64_t value) {
        if (fence->GetCompletedValue() < value)
            static_cast<void>(fence->SetEventOnCompletion(value, nullptr));  // nullptr = 終わるまで待つ
    }

    void Collect(sim::World& world, uint32_t slot, RunResult& result) {
        const sim::WorldFrameReadback readback = world.ReadFrame(slot);
        result.summaries.insert(result.summaries.end(), readback.summaries.begin(), readback.summaries.end());
        result.assertCount += readback.debugAssertCount;
    }

    std::expected<RunResult, std::string> RunWorld(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                   const Scene& scene) {
        ComPtr<ID3D12CommandQueue> queue;
        const D3D12_COMMAND_QUEUE_DESC queueDesc{.Type = options.queueType};
        ComPtr<ID3D12Fence> fence;
        if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            return std::unexpected("キューかフェンスを作れない");
        }

        const sim::GpuWorldOptions worldOptions = WorldOptions(options, scene);
        auto created = sim::GpuWorld::Create(device, scene.table, worldOptions);
        if (!created)
            return std::unexpected(created.error());

        sim::GpuWorld& world = **created;
        const uint32_t slots = world.FrameSlotCount();
        RunResult result{.nest = sim::MakeGpuWorldNest(scene.table, worldOptions)};
        for (uint32_t frame = 0; frame < FRAME_COUNT; ++frame) {
            const uint32_t slot = frame % slots;
            if (frame >= slots) {
                WaitFence(fence.Get(), frame - slots + 1);
                Collect(world, slot, result);
            }

            const sim::WorldFrameInput input{.firstTick = uint64_t{frame} * TICKS_PER_FRAME,
                                             .unitCount = TICKS_PER_FRAME * world.UnitsPerTick(),
                                             .commands = scene.frameCommands[frame],
                                             .readBodies = frame == FRAME_COUNT - 1};
            ID3D12CommandList* list = world.RecordFrame(slot, input);
            if (list == nullptr)
                return std::unexpected(std::format("フレーム {} を記録できない", frame));

            queue->ExecuteCommandLists(1, &list);
            if (FAILED(queue->Signal(fence.Get(), frame + 1)))
                return std::unexpected("フェンスを打てない");
        }

        WaitFence(fence.Get(), FRAME_COUNT);
        for (uint32_t frame = FRAME_COUNT - slots; frame < FRAME_COUNT; ++frame)
            Collect(world, frame % slots, result);

        if (!world.ReadState(result.nest))
            return std::unexpected("世界の木を読めない");

        result.freeSlotsAtEnd = world.FreeCommandSlots();
        result.regions = world.SummarizedRegions();
        result.lastRegionHashes = world.LastRegionHashes();

        return result;
    }

    // CPU の参照: 同じ初めの世界に、刻みごとに同じコマンドを当てて刻む
    sim::MultiresNest RunReference(const test::GpuTestOptions& options, const Scene& scene) {
        sim::MultiresNest nest = sim::MakeGpuWorldNest(scene.table, WorldOptions(options, scene));
        for (uint64_t tick = 0; tick < TICK_COUNT; ++tick) {
            std::vector<sim::Command> now;
            for (const sim::Command& command : scene.all) {
                if (command.targetTick == tick)
                    now.push_back(command);
            }

            sim::StepLabBox(nest, scene.table, tick, now, SHAPE);
        }

        return nest;
    }

    [[nodiscard]] uint64_t AmountOf(const reaction::RxCell& cell, uint32_t species) {
        for (uint32_t i = 0; i < cell.speciesCount; ++i) {
            if (cell.species[i] == species)
                return cell.amounts[i];
        }

        return 0;
    }

    [[nodiscard]] uint64_t Difference(uint64_t a, uint64_t b) {
        return a > b ? a - b : b - a;
    }

    struct Comparison {
        uint32_t outside = 0;  // 許容の外のセルの数
        int64_t maxEnergyDifference = 0;
        uint64_t maxAmountDifference = 0;
        std::string first;  // 最初に外れたセルの説明
    };

    // セルごと: エネルギーと、両方に出る物質の量の差
    Comparison Compare(const sim::MultiresNest& gpu, const sim::MultiresNest& cpu, const Scene& scene) {
        Comparison result;
        const auto speciesCount = static_cast<uint32_t>(scene.table.species.size());
        for (uint32_t index = 0; index < sim::LabBoxCellCount(SHAPE); ++index) {
            const reaction::RxCell a = sim::LabBoxCell(gpu, index, SHAPE);
            const reaction::RxCell b = sim::LabBoxCell(cpu, index, SHAPE);
            const int64_t energyDifference = std::abs(a.energy - b.energy);
            const int64_t energyLimit = std::max(ENERGY_TOLERANCE_MILLIJOULES,
                                                 std::abs(b.energy) / static_cast<int64_t>(RELATIVE_TOLERANCE_DIVISOR));
            bool inside = energyDifference <= energyLimit;
            result.maxEnergyDifference = std::max(result.maxEnergyDifference, energyDifference);
            for (uint32_t species = 0; species < speciesCount; ++species) {
                const uint64_t amountA = AmountOf(a, species);
                const uint64_t amountB = AmountOf(b, species);
                const uint64_t difference = Difference(amountA, amountB);
                result.maxAmountDifference = std::max(result.maxAmountDifference, difference);
                inside = inside &&
                         difference <= std::max(AMOUNT_TOLERANCE_MICROMOLES, amountB / RELATIVE_TOLERANCE_DIVISOR);
            }

            if (!inside && result.outside++ == 0) {
                result.first = std::format("セル {}({}, {}, {}): エネルギー GPU {} / CPU {} mJ", index,
                                           lab::LabCellX(index), lab::LabCellY(index), lab::LabCellZ(index), a.energy,
                                           b.energy);
            }
        }

        return result;
    }

    [[nodiscard]] reaction::RxCell CellAt(const sim::MultiresNest& nest, sim::LabCellPosition position) {
        return sim::LabBoxCell(nest, position.Index(), SHAPE);
    }

    // 初めの世界が組み立てのとおり(根はどれも頁を持つ・空気と木)
    std::expected<void, std::string> CheckInitial(const test::GpuTestOptions& options, const Scene& scene) {
        const sim::MultiresNest nest = sim::MakeGpuWorldNest(scene.table, WorldOptions(options, scene));
        const reaction::RxCell air = CellAt(nest, {.x = 0, .y = 0, .z = 0});
        const reaction::RxCell wood = CellAt(nest, {.x = WOOD_LOW, .y = WOOD_LOW, .z = WOOD_LOW});
        const reaction::RxCell corner = CellAt(
            nest, {.x = WOOD_LOW + WOOD_EDGE - 1, .y = WOOD_LOW + WOOD_EDGE - 1, .z = WOOD_LOW + WOOD_EDGE - 1});
        const reaction::RxCell outside = CellAt(nest, {.x = WOOD_LOW + WOOD_EDGE, .y = WOOD_LOW, .z = WOOD_LOW});
        if (AmountOf(air, scene.nitrogen) == 0 || AmountOf(air, scene.cellulose) != 0 ||
            AmountOf(wood, scene.cellulose) == 0 || AmountOf(corner, scene.cellulose) == 0 ||
            AmountOf(outside, scene.cellulose) != 0) {
            return std::unexpected("初めの世界が組み立てのとおりでない");
        }

        for (uint32_t slot = 0; slot < lab::LabRootCount(SHAPE); ++slot) {
            if (multires::MrIsUniform(nest.blocks[slot]))
                return std::unexpected(std::format("根 {} が頁を持たない", slot));
        }

        return {};
    }

    // 1 回の流れ: 要約が欠けない・同じセルの順・燃えた・リングの空きが戻る
    std::expected<void, std::string> CheckRun(const RunResult& run, const Scene& scene,
                                              const sim::BakedReactionTable& table) {
        if (run.assertCount != 0)
            return std::unexpected(std::format("シェーダーの assert が {} 件", run.assertCount));

        if (run.summaries.size() != TICK_COUNT)
            return std::unexpected(std::format("要約の数が {}(期待 {})", run.summaries.size(), TICK_COUNT));

        for (uint32_t i = 0; i < TICK_COUNT; ++i) {
            if (run.summaries[i].tick != i + 1 || run.summaries[i].scheduledBlocks != lab::LabRootCount(SHAPE))
                return std::unexpected(std::format("要約 {} の刻み {}・ブロック {}", i, run.summaries[i].tick,
                                                   run.summaries[i].scheduledBlocks));
        }

        if (run.freeSlotsAtEnd != sim::GpuWorld::COMMAND_CAPACITY)
            return std::unexpected(std::format("リングの空きが戻らない({})", run.freeSlotsAtEnd));

        // 窒素だけを置く → 温度を決める の順なら、酸素の無い熱い窒素(逆なら室温。燃えないので伝導でゆっくり冷えるだけ)
        const reaction::RxCell ordered = CellAt(run.nest, ORDER_CELL);
        const int64_t temperature = reaction::RxComputeThermal(table.View(), ordered).temperature;
        if (AmountOf(ordered, scene.nitrogen) == 0 || AmountOf(ordered, scene.oxygen) != 0 ||
            temperature < ROOM_MILLIKELVIN + ORDER_MARGIN_MILLIKELVIN)
            return std::unexpected(std::format("同じセルの順が保たれていない({} mK)", temperature));

        return {};
    }

    // 刻みの要約(T-1435): 区画の一覧が CPU と同じ・最後の要約が読み戻した木を同じ関数で要約した値と同じ・帳簿の量が CPU の参照と許容の内
    std::expected<void, std::string> CheckSummary(const RunResult& run, const sim::MultiresNest& initial,
                                                  const sim::MultiresNest& reference, const Scene& scene) {
        const auto expected = sim::SummarizeGpuWorldNest(initial, scene.table);
        if (!expected)
            return std::unexpected(expected.error());

        if (run.regions != expected->regionNames)
            return std::unexpected(std::format("要約の区画が CPU の一覧と違う(GPU {} 個・CPU {} 個)",
                                               run.regions.size(), expected->regionNames.size()));

        const auto state = sim::SummarizeGpuWorldNest(run.nest, scene.table);
        if (!state)
            return std::unexpected(state.error());

        const sim::WorldTickSummary& last = run.summaries.back();
        for (size_t i = 0; i < run.regions.size(); ++i) {
            if (run.lastRegionHashes.size() != run.regions.size() || run.lastRegionHashes[i] != state->regionHashes[i])
                return std::unexpected(std::format("区画 {} の要約が読み戻した木と違う", run.regions[i]));
        }

        if (last.cellHash != state->stateHash || last.energy != state->energy ||
            last.liquidAmount != state->liquidAmount || last.scheduledBlocks != state->realBlocks) {
            return std::unexpected("最後の要約が読み戻した木の要約と違う");
        }

        // --- 帳簿の量: CPU の参照(D-709 の許容)---
        const auto cpu = sim::SummarizeGpuWorldNest(reference, scene.table);
        if (!cpu)
            return std::unexpected(cpu.error());

        const auto energyDifference = static_cast<uint64_t>(
            std::llabs(static_cast<int64_t>(state->energy) - static_cast<int64_t>(cpu->energy)));
        const uint64_t energyLimit = std::max<uint64_t>(
            ENERGY_TOLERANCE_MILLIJOULES,
            static_cast<uint64_t>(std::llabs(static_cast<int64_t>(cpu->energy))) / RELATIVE_TOLERANCE_DIVISOR);
        const uint64_t liquidLimit = std::max(AMOUNT_TOLERANCE_MICROMOLES,
                                              cpu->liquidAmount / RELATIVE_TOLERANCE_DIVISOR);
        if (energyDifference > energyLimit || Difference(state->liquidAmount, cpu->liquidAmount) > liquidLimit)
            return std::unexpected(
                std::format("帳簿の量が CPU の参照と許容の外(エネルギーの差 {} mJ・液体 {} / {} µmol)",
                            energyDifference, state->liquidAmount, cpu->liquidAmount));

        return {};
    }

    int Run(std::span<char*> arguments) {
        const auto options = test::ParseGpuTestOptions(arguments);
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_world_reference_test [--warp] [--queue direct|compute] [--no-gbv]");
            return 2;
        }

        const auto scene = MakeScene();
        const auto device = gpu::Device::Create(options->adapter, test::TestDeviceOptions(*options));
        if (!scene || !device) {
            Log(Channel::Gpu, Level::Error, "gpu_world_reference_test: FAILED({})",
                scene ? "デバイスを作れない" : scene.error());
            return 1;
        }

        if (auto initial = CheckInitial(*options, *scene); !initial) {
            Log(Channel::Gpu, Level::Error, "gpu_world_reference_test: FAILED({})", initial.error());
            return 1;
        }

        // --- 同じ機械で 2 回(別の世界)---
        std::array<RunResult, 2> runs;
        for (RunResult& run : runs) {
            auto result = RunWorld(device->Get(), *options, *scene);
            if (!result) {
                Log(Channel::Gpu, Level::Error, "gpu_world_reference_test: FAILED({})", result.error());
                return 1;
            }

            if (auto checked = CheckRun(*result, *scene, scene->table); !checked) {
                Log(Channel::Gpu, Level::Error, "gpu_world_reference_test: FAILED({})", checked.error());
                return 1;
            }

            run = std::move(*result);
        }

        if (runs[0].summaries != runs[1].summaries ||
            sim::HashWholeNest(runs[0].nest) != sim::HashWholeNest(runs[1].nest)) {
            Log(Channel::Gpu, Level::Error, "gpu_world_reference_test: FAILED(同じ機械の 2 回で要約か世界が違う)");
            return 1;
        }

        // --- CPU の参照と許容誤差 ---
        const sim::MultiresNest reference = RunReference(*options, *scene);
        const Comparison comparison = Compare(runs[0].nest, reference, *scene);
        if (comparison.outside != 0) {
            Log(Channel::Gpu, Level::Error,
                "gpu_world_reference_test: FAILED(CPU の参照と許容の外のセルが {} 個。最初 {})", comparison.outside,
                comparison.first);
            return 1;
        }

        const sim::MultiresNest initial = sim::MakeGpuWorldNest(scene->table, WorldOptions(*options, *scene));
        if (auto summary = CheckSummary(runs[0], initial, reference, *scene); !summary) {
            Log(Channel::Gpu, Level::Error, "gpu_world_reference_test: FAILED({})", summary.error());
            return 1;
        }

        if (!test::PassesValidation(*device, "gpu_world_reference_test"))
            return 1;

        const sim::WorldTickSummary& last = runs[0].summaries.back();
        Log(Channel::Gpu, Level::Info,
            "gpu_world_reference_test: OK(組み立ての世界 {}³ を {} 刻み。CPU の参照との差: エネルギー最大 {} mJ・"
            "量の最大 {} µmol(許容の内)・2 回で同じ・要約は区画 {} 個で読み戻した木と同じ。最後のハッシュ {:016x})",
            SIDE, TICK_COUNT, comparison.maxEnergyDifference, comparison.maxAmountDifference, runs[0].regions.size(),
            last.WorldHash());

        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::span(argv, static_cast<size_t>(argc)));
    SingletonFinalizer::Finalize();

    return exitCode;
}
