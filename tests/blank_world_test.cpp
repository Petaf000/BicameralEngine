// blank_world_test.cpp — ブランクの世界(D-455・ADR-0151 の 3・T-0371)が本当に空で、何も起きないことを CPU で確かめる。
//
// 確かめること:
//   - ブランクの表(script::LoadBlankReactionTable): 物質は使わない 0 番だけ・規則 0・元素 0・読んだパッケージ 0。
//     版は何度作っても同じで、中身(再生ファイルに残す TableBytes)から同じ版の表に作り直せる(RebuildReactionTable)
//   - ブランクの世界(表の世界の組み立てが無い = 新しい世界の初めの箱は全部空)を新しい世界の CPU の参照(StepGpuWorldReference。
//     tests/new_world_reference.h。T-1588 で仮の世界の ProbeReference から載せ替えた)で進めても、状態の要約(区画ごとのハッシュ)・
//     エネルギー・液体の量が刻み 0 のまま(ブロックの見出しの区画は刻みの段取りの印を持つので比べない)・
//     どの物質の量も 0。空の表でも、試験の表(法則はあるが物が無い)でも同じ
//   - 再生ファイルが世界の種類(ブランク・サンプル)を持ち、読み書きで変わらない
// GPU の刻みが同じになることは gpu_probe_blank_test(仮の世界)。
#include <cstdio>
#include <vector>

#include "core/aliases.h"
#include "new_world_reference.h"
#include "reaction_test_table.h"
#include "save/replay_session.h"
#include "script/reaction_table_loader.h"

using namespace bicameral;
using namespace bicameral::sim;

namespace {

    // CPU の参照は箱の全部のセル(32³)を毎刻み計算するので debug では遅い。何も起きないことは数刻みで分かる
    constexpr uint64_t STILL_TICKS = 4;

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("FAILED line %d: %s\n", line, text);
        ++failureCount;
    }

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

    // 表のどの物質も箱に無い
    bool NoSpecies(const NewWorldReference& reference) {
        for (uint32_t species = 1; species < reference.Table().species.size(); ++species) {
            if (reference.SpeciesAmount(species) != 0)
                return false;
        }

        return true;
    }

    // --- ブランクの表 ---

    void TestBlankTable() {
        const auto blank = script::LoadBlankReactionTable();
        EXPECT(blank.has_value());
        if (!blank)
            return;

        EXPECT(blank->table.species.size() == 1);  // 使わない 0 番だけ
        EXPECT(blank->table.rules.empty());
        EXPECT(blank->table.elementNames.empty());
        EXPECT(blank->table.warnings.empty());
        EXPECT(blank->loadOrder.empty() && blank->rejected.empty() && !blank->modifiedWorld);

        // 版は何度作っても同じ・中身から同じ表に作り直せる(再生ファイルの表。T-0193)
        const auto again = script::LoadBlankReactionTable();
        EXPECT(again.has_value() && again->tableVersion == blank->tableVersion &&
               again->tableBytes == blank->tableBytes);

        const auto rebuilt = script::RebuildReactionTable(blank->tableBytes, blank->tableVersion);
        EXPECT(rebuilt.has_value());
        if (rebuilt) {
            EXPECT(rebuilt->tableVersion == blank->tableVersion);
            EXPECT(rebuilt->table.species.size() == 1 && rebuilt->table.rules.empty());
        }
    }

    // --- ブランクの世界は何も起きない ---

    // table は表の世界の組み立てを持たない表(初めの箱が全部空)
    void TestBlankWorldStill(const BakedReactionTable& table, const char* name) {
        EXPECT(table.worldLayout.cellRegions.empty());

        NewWorldReference reference(table);
        const auto initial = reference.Summary();
        EXPECT(initial.has_value());
        if (!initial) {
            std::printf("  %s: 要約を作れない: %s\n", name, initial.error().c_str());
            return;
        }

        EXPECT(initial->energy == 0 && initial->liquidAmount == 0 && initial->pushedAmount == 0 &&
               initial->bodyEnergy == 0);
        EXPECT(NoSpecies(reference));

        // ブロックの見出しの区画(blocks)は比べない: 世界の中身ではなく刻みの段取りの印(最後に活性で刻んだ刻み・最後に変わった刻み・
        // 次に評価する刻み。common/multires.hlsli の MrBlock)を持ち、何も起きない世界でも刻みとともに変わる。
        // ほかの区画(セル・頁・端数など = 世界の中身)は刻み 0 のまま
        bool still = true;
        for (uint64_t tick = 0; tick < STILL_TICKS; ++tick) {
            reference.Advance(tick, {});
            const auto state = reference.Summary();
            bool same = state.has_value() && state->regionNames == initial->regionNames && state->energy == 0 &&
                        state->liquidAmount == 0 && state->pushedAmount == 0 && state->bodyEnergy == 0;
            for (size_t region = 0; same && region < state->regionHashes.size(); ++region) {
                if (state->regionNames[region] == "blocks" ||
                    state->regionHashes[region] == initial->regionHashes[region])
                    continue;

                std::printf("  %s: 刻み %llu で区画 %s が変わった\n", name, static_cast<unsigned long long>(tick + 1),
                            state->regionNames[region].c_str());
                same = false;
            }

            still = still && same;
        }

        EXPECT(still);
        EXPECT(NoSpecies(reference));
        std::printf("  %s: %llu 刻み、ブロックの見出しの外の区画が刻み 0 のまま(初めのハッシュ %016llx): %s\n", name,
                    static_cast<unsigned long long>(STILL_TICKS), static_cast<unsigned long long>(initial->stateHash),
                    still ? "OK" : "FAILED");
    }

    // --- 再生ファイルの世界の種類 ---

    void TestReplayWorld() {
        for (const save::ReplayWorld world : {save::ReplayWorld::Blank, save::ReplayWorld::Sample}) {
            save::ReplayRecorder recorder;
            recorder.SetWorld(world);
            recorder.AddHash(1, 0x1234);
            const save::ReplayFile built = recorder.Build();
            EXPECT(built.world == world);

            const auto bytes = save::SerializeReplay(built);
            EXPECT(bytes.has_value());
            if (!bytes)
                continue;

            const auto parsed = save::ParseReplay(*bytes);
            EXPECT(parsed.has_value() && parsed->world == world);
        }

        // 既定はサンプルの世界(今までの記録と同じ)
        EXPECT(save::ReplayRecorder{}.Build().world == save::ReplayWorld::Sample);
    }

}  // namespace

int main() {
    TestBlankTable();

    if (const auto blank = script::LoadBlankReactionTable())
        TestBlankWorldStill(blank->table, "空の表");

    // 試験の表から世界の組み立てだけを外す(法則はあるが物が無い)
    ReactionTableDefinition lawsOnly = MakeCombustionTestTable();
    lawsOnly.worldLayout = {};
    if (const auto table = BakeReactionTable(lawsOnly))
        TestBlankWorldStill(*table, "試験の表(法則だけで物が無い)");
    else
        EXPECT(false);

    TestReplayWorld();

    std::printf("blank_world_test: %s\n", failureCount == 0 ? "OK" : "FAILED");

    return failureCount == 0 ? 0 : 1;
}
