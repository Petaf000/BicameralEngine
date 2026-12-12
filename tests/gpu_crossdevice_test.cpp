// gpu_crossdevice_test.cpp — 端末をまたいで法則が同じか(T-1620・D-755・ADR-0633・ADR-0638): 新しい世界 GpuWorld(sim/gpu_world)の
// 同じ実験の場面を本物の GPU(ハードウェア)とソフトウェアの GPU(WARP)の 2 つのデバイスで回し、実験の結論として読む量が
// 許容誤差の中で一致するかを比べる。液体の圧の解きと丸めた凸の当たり(float の例外)は gpu_liquid_pages_test・gpu_physics_test の
// --crossdevice が同じ物差しで比べる(ctest の gpu_crossdevice_liquid・gpu_crossdevice_physics)。
//
// 場面(根 2 × 2 × 2 = 16³ セル・0.5 m。試験の燃焼の表 MakeCombustionTestTable の組み立てに 3 つの塊を離して置く):
//   火: 木の塊 4³ の真ん中のセルを刻み 2 に 1,500 K にする(反応 + 熱の伝導)
//   熱: 窒素だけの塊 2³ を 1,500 K で置き、隣の空気へ伝わる熱(伝導)
//   坂: 炭 + CO の多い気体の塊 4³ を 1,700 K で置く(boudouard が坂を上る場面 = slope_check の T-1614 と同じ量)
// 240 刻み(4 秒)の後の世界の木を読み戻し、世界の問い合わせ(AnswerGpuWorldQueries = 遊びの指標と同じ形)で結論の量を読む。
// 合格: 結論の量がどれも許容の中(ADR-0638 の表)・帳簿(エネルギー・液体・押す物質・体のエネルギー)が刻みごとに差 0・
//   場面が本物(燃えた・熱が届いた・坂の反応が進んだ)・どちらのデバイスもシェーダーの assert と debug layer のエラーが 0 件。
// 状態のハッシュがビット単位で同じかはログに出すだけ(D-755 はビット一致を求めない。今のセルの法則は整数なので同じ見込み)。
// 引数: gpu_test_options.h の --queue・--no-gbv(--warp は使わない = いつも両方のデバイスを作る)
#include <algorithm>
#include <array>
#include <expected>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/log.h"
#include "core/singleton.h"
#include "gpu/device.h"
#include "gpu_test_options.h"
#include "reaction_test_table.h"
#include "sim/gpu_world.h"
#include "sim/lab_box.h"
#include "sim/multires_nest.h"
#include "sim/world_command.h"

using namespace bicameral;

namespace {

    constexpr uint32_t TICKS_PER_FRAME = 4;
    constexpr uint32_t FRAME_COUNT = 60;  // 240 刻み = 4 秒
    constexpr lab::LabBoxShape SHAPE = {.rootsX = 2, .rootsY = 2, .rootsZ = 2, .refineBlocks = 0};
    constexpr uint32_t ROOM_MILLIKELVIN = 300000;
    constexpr uint32_t IGNITE_MILLIKELVIN = 1500000;
    constexpr uint64_t IGNITE_TICK = 2;
    constexpr uint32_t HOT_MILLIKELVIN = 1500000;
    constexpr uint32_t HOT_CELL_MILLIKELVIN = 1000000;  // 「熱い」と数えるしきい値(火の広がり)

    // --- 塊の場所(世界のセル = 箱のセル。箱の最小の角は 0)---
    constexpr std::array<uint32_t, 3> WOOD_MIN = {2, 2, 2};
    constexpr uint32_t WOOD_EDGE = 4;
    constexpr sim::LabCellPosition IGNITE_CELL = {.x = 3, .y = 3, .z = 3};
    constexpr std::array<uint32_t, 3> HOT_MIN = {10, 2, 2};
    constexpr uint32_t HOT_EDGE = 2;
    constexpr std::array<uint32_t, 3> SLOPE_MIN = {9, 9, 9};
    constexpr uint32_t SLOPE_EDGE = 4;
    constexpr uint64_t SLOPE_CARBON = 100;  // slope_check の T-1614 と同じ量(µmol / セル)
    constexpr uint64_t SLOPE_MONOXIDE = 5000000;
    constexpr uint64_t SLOPE_DIOXIDE = 100;
    constexpr uint32_t SLOPE_MILLIKELVIN = 1700000;

    // --- 許容(ADR-0638): 差 ≤ 絶対の値か、初めの世界からの変わった量の 1/RELATIVE_DIVISOR の大きい方 ---
    // (値そのものの 1 % だと、量の多い物質や室温からの小さな上がりで結論が何も言えないほど緩くなる)
    constexpr uint64_t RELATIVE_DIVISOR = 100;                   // 変わった量の 1 %
    constexpr uint64_t TEMPERATURE_TOLERANCE_MILLIKELVIN = 100;  // 0.1 K
    constexpr uint64_t AMOUNT_TOLERANCE_MICROMOLES = 10;
    constexpr uint64_t CELL_VOLUME_MM3 = uint64_t{sim::GpuWorld::CELL_SIZE_MM} * sim::GpuWorld::CELL_SIZE_MM *
                                         sim::GpuWorld::CELL_SIZE_MM;  // 体積はセル 1 つまで

    struct Scene {
        sim::BakedReactionTable table;
        std::vector<std::vector<sim::Command>> frameCommands;
        uint32_t cellulose = 0;
        uint32_t carbon = 0;
        uint32_t carbonDioxide = 0;
        uint32_t oxygen = 0;
    };

    // 結論の量 1 つ: 世界の問い合わせと、その許容(絶対の値)
    struct Conclusion {
        std::string name;
        sim::WorldQuery query;
        uint64_t absoluteTolerance = 0;
    };

    struct RunResult {
        std::vector<sim::WorldTickSummary> summaries;
        sim::MultiresNest nest;
        uint32_t assertCount = 0;
    };

    [[nodiscard]] sim::WorldQueryBox CellBox(std::array<uint32_t, 3> minCell, uint32_t edge) {
        const auto mm = [](uint32_t cell) {
            return int64_t{cell} * sim::GpuWorld::CELL_SIZE_MM;
        };

        return {.wholeWorld = false,
                .minMm = {.x = mm(minCell[0]), .y = mm(minCell[1]), .z = mm(minCell[2])},
                .maxMm = {.x = mm(minCell[0] + edge), .y = mm(minCell[1] + edge), .z = mm(minCell[2] + edge)}};
    }

    [[nodiscard]] sim::WorldCellRegionDefinition Region(std::string name, int64_t layer,
                                                        std::array<uint32_t, 3> minCell, uint32_t edge,
                                                        std::vector<sim::WorldCellAmount> contents,
                                                        uint32_t milliKelvin) {
        return {.name = std::move(name),
                .layer = layer,
                .wholeWorld = false,
                .minCell = minCell,
                .sizeCells = {edge, edge, edge},
                .contents = std::move(contents),
                .temperatureMilliKelvin = static_cast<int32_t>(milliKelvin)};
    }

    std::expected<std::vector<sim::WorldCellAmount>, std::string> WoodContents() {
        const auto plain = sim::BakeReactionTable(sim::MakeCombustionTestTable());
        if (!plain)
            return std::unexpected("表を作れない");

        const std::vector<sim::LabMaterial> materials = sim::MakeLabMaterials(*plain);
        const auto wood = std::ranges::find_if(materials, [](const sim::LabMaterial& m) { return m.name == "木"; });
        if (wood == materials.end())
            return std::unexpected("木の材料が無い");

        std::vector<sim::WorldCellAmount> contents;
        for (const sim::SpeciesAmount& entry : wood->contents)
            contents.push_back({.species = plain->speciesNames[entry.species], .micromoles = entry.amount});

        return contents;
    }

    std::expected<Scene, std::string> MakeScene() {
        const auto wood = WoodContents();
        if (!wood)
            return std::unexpected(wood.error());

        // --- 組み立て: 世界いっぱいの空気・木・熱い窒素・坂の塊 ---
        const uint64_t oxygen = sim::LabGasMicromoles(60000, ROOM_MILLIKELVIN);
        const uint64_t nitrogen = sim::LabGasMicromoles(140000, ROOM_MILLIKELVIN);
        const uint64_t hotNitrogen = sim::LabGasMicromoles(200000, HOT_MILLIKELVIN);
        sim::ReactionTableDefinition definition = sim::MakeCombustionTestTable();
        definition.worldLayout.cellRegions = {
            {.name = "air",
             .layer = 0,
             .wholeWorld = true,
             .contents = {{.species = "oxygen", .micromoles = oxygen}, {.species = "nitrogen", .micromoles = nitrogen}},
             .temperatureMilliKelvin = static_cast<int32_t>(ROOM_MILLIKELVIN)},
            Region("wood", 1, WOOD_MIN, WOOD_EDGE, *wood, ROOM_MILLIKELVIN),
            Region("hot", 1, HOT_MIN, HOT_EDGE, {{.species = "nitrogen", .micromoles = hotNitrogen}}, HOT_MILLIKELVIN),
            Region("slope", 1, SLOPE_MIN, SLOPE_EDGE,
                   {{.species = "carbon", .micromoles = SLOPE_CARBON},
                    {.species = "carbon_monoxide", .micromoles = SLOPE_MONOXIDE},
                    {.species = "carbon_dioxide", .micromoles = SLOPE_DIOXIDE}},
                   SLOPE_MILLIKELVIN)};
        auto baked = sim::BakeReactionTable(definition);
        if (!baked)
            return std::unexpected("組み立てつきの表を作れない");

        Scene scene{.table = std::move(*baked)};
        scene.cellulose = scene.table.SpeciesId("cellulose");
        scene.carbon = scene.table.SpeciesId("carbon");
        scene.carbonDioxide = scene.table.SpeciesId("carbon_dioxide");
        scene.oxygen = scene.table.SpeciesId("oxygen");

        // --- コマンド: 刻み 2 に木の真ん中へ火 ---
        scene.frameCommands.resize(FRAME_COUNT);
        scene.frameCommands[0].push_back(
            sim::MakeLabTemperatureCommand(IGNITE_TICK, 0, IGNITE_CELL, IGNITE_MILLIKELVIN));

        return scene;
    }

    // 結論の量の一覧(ADR-0638 の表)。熱は塊の隣の 2 セルの厚さ(塊を除く)
    std::vector<Conclusion> MakeConclusions(const Scene& scene) {
        const sim::WorldQueryBox wood = CellBox(WOOD_MIN, WOOD_EDGE);
        const sim::WorldQueryBox around = CellBox({WOOD_MIN[0] - 1, WOOD_MIN[1] - 1, WOOD_MIN[2] - 1}, WOOD_EDGE + 2);
        const sim::WorldQueryBox heatProbe = CellBox({HOT_MIN[0] + HOT_EDGE, HOT_MIN[1], HOT_MIN[2]}, HOT_EDGE);
        const sim::WorldQueryBox hot = CellBox(HOT_MIN, HOT_EDGE);
        const sim::WorldQueryBox slope = CellBox(SLOPE_MIN, SLOPE_EDGE);
        using Kind = sim::WorldQueryKind;

        return {
            {"火: 木に残ったセルロース",
             {.kind = Kind::SpeciesAmount, .box = wood, .species = scene.cellulose},
             AMOUNT_TOLERANCE_MICROMOLES},
            {"火: 木の周りの酸素",
             {.kind = Kind::SpeciesAmount, .box = around, .species = scene.oxygen},
             AMOUNT_TOLERANCE_MICROMOLES},
            {"火: 木の最高温度", {.kind = Kind::MaxTemperature, .box = around}, TEMPERATURE_TOLERANCE_MILLIKELVIN},
            {"火: 1,000 K 以上の体積",
             {.kind = Kind::VolumeAtOrAbove, .box = around, .temperatureMilliKelvin = HOT_CELL_MILLIKELVIN},
             CELL_VOLUME_MM3},
            {"熱: 塊の最高温度", {.kind = Kind::MaxTemperature, .box = hot}, TEMPERATURE_TOLERANCE_MILLIKELVIN},
            {"熱: 隣に届いた温度", {.kind = Kind::MaxTemperature, .box = heatProbe}, TEMPERATURE_TOLERANCE_MILLIKELVIN},
            {"坂: 残った炭",
             {.kind = Kind::SpeciesAmount, .box = slope, .species = scene.carbon},
             AMOUNT_TOLERANCE_MICROMOLES},
            {"坂: 残った CO2",
             {.kind = Kind::SpeciesAmount, .box = slope, .species = scene.carbonDioxide},
             AMOUNT_TOLERANCE_MICROMOLES},
            {"坂: 塊の最高温度", {.kind = Kind::MaxTemperature, .box = slope}, TEMPERATURE_TOLERANCE_MILLIKELVIN},
        };
    }

    sim::GpuWorldOptions WorldOptions(const test::GpuTestOptions& options, const Scene& scene) {
        return {.listType = options.queueType,
                .shape = SHAPE,
                .viewSpecies = {scene.cellulose, scene.carbon, scene.carbonDioxide},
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

    // 1 つのデバイスで場面を回す(gpu_world_reference_test の RunWorld と同じ投げ方: 枠の数だけ待たずに投げ、遅れて読む)
    std::expected<RunResult, std::string> RunWorld(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                   const Scene& scene) {
        ComPtr<ID3D12CommandQueue> queue;
        const D3D12_COMMAND_QUEUE_DESC queueDesc{.Type = options.queueType};
        ComPtr<ID3D12Fence> fence;
        if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("キューかフェンスを作れない");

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

        return result;
    }

    [[nodiscard]] uint64_t Difference(uint64_t a, uint64_t b) {
        return a > b ? a - b : b - a;
    }

    // 結論の量を比べる。外れた量の数を返す(量ごとにログ)
    uint32_t CompareConclusions(std::span<const Conclusion> conclusions, std::span<const uint64_t> start,
                                std::span<const uint64_t> hardware, std::span<const uint64_t> warp) {
        uint32_t outside = 0;
        for (size_t index = 0; index < conclusions.size(); ++index) {
            const uint64_t difference = Difference(hardware[index], warp[index]);
            const uint64_t change = Difference(hardware[index], start[index]);
            const uint64_t limit = std::max(conclusions[index].absoluteTolerance, change / RELATIVE_DIVISOR);
            const bool inside = difference <= limit;
            outside += inside ? 0 : 1;
            Log(Channel::Gpu, inside ? Level::Info : Level::Error,
                "  {}: 初め {} → ハードウェア {} / WARP {}(差 {}・許容 {}){}", conclusions[index].name, start[index],
                hardware[index], warp[index], difference, limit, inside ? "" : " ← 外");
        }

        return outside;
    }

    // 帳簿の量(エネルギー・液体・押す物質・体のエネルギー)が刻みごとに差 0
    std::expected<void, std::string> CompareLedgers(const RunResult& hardware, const RunResult& warp) {
        if (hardware.summaries.size() != warp.summaries.size())
            return std::unexpected("刻みの要約の数が違う");

        for (size_t index = 0; index < hardware.summaries.size(); ++index) {
            const sim::WorldTickSummary& a = hardware.summaries[index];
            const sim::WorldTickSummary& b = warp.summaries[index];
            if (a.tick != b.tick || a.energy != b.energy || a.liquidAmount != b.liquidAmount ||
                a.pushedAmount != b.pushedAmount || a.bodyEnergy != b.bodyEnergy)
                return std::unexpected(
                    std::format("刻み {} の帳簿が違う(エネルギー {} / {} mJ)", a.tick, a.energy, b.energy));
        }

        return {};
    }

    // 結論の量の初めの世界の値(許容の物差しと、場面が本物かの比べに使う)
    std::vector<uint64_t> StartAnswers(const Scene& scene, std::span<const sim::WorldQuery> queries) {
        const sim::GpuWorldOptions options = WorldOptions({}, scene);
        const sim::MultiresNest initial = sim::MakeGpuWorldNest(scene.table, options);

        return sim::AnswerGpuWorldQueries(initial, scene.table, options, queries);
    }

    // 場面が本物か: 燃えた・熱が隣へ届いた・坂の反応が進んだ(どれも起きなければ比べる意味が無い。添字は MakeConclusions の順)
    std::expected<void, std::string> CheckSceneHappened(std::span<const uint64_t> start,
                                                        std::span<const uint64_t> values) {
        if (values[0] >= start[0])
            return std::unexpected(std::format("木が燃えていない(セルロース {} → {} µmol)", start[0], values[0]));
        if (values[5] <= start[5] + TEMPERATURE_TOLERANCE_MILLIKELVIN)
            return std::unexpected(std::format("熱が隣へ届いていない({} → {} mK)", start[5], values[5]));
        if (values[6] >= start[6])
            return std::unexpected(std::format("坂の反応が進んでいない(炭 {} → {} µmol)", start[6], values[6]));

        return {};
    }

    std::expected<std::vector<RunResult>, std::string> RunBoth(const test::GpuTestOptions& options,
                                                               const Scene& scene) {
        std::vector<RunResult> runs;
        for (const gpu::AdapterKind adapter : {gpu::AdapterKind::Hardware, gpu::AdapterKind::Warp}) {
            test::GpuTestOptions deviceOptions = options;
            deviceOptions.adapter = adapter;
            const auto device = gpu::Device::Create(adapter, test::TestDeviceOptions(deviceOptions));
            if (!device)
                return std::unexpected(std::format("{} のデバイスを作れない", gpu::AdapterKindName(adapter)));

            auto run = RunWorld(device->Get(), deviceOptions, scene);
            if (!run)
                return std::unexpected(std::format("{}: {}", gpu::AdapterKindName(adapter), run.error()));
            if (run->assertCount != 0)
                return std::unexpected(
                    std::format("{}: シェーダーの assert が {} 件", gpu::AdapterKindName(adapter), run->assertCount));
            if (!test::PassesValidation(*device, "gpu_crossdevice_test"))
                return std::unexpected(std::format("{}: debug layer のエラー", gpu::AdapterKindName(adapter)));

            runs.push_back(std::move(*run));
        }

        return runs;
    }

    int Run(std::span<char*> arguments) {
        const auto options = test::ParseGpuTestOptions(arguments);
        if (!options || options->adapter == gpu::AdapterKind::Warp) {
            Log(Channel::Gpu, Level::Error, "使い方: gpu_crossdevice_test [--queue direct|compute] [--no-gbv]");
            return 2;
        }

        const auto scene = MakeScene();
        if (!scene) {
            Log(Channel::Gpu, Level::Error, "gpu_crossdevice_test: FAILED({})", scene.error());
            return 1;
        }

        const auto runs = RunBoth(*options, *scene);
        if (!runs) {
            Log(Channel::Gpu, Level::Error, "gpu_crossdevice_test: FAILED({})", runs.error());
            return 1;
        }

        // --- 結論の量(世界の問い合わせ)を両方の木から ---
        const std::vector<Conclusion> conclusions = MakeConclusions(*scene);
        std::vector<sim::WorldQuery> queries;
        for (const Conclusion& conclusion : conclusions)
            queries.push_back(conclusion.query);

        const sim::GpuWorldOptions worldOptions = WorldOptions(*options, *scene);
        const std::vector<uint64_t> hardware = sim::AnswerGpuWorldQueries((*runs)[0].nest, scene->table, worldOptions,
                                                                          queries);
        const std::vector<uint64_t> warp = sim::AnswerGpuWorldQueries((*runs)[1].nest, scene->table, worldOptions,
                                                                      queries);
        Log(Channel::Gpu, Level::Info, "gpu_crossdevice_test: {} 刻みの後の結論の量", FRAME_COUNT * TICKS_PER_FRAME);
        const std::vector<uint64_t> start = StartAnswers(*scene, queries);
        const uint32_t outside = CompareConclusions(conclusions, start, hardware, warp);

        // --- ビット単位で同じか(出すだけ。D-755)---
        const bool sameState = sim::HashWholeNest((*runs)[0].nest) == sim::HashWholeNest((*runs)[1].nest);
        const bool sameSummaries = (*runs)[0].summaries == (*runs)[1].summaries;
        Log(Channel::Gpu, Level::Info, "  世界の木のハッシュ {}・刻みの要約 {}(記録。合否に入れない)",
            sameState ? "同じ" : "違う", sameSummaries ? "全部同じ" : "違う刻みがある");

        const auto ledgers = CompareLedgers((*runs)[0], (*runs)[1]);
        const auto happened = CheckSceneHappened(start, hardware);
        if (outside != 0 || !ledgers || !happened) {
            Log(Channel::Gpu, Level::Error, "gpu_crossdevice_test: FAILED(許容の外 {} 個{}{})", outside,
                ledgers ? "" : "・" + ledgers.error(), happened ? "" : "・" + happened.error());
            return 1;
        }

        Log(Channel::Gpu, Level::Info, "gpu_crossdevice_test: OK(結論の量 {} 個が許容の中・帳簿が刻みごとに差 0)",
            conclusions.size());
        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::span(argv, static_cast<size_t>(argc)));
    SingletonFinalizer::Finalize();

    return exitCode;
}
