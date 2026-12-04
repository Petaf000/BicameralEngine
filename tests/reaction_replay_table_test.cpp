// reaction_replay_table_test.cpp — 再生ファイルに残した反応表(T-0170・T-0193・ADR-0050)だけで、元のパッケージのフォルダが無くても
// 同じ表で再生でき、刻みごとのハッシュ列が一致することを、新しい世界の CPU の参照(StepGpuWorldReference。tests/new_world_reference.h。
// T-1588・R-13a-4 で仮の世界の ProbeReference から載せ替えた)で確かめる。ハッシュは GpuWorld の刻みの要約と同じ作り(SummarizeGpuWorldNest)。
// 場面は窓の --new-world と同じ箱(32³)。再生ファイルは新しい世界の記録(版 3・ReplaySimulation::GpuWorld)として書く。
//
// 流れ: 試験の表のパッケージを一時フォルダに写して読む(初期状態の表)→ 速度と熱容量を書き換えて読み直す(差し替える表)
//   → 記録: 木箱の壁に火をつけ、刻み SWAP_TICK に差し替えの印(WORLD_COMMAND_TYPE_TABLE)を入れて進め、ハッシュと表の中身を再生ファイルに書く
//   → パッケージのフォルダを消す(読めなくなったことも確かめる)
//   → 再生: 再生ファイルの表の中身だけから表を作り直し(script::RebuildReactionTable)、ReplayPlayer でコマンドを流してハッシュを突き合わせる。
// ほかに: 作り直した表が元の表とバイトで同じ・差し替えが結果を変えている(試験になっている)・壊れた中身と違う版は拒否する。
// 物質を足す・消す差し替え(T-0242・ADR-0065): 刻み SPECIES_ADD_TICK にオゾン(O3)を足した表へ替え(後ろの物質の ID がずれる)、
// 筆でオゾンを置き、刻み SPECIES_REMOVE_TICK にオゾンの無い表へ戻す(オゾンは酸素〔O2〕に分かれる)。再生は表の中身から同じ付け替えを作る。
// 失敗すると失敗した条件を表示して 1 を返す(ctest が落ちる)。GPU は使わない。
#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "core/aliases.h"
#include "new_world_reference.h"
#include "save/replay_session.h"
#include "script/reaction_table_loader.h"
#include "sim/species_remap.h"

using namespace bicameral;
using namespace bicameral::sim;

namespace {

    constexpr std::string_view BASE_PACKAGE = "combustion_test";
    constexpr uint64_t TOTAL_TICKS = 40;
    constexpr uint64_t SWAP_TICK = 12;
    constexpr uint64_t SPECIES_ADD_TICK = 20;     // オゾンを足した表へ(T-0242)
    constexpr uint64_t OZONE_PLACE_TICK = 22;     // 筆でオゾンを置く
    constexpr uint64_t SPECIES_REMOVE_TICK = 30;  // オゾンの無い表へ戻す(オゾンは酸素に分かれる)

    // 試験の表に足すオゾン(species.luau の足す物質の表の mana_test の前に入れる。T-0498 で carbon は標準パッケージへ移った。値は文献値を丸めた試験の値: 生成エンタルピー +142.7 kJ/mol・
    // 比熱 39.2 J/(mol·K)。未確認)
    constexpr std::string_view SPECIES_ANCHOR = "    mana_test = {";
    constexpr std::string_view OZONE_SPECIES =
        "    ozone = {\n"
        "        composition = { O = 3 },\n"
        "        formation_enthalpy_j_per_mol = 142700,\n"
        "        heat_capacity_mj_per_mol_k = 39200,\n"
        "        thermal_conductivity_mw_per_m_k = units.gas_conductivity(19),\n"
        "    },\n";

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("FAILED line %d: %s\n", line, text);
        ++failureCount;
    }

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

    std::string ReadText(const fs::path& path) {
        std::ifstream file(path, std::ios::binary);

        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    // path の中の from(1 か所)を to に替える
    bool ReplaceInFile(const fs::path& path, std::string_view from, std::string_view to) {
        std::string text = ReadText(path);
        const size_t position = text.find(from);
        if (position == std::string::npos)
            return false;

        text.replace(position, from.size(), to);
        std::ofstream(path, std::ios::binary) << text;

        return true;
    }

    // 物質の一覧は同じまま、木の燃焼を 100 倍速く・窒素の熱容量を 1 割大きくする(ホットリロードで当てられる変更。
    // gpu_probe_sim_test の MakeSwappedTable と同じ考え。差し替えの後の世界が必ず変わる)。
    // 木の燃焼と窒素は標準パッケージ(real_reactions・real_matter)の値なので、サンプルのパッケージで書き直す(T-0498)
    constexpr std::string_view FASTER_COMBUSTION =
        "return {\n"
        "    cellulose_combustion = {\n"
        "        reactants = { cellulose = 1, oxygen = 6 },\n"
        "        products = { carbon_dioxide = 6, water_vapor = 5 },\n"
        "        rate = { a = \"2e12\", activation_energy_j_per_mol = 150000 },\n"
        "    },\n";

    bool ChangeTable(const fs::path& package) {
        return ReplaceInFile(package / "reactions.luau", "return {\n", FASTER_COMBUSTION) &&
               ReplaceInFile(package / "species.luau", "return species",
                             "species.nitrogen.heat_capacity_mj_per_mol_k = 32036\n\nreturn species");
    }

    // frame_loop の --auto-ignite と同じ木箱の壁に火をつけ、刻み SWAP_TICK の始めに表を差し替える。
    // オゾンの表(ozone)があれば、物質を足す・置く・消す差し替えも(T-0242)
    // 世界の長さのコマンド(世界のセル (28, 32, 32) = 窓の AUTO_IGNITE_POINT。新しい世界の箱のセルへは刻みの参照が直す)
    std::vector<Command> MakeCommands(uint64_t swapVersion, const script::LoadedReactionTable* ozone = nullptr) {
        std::vector<Command> commands = {MakeWorldPokeCommand(0, 0, WorldCellCenter(28, 32, 32)),
                                         MakeWorldPokeCommand(0, 1, WorldCellCenter(28, 33, 32)),
                                         MakeWorldPokeCommand(7, 2, WorldCellCenter(28, 32, 32)),
                                         MakeTableCommand(SWAP_TICK, 3, swapVersion)};
        if (ozone != nullptr) {
            // 1 セルあたり 50 mol(0.5 m のセル = 1/8 m³ → 400 mol/m³)を、世界のセル (30, 30, 32) を中心に半径 1 セルの球へ
            const std::array<WorldPlaceAmount, 1> contents = {
                WorldPlaceAmount{.species = ozone->table.SpeciesId("ozone"), .micromolesPerCubicMeter = 400'000'000}};
            const WorldPlace place{.center = WorldCellCenter(30, 30, 32), .size1Mm = GpuWorld::CELL_SIZE_MM};
            commands.push_back(MakeTableCommand(SPECIES_ADD_TICK, 4, ozone->tableVersion));
            commands.push_back(MakeWorldPlaceCommand(OZONE_PLACE_TICK, 5, place, contents));
            commands.push_back(MakeTableCommand(SPECIES_REMOVE_TICK, 6, swapVersion));
        }

        rng::sort(commands, CommandPrecedes);

        return commands;
    }

    // 版 → 表(差し替えの印から引く)
    using TableByVersion = std::map<uint64_t, const BakedReactionTable*>;

    // 刻みごとに commands を当てて進め、S(1)〜S(TOTAL_TICKS) のハッシュを返す。差し替えの印の版の表を tables から引く
    std::vector<save::ReplayTickHash> Run(const BakedReactionTable& initial, std::span<const Command> commands,
                                          const TableByVersion& tables) {
        NewWorldReference reference(initial);
        std::vector<save::ReplayTickHash> hashes;
        for (uint64_t tick = 0; tick < TOTAL_TICKS; ++tick) {
            const BakedReactionTable* newTable = nullptr;
            for (const Command& command : commands) {
                if (command.targetTick != tick || command.type != WORLD_COMMAND_TYPE_TABLE)
                    continue;

                const auto found = tables.find(TableCommandVersion(command));
                EXPECT(found != tables.end());
                if (found != tables.end())
                    newTable = found->second;
            }

            EXPECT(reference.Advance(tick, commands, newTable));
            const auto summary = reference.Summary();
            EXPECT(summary.has_value());
            hashes.push_back({.tick = tick + 1, .hash = summary ? summary->stateHash : 0});
        }

        return hashes;
    }

    save::ReplayTable ToReplayTable(const script::LoadedReactionTable& loaded) {
        return {.version = loaded.tableVersion,
                .loadOrder = loaded.loadOrder,
                .modifiedWorld = loaded.modifiedWorld,
                .content = loaded.tableBytes};
    }

    // --- 記録 ---

    bool Record(const fs::path& packages, const fs::path& replayPath, std::vector<save::ReplayTickHash>& recorded) {
        const auto initial = script::LoadReactionTable({.packageRoot = packages});
        EXPECT(initial.has_value() && ChangeTable(packages / BASE_PACKAGE));
        const auto swapped = script::LoadReactionTable({.packageRoot = packages});
        EXPECT(swapped.has_value());
        if (!initial || !swapped) {
            std::printf("  表を読めない: %s\n", initial ? swapped.error().c_str() : initial.error().c_str());
            return false;
        }

        // --- オゾンを足した表(T-0242)。読んだらオゾンの無い中身に戻す(消す差し替えは swapped に戻す)---
        const fs::path speciesFile = packages / BASE_PACKAGE / "species.luau";
        const std::string speciesText = ReadText(speciesFile);
        EXPECT(ReplaceInFile(speciesFile, SPECIES_ANCHOR, std::string(OZONE_SPECIES) + std::string(SPECIES_ANCHOR)));
        const auto ozone = script::LoadReactionTable({.packageRoot = packages});
        std::ofstream(speciesFile, std::ios::binary) << speciesText;
        EXPECT(ozone.has_value());
        if (!ozone) {
            std::printf("  オゾンの表を読めない: %s\n", ozone.error().c_str());
            return false;
        }

        EXPECT(ozone->table.SpeciesId("ozone") != 0 && swapped->table.SpeciesId("ozone") == 0 &&
               ozone->table.SpeciesId("water_vapor") != swapped->table.SpeciesId("water_vapor"));
        EXPECT(BuildSpeciesRemap(swapped->table, ozone->table).has_value() &&
               BuildSpeciesRemap(ozone->table, swapped->table).has_value());

        EXPECT(swapped->tableVersion != initial->tableVersion && !initial->tableBytes.empty());
        EXPECT(swapped->table.speciesNames == initial->table.speciesNames &&
               swapped->table.rates != initial->table.rates);

        const std::vector<Command> commands = MakeCommands(swapped->tableVersion, &*ozone);
        const TableByVersion tables = {{swapped->tableVersion, &swapped->table}, {ozone->tableVersion, &ozone->table}};
        recorded = Run(initial->table, commands, tables);

        // オゾンを消す差し替えが結果を変えている(消さずに進めると、消した後のハッシュが違う)
        std::vector<Command> withoutRemove = commands;
        std::erase_if(withoutRemove, [](const Command& command) {
            return command.type == WORLD_COMMAND_TYPE_TABLE && command.targetTick == SPECIES_REMOVE_TICK;
        });
        const std::vector<save::ReplayTickHash> kept = Run(initial->table, withoutRemove, tables);
        EXPECT(kept[SPECIES_REMOVE_TICK - 1] == recorded[SPECIES_REMOVE_TICK - 1] && kept.back() != recorded.back());

        // 差し替えが結果を変えている(差し替えの印を除いて進めると、差し替えの後のハッシュが違う)
        std::vector<Command> withoutSwap = commands;
        std::erase_if(withoutSwap, [](const Command& command) { return command.type == WORLD_COMMAND_TYPE_TABLE; });
        const std::vector<save::ReplayTickHash> unswapped = Run(initial->table, withoutSwap, {});
        EXPECT(unswapped[SWAP_TICK - 1] == recorded[SWAP_TICK - 1] && unswapped.back() != recorded.back());
        std::printf("  表の中身 %zu バイト・%zu バイト。差し替えなし S(%llu) = %016llx\n", initial->tableBytes.size(),
                    swapped->tableBytes.size(), static_cast<unsigned long long>(unswapped.back().tick),
                    static_cast<unsigned long long>(unswapped.back().hash));

        save::ReplayRecorder recorder;
        recorder.SetSimulation(save::ReplaySimulation::GpuWorld);
        recorder.AddCommands(commands);
        for (const save::ReplayTickHash& entry : recorded)
            recorder.AddHash(entry.tick, entry.hash);

        // frame_loop の AttachReplayTables と同じ: 初期状態の表の版と、表の中身を版の昇順に
        save::ReplayFile replay = recorder.Build();
        replay.tableVersion = initial->tableVersion;
        replay.tables = {ToReplayTable(*initial), ToReplayTable(*swapped), ToReplayTable(*ozone)};
        rng::sort(replay.tables, {}, &save::ReplayTable::version);

        const auto written = save::WriteReplayFile(replayPath, replay);
        EXPECT(written.has_value());

        return written.has_value();
    }

    // --- 再生(パッケージのフォルダ無し)---

    void Replay(const fs::path& replayPath, const std::vector<save::ReplayTickHash>& recorded) {
        auto player = save::ReplayPlayer::Load(replayPath);
        EXPECT(player.has_value());
        if (!player)
            return;

        const save::ReplayFile& file = player->File();
        EXPECT(file.tables.size() == 3 && file.FindTable(file.tableVersion) != nullptr);
        EXPECT(file.simulation == save::ReplaySimulation::GpuWorld);

        std::vector<script::LoadedReactionTable> rebuilt;
        TableByVersion tables;
        for (const save::ReplayTable& stored : file.tables) {
            auto table = script::RebuildReactionTable(stored.content, stored.version);
            EXPECT(table.has_value());
            if (!table) {
                std::printf("  作り直せない: %s\n", table.error().c_str());
                return;
            }

            EXPECT(table->tableVersion == stored.version && table->tableBytes == stored.content);
            // 依存の標準パッケージ(棚)の後にゲーム本体(T-0498)
            EXPECT(!stored.loadOrder.empty() && stored.loadOrder.back() == BASE_PACKAGE && !stored.modifiedWorld);
            rebuilt.push_back(std::move(*table));
        }

        for (const script::LoadedReactionTable& table : rebuilt)
            tables.emplace(table.tableVersion, &table.table);

        // 再生ファイルのコマンドを ReplayPlayer から刻みに間に合うように取り出して進め、ハッシュを突き合わせる
        const BakedReactionTable& initial = *tables.at(file.tableVersion);
        std::vector<Command> commands;
        for (uint64_t tick = 0; tick < TOTAL_TICKS; ++tick) {
            const std::vector<Command> taken = player->TakeCommands(tick, 64);
            commands.insert(commands.end(), taken.begin(), taken.end());
        }

        const std::vector<save::ReplayTickHash> replayed = Run(initial, commands, tables);
        for (const save::ReplayTickHash& entry : replayed)
            player->CheckHash(entry.tick, entry.hash);

        std::printf("  再生: 一致 %llu / 不一致 %llu / 全部 %zu・S(%llu) = %016llx\n",
                    static_cast<unsigned long long>(player->Matches()),
                    static_cast<unsigned long long>(player->Mismatches()), player->HashCount(),
                    static_cast<unsigned long long>(replayed.back().tick),
                    static_cast<unsigned long long>(replayed.back().hash));
        EXPECT(player->Passed() && replayed == recorded);
    }

    // --- 壊れた中身・違う版は拒否する ---

    void TestRejects(const fs::path& replayPath) {
        const auto file = save::ReadReplayFile(replayPath);
        if (!file)
            return;

        const save::ReplayTable& stored = *file->FindTable(file->tableVersion);
        std::string broken = stored.content;
        broken[broken.size() / 2] = static_cast<char>(broken[broken.size() / 2] ^ 0x01);
        const auto brokenTable = script::RebuildReactionTable(broken, stored.version);
        EXPECT(!brokenTable.has_value());
        if (!brokenTable)
            std::printf("  壊れた中身 → %s\n", brokenTable.error().c_str());

        EXPECT(!script::RebuildReactionTable(stored.content, stored.version + 1).has_value());
        EXPECT(!script::RebuildReactionTable("", 0).has_value());
    }

}  // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / "bicameral_reaction_replay_table_test";
    const fs::path packages = root / "packages";
    const fs::path replayPath = root / "table.bcreplay";
    std::error_code ignored;
    fs::remove_all(root, ignored);
    fs::create_directories(packages, ignored);
    fs::copy(fs::path(BICAMERAL_DATA_PACKAGES_DIR) / BASE_PACKAGE, packages / BASE_PACKAGE, fs::copy_options::recursive,
             ignored);

    std::vector<save::ReplayTickHash> recorded;
    if (Record(packages, replayPath, recorded)) {
        // 元のパッケージのフォルダを消してから再生する
        fs::remove_all(packages, ignored);
        EXPECT(!fs::exists(packages) && !script::LoadReactionTable({.packageRoot = packages}).has_value());
        Replay(replayPath, recorded);
        TestRejects(replayPath);
    }

    fs::remove_all(root, ignored);
    std::printf("reaction_replay_table_test: %s\n", failureCount == 0 ? "OK" : "FAILED");

    return failureCount == 0 ? 0 : 1;
}
