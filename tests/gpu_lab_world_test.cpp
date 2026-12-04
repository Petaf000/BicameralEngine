// gpu_lab_world_test.cpp — 新しい世界の実験室(sim/lab_world_session = GpuWorld の箱の形)の物質の付け替え(T-1542・ADR-0603)。
// 試験の表の箱で木を燃やし、燃えている途中で物質の一覧が変わる表(水素・オゾンを足してセルロースを消した表)に替える。
// 印のティックに GPU(GpuWorld の RemapLabSpecies)と CPU の参照(RemapLabBox)が箱の全部のセルを名前で付け替え、
//   - CPU の参照と許容の内(D-709)・GPU の箱にセルロースが無く(表に無い)水素がある・表の外の ID が無い
//   - 印の前に置いた木の材料は新しい表の ID になる(セルロースは落ちる。RemapLabCommand)
//   - 元の表へ戻す(物質の一覧がもう一度変わる)と続けて CPU と許容の内
//   - 記録(BLAB)を読み直し、最初の表だけを持つ別の実験室で記録の表を足して再生すると同じハッシュの列
// 根が立方体に並ばない箱(T-1558。4×1×2 = 32×8×16 セル): 根の境をまたいで木を燃やし、CPU と許容の内・箱の角の窒素がそのまま・
//   記録から同じ形の別の実験室で再生すると同じハッシュの列
// 細かくする(T-1557・ADR-0614): 細かくできる箱(根 1・枠 LAB_DEFAULT_REFINE_BLOCKS)で燃やしている途中に火の周りを 2 段細かくし、
//   - 細かくしたブロックがある・CPU の参照(StepLabBox)と箱のセルも細かいセルも許容の内(細かくしたブロックの数も同じ)
//   - 細かくした後に細かいセルへ置いた熱が CPU と同じに流れる・記録を別の実験室で再生すると同じハッシュの列
// 引数は gpu_test_options.h。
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
#include "sim/lab_world_session.h"

using namespace bicameral;

namespace {

    constexpr uint64_t FIRST_TABLE_VERSION = 0x1111;  // 試験の中だけの版(違えばよい)
    constexpr uint64_t SPECIES_TABLE_VERSION = 0x4444;
    constexpr uint32_t ROOM_MILLIKELVIN = 300000;
    constexpr uint32_t IGNITE_TICK = 3;
    constexpr uint32_t IGNITE_MILLIKELVIN = 1500000;
    constexpr uint32_t FIRE_TICKS = 30;      // 物質の一覧を替える前に燃やすティック
    constexpr uint32_t CHANGED_TICKS = 40;   // 替えた表で流すティック
    constexpr uint32_t RESTORED_TICKS = 20;  // 元の表へ戻して流すティック
    constexpr uint64_t HYDROGEN_MICROMOLES = 100000;
    constexpr sim::LabCellPosition HYDROGEN_CELL = {.x = 1, .y = 1, .z = 1};
    constexpr lab::LabBoxShape LONG_SHAPE = {.rootsX = 4, .rootsY = 1, .rootsZ = 2, .refineBlocks = 0};
    constexpr uint32_t LONG_TICKS = 40;
    constexpr uint32_t REFINED_TICKS = 20;                // 細かくした後に流すティック
    constexpr uint32_t REFINED_HOT_MILLIKELVIN = 900000;  // 細かいセル 1 つへ置く熱

    // 読み戻した箱の物質 species の合計と、表の外の ID のセルの数
    struct BoxCount {
        uint64_t amount = 0;
        uint32_t outsideIds = 0;
    };

    BoxCount CountBox(const sim::LabWorldSession& session, uint32_t species) {
        BoxCount count;
        const auto speciesCount = static_cast<uint32_t>(session.Table().species.size());
        for (uint32_t index = 0; index < sim::LabBoxCellCount(session.Shape()); ++index) {
            const reaction::RxCell cell = sim::LabBoxCell(session.State(), index, session.Shape());
            for (uint32_t i = 0; i < cell.speciesCount; ++i) {
                count.amount += cell.species[i] == species ? cell.amounts[i] : 0;
                count.outsideIds += cell.species[i] >= speciesCount ? 1 : 0;
            }
        }

        return count;
    }

    std::expected<void, std::string> CompareInside(sim::LabWorldSession& session, std::string_view when) {
        const auto comparison = session.CompareWithCpu();
        if (!comparison)
            return std::unexpected(comparison.error());

        Log(Channel::Gpu, Level::Info,
            "gpu_lab_world_test: {}: S({}) の CPU との差 エネルギー {} mJ・量 {} µmol・外 {} セル", when,
            comparison->tick, comparison->maxEnergyDifference, comparison->maxAmountDifference, comparison->outside);
        if (!comparison->Inside())
            return std::unexpected(std::format("{}: CPU の参照と許容の外({})", when, comparison->first));

        if (session.AssertCount() != 0)
            return std::unexpected(std::format("{}: シェーダーの assert が {} 件", when, session.AssertCount()));

        return {};
    }

    // 空気の箱に木を 8 セル置いて火を付け、燃やす
    std::expected<void, std::string> Burn(sim::LabWorldSession& session, const sim::LabMaterial& wood) {
        const sim::BakedReactionTable& table = session.Table();
        const std::array<sim::SpeciesAmount, 2> air = {
            sim::SpeciesAmount{.species = table.SpeciesId("oxygen"),
                               .amount = sim::LabGasMicromoles(40000, ROOM_MILLIKELVIN)},
            sim::SpeciesAmount{.species = table.SpeciesId("nitrogen"),
                               .amount = sim::LabGasMicromoles(160000, ROOM_MILLIKELVIN)}};
        static_cast<void>(session.PlaceRegion(sim::LabWholeBox(session.Shape()), air, ROOM_MILLIKELVIN));
        for (uint32_t i = 0; i < 8; ++i) {
            static_cast<void>(session.Place({.x = 3 + (i & 1u), .y = 3 + ((i >> 1) & 1u), .z = 3 + (i >> 2)},
                                            wood.contents, ROOM_MILLIKELVIN));
        }

        if (auto stepped = session.Step(IGNITE_TICK); !stepped)
            return stepped;

        static_cast<void>(session.SetTemperature({.x = 3, .y = 3, .z = 3}, IGNITE_MILLIKELVIN));

        return session.Step(FIRE_TICKS);
    }

    std::expected<void, std::string> RunSpeciesChange(ID3D12Device5* device, const sim::BakedReactionTable& first,
                                                      const sim::BakedReactionTable& changed) {
        auto session = sim::LabWorldSession::Create(device, first, FIRST_TABLE_VERSION);
        if (!session)
            return std::unexpected(session.error());

        const std::vector<sim::LabMaterial> materials = sim::MakeLabMaterials(first);
        const auto wood = std::ranges::find_if(materials, [](const sim::LabMaterial& m) { return m.name == "木"; });
        if (wood == materials.end())
            return std::unexpected("木の材料が無い");

        if (auto burned = Burn(*session, *wood); !burned)
            return burned;

        // --- 印の前に置いた木(セルロースは新しい表に無いので落ちる)→ 表を替える → 新しい表の水素を置く ---
        static_cast<void>(session->Place({.x = 0, .y = 0, .z = 0}, wood->contents, ROOM_MILLIKELVIN));
        if (auto change = session->ChangeTable(changed, SPECIES_TABLE_VERSION, "species"); !change)
            return change;

        const std::array<sim::SpeciesAmount, 1> hydrogen = {
            sim::SpeciesAmount{.species = changed.SpeciesId("hydrogen"), .amount = HYDROGEN_MICROMOLES}};
        if (hydrogen[0].species == 0 || changed.SpeciesId("cellulose") != 0)
            return std::unexpected("付け替えの表に水素が無いかセルロースがある");

        static_cast<void>(session->Place(HYDROGEN_CELL, hydrogen, ROOM_MILLIKELVIN));
        if (auto stepped = session->Step(1); !stepped)
            return stepped;

        if (auto inside = CompareInside(*session, "物質の一覧を替えたティック"); !inside)
            return inside;

        const BoxCount hydrogenCount = CountBox(*session, hydrogen[0].species);
        if (hydrogenCount.outsideIds != 0 || hydrogenCount.amount <= HYDROGEN_MICROMOLES)
            return std::unexpected(std::format("付け替えた箱の水素 {} µmol(置いた {} より多いはず)・表の外の ID {} 個",
                                               hydrogenCount.amount, HYDROGEN_MICROMOLES, hydrogenCount.outsideIds));

        if (auto stepped = session->Step(CHANGED_TICKS); !stepped)
            return stepped;

        if (auto inside = CompareInside(*session, "替えた表で流した"); !inside)
            return inside;

        // --- 元の表へ戻す(物質の一覧がもう一度変わる。水素・オゾンは元素に分かれる)---
        if (auto change = session->ChangeTable(first, FIRST_TABLE_VERSION, "first"); !change)
            return change;

        if (auto stepped = session->Step(RESTORED_TICKS); !stepped)
            return stepped;

        if (auto inside = CompareInside(*session, "元の表へ戻して流した"); !inside)
            return inside;

        if (CountBox(*session, first.SpeciesId("oxygen")).outsideIds != 0)
            return std::unexpected("元の表へ戻した箱に表の外の ID がある");

        // --- 記録をファイルの形にして読み直し、最初の表だけを持つ別の実験室で表を足して再生する ---
        const sim::LabRecording recorded = session->Recording();
        const auto parsed = sim::ParseLabRecording(sim::SerializeLabRecording(recorded));
        if (!parsed)
            return std::unexpected(parsed.error());

        auto other = sim::LabWorldSession::Create(device, first, FIRST_TABLE_VERSION);
        if (!other)
            return std::unexpected(other.error());

        other->AddTable(changed, SPECIES_TABLE_VERSION, "species");
        if (auto replayed = other->Replay(*parsed); !replayed)
            return replayed;

        if (auto finished = other->Finish(); !finished)
            return finished;

        if (other->ReplayDivergence() || other->CompletedTicks() != recorded.tickCount)
            return std::unexpected(std::format("物質の一覧を替えた記録の再生が元と違う(ティック {}・流した {} / {})",
                                               other->ReplayDivergence().value_or(0), other->CompletedTicks(),
                                               recorded.tickCount));

        return {};
    }

    // 根が立方体に並ばない箱(T-1558): 根の境(x = 8・z = 8)をまたいで木を置いて燃やす
    std::expected<void, std::string> RunLongBox(ID3D12Device5* device, const sim::BakedReactionTable& table) {
        auto session = sim::LabWorldSession::Create(device, table, FIRST_TABLE_VERSION, LONG_SHAPE);
        if (!session)
            return std::unexpected(session.error());

        const std::vector<sim::LabMaterial> materials = sim::MakeLabMaterials(table);
        const auto wood = std::ranges::find_if(materials, [](const sim::LabMaterial& m) { return m.name == "木"; });
        if (wood == materials.end())
            return std::unexpected("木の材料が無い");

        const uint64_t nitrogen = sim::LabGasMicromoles(160000, ROOM_MILLIKELVIN);
        const std::array<sim::SpeciesAmount, 2> air = {
            sim::SpeciesAmount{.species = table.SpeciesId("oxygen"),
                               .amount = sim::LabGasMicromoles(40000, ROOM_MILLIKELVIN)},
            sim::SpeciesAmount{.species = table.SpeciesId("nitrogen"), .amount = nitrogen}};
        static_cast<void>(session->PlaceRegion(sim::LabWholeBox(LONG_SHAPE), air, ROOM_MILLIKELVIN));
        for (uint32_t i = 0; i < 8; ++i) {
            static_cast<void>(session->Place({.x = 7 + (i & 1u), .y = 3 + ((i >> 1) & 1u), .z = 7 + (i >> 2)},
                                             wood->contents, ROOM_MILLIKELVIN));
        }

        if (auto stepped = session->Step(IGNITE_TICK); !stepped)
            return stepped;

        static_cast<void>(session->SetTemperature({.x = 7, .y = 3, .z = 7}, IGNITE_MILLIKELVIN));
        if (auto stepped = session->Step(LONG_TICKS); !stepped)
            return stepped;

        if (auto inside = CompareInside(*session, "4×1×2 の箱で燃やした"); !inside)
            return inside;

        // --- 箱の遠い角(x = 31・y = 7・z = 15)の窒素は範囲で置いた量のまま(箱全体に当たった)---
        const sim::LabCellPosition farCorner = {.x = 31, .y = 7, .z = 15};
        const reaction::RxCell corner = sim::LabBoxCell(session->State(), farCorner.Index(), LONG_SHAPE);
        uint64_t cornerNitrogen = 0;
        for (uint32_t i = 0; i < corner.speciesCount; ++i)
            cornerNitrogen += corner.species[i] == air[1].species ? corner.amounts[i] : 0;

        if (cornerNitrogen != nitrogen)
            return std::unexpected(std::format("箱の遠い角の窒素 {} µmol(置いた {})", cornerNitrogen, nitrogen));

        // --- 記録から同じ形の別の実験室で再生すると同じハッシュの列 ---
        const auto parsed = sim::ParseLabRecording(sim::SerializeLabRecording(session->Recording()));
        if (!parsed || !sim::SameLabShape(parsed->shape, LONG_SHAPE))
            return std::unexpected("4×1×2 の箱の記録を読み直せない");

        auto other = sim::LabWorldSession::Create(device, table, FIRST_TABLE_VERSION, LONG_SHAPE);
        if (!other)
            return std::unexpected(other.error());

        auto replayed = other->Replay(*parsed);
        if (replayed)
            replayed = other->Finish();

        if (!replayed)
            return replayed;

        if (other->ReplayDivergence() || other->CompletedTicks() != parsed->tickCount)
            return std::unexpected(
                std::format("4×1×2 の箱の再生が元と違う(ティック {})", other->ReplayDivergence().value_or(0)));

        return {};
    }

    // 細かくできる箱で燃やし、火の周りを 2 段細かくして流す(T-1557)
    std::expected<void, std::string> RunRefine(ID3D12Device5* device, const sim::BakedReactionTable& table) {
        const lab::LabBoxShape shape = {
            .rootsX = 1, .rootsY = 1, .rootsZ = 1, .refineBlocks = sim::LAB_DEFAULT_REFINE_BLOCKS};
        auto session = sim::LabWorldSession::Create(device, table, FIRST_TABLE_VERSION, shape);
        if (!session)
            return std::unexpected(session.error());

        const std::vector<sim::LabMaterial> materials = sim::MakeLabMaterials(table);
        const auto wood = std::ranges::find_if(materials, [](const sim::LabMaterial& m) { return m.name == "木"; });
        if (wood == materials.end())
            return std::unexpected("木の材料が無い");

        if (auto burned = Burn(*session, *wood); !burned)
            return burned;

        // --- 火の周り (2..5)³ を 2 段細かくする → 次のティックに細かいセル 1 つへ熱を置く ---
        const sim::LabCellRange around = {.low = {.x = 2, .y = 2, .z = 2}, .high = {.x = 5, .y = 5, .z = 5}};
        if (!session->Refine(around, lab::LAB_MAX_REFINE_LEVELS))
            return std::unexpected("細かくする印を置けない");

        if (auto stepped = session->Step(1); !stepped)
            return stepped;

        if (auto inside = CompareInside(*session, "細かくしたティック"); !inside)
            return inside;

        if (sim::LabRefinedBlockCount(session->State()) == 0)
            return std::unexpected("細かくしたブロックが無い");

        const sim::LabCellPosition fine = {.x = 9, .y = 9, .z = 9, .level = lab::LAB_MAX_REFINE_LEVELS};
        static_cast<void>(session->SetTemperature(fine, REFINED_HOT_MILLIKELVIN));
        if (auto stepped = session->Step(REFINED_TICKS); !stepped)
            return stepped;

        if (auto inside = CompareInside(*session, "細かくして流した"); !inside)
            return inside;

        Log(Channel::Gpu, Level::Info, "gpu_lab_world_test: 細かくしたブロック {} 個(枠 {})",
            sim::LabRefinedBlockCount(session->State()), shape.refineBlocks);

        // --- 記録を別の実験室で再生する ---
        const sim::LabRecording recorded = session->Recording();
        auto other = sim::LabWorldSession::Create(device, table, FIRST_TABLE_VERSION, shape);
        if (!other)
            return std::unexpected(other.error());

        if (auto replayed = other->Replay(recorded); !replayed)
            return replayed;

        if (auto finished = other->Finish(); !finished)
            return finished;

        if (other->ReplayDivergence() || other->CompletedTicks() != recorded.tickCount)
            return std::unexpected(std::format("細かくした記録の再生が元と違う(ティック {}・流した {} / {})",
                                               other->ReplayDivergence().value_or(0), other->CompletedTicks(),
                                               recorded.tickCount));

        return {};
    }

    int Run(std::span<char*> arguments) {
        const auto options = test::ParseGpuTestOptions(arguments);
        if (!options) {
            Log(Channel::Gpu, Level::Error, "使い方: gpu_lab_world_test [--warp]");
            return 2;
        }

        const auto first = sim::BakeReactionTable(sim::MakeCombustionTestTable());
        const auto changed = sim::BakeReactionTable(sim::MakeSpeciesChangedTestTable());
        const auto device = gpu::Device::Create(options->adapter, test::TestDeviceOptions(*options));
        if (!first || !changed || !device) {
            Log(Channel::Gpu, Level::Error, "gpu_lab_world_test: FAILED(表かデバイスを作れない)");
            return 1;
        }

        if (auto result = RunSpeciesChange(device->Get(), *first, *changed); !result) {
            Log(Channel::Gpu, Level::Error, "gpu_lab_world_test: FAILED(物質を足す・消す表: {})", result.error());
            return 1;
        }

        if (auto result = RunLongBox(device->Get(), *first); !result) {
            Log(Channel::Gpu, Level::Error, "gpu_lab_world_test: FAILED(根が立方体に並ばない箱: {})", result.error());
            return 1;
        }

        if (auto result = RunRefine(device->Get(), *first); !result) {
            Log(Channel::Gpu, Level::Error, "gpu_lab_world_test: FAILED(細かくする: {})", result.error());
            return 1;
        }

        Log(Channel::Gpu, Level::Info, "gpu_lab_world_test: PASSED");

        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::span(argv, static_cast<size_t>(argc)));
    SingletonFinalizer::Finalize();

    return exitCode;
}
