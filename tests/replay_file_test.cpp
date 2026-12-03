// replay_file_test.cpp — save/replay_file(再生ファイルの形。T-0086、15 §2)を CPU だけで確かめる。
// 書いて読むと同じものに戻ること、壊れたファイル(先頭・版・大きさ・並び)を理由つきで拒否することを見る。
// 版 2(T-0170・T-0193): 反応表の中身と読んだパッケージの一覧が往復すること・表の壊れ方を拒否すること・版 1 のファイルを表の無い形で読むこと。
// 版 3(T-1516・ADR-0584): 世界の作りと機械の指紋が往復すること・版 1・2 の形(機械のブロックが無い)を読むこと・
// 機械のブロックの壊れ方を拒否すること・再生で指紋が違えばハッシュのずれを失敗にせず知らせること(strict なら失敗)。
// 失敗すると失敗した条件と行を表示して 1 を返す(ctest が落ちる)。
// --forge-other-machine <入力> <出力>: 記録の指紋を別の機械にし、真ん中のハッシュを 1 つ変えて書く
// (窓の試験 window_newworld_play_other_machine が「止まらずにずれを知らせる」を確かめる材料。T-1516)。
#include "save/replay_file.h"
#include "save/replay_session.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string_view>
#include <vector>

#include "core/aliases.h"

namespace {

    using namespace bicameral;
    using save::ReplayFile;
    using sim::Command;

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("FAILED line %d: %s\n", line, text);
        ++failureCount;
    }

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

    Command MakeCommand(uint64_t targetTick, uint32_t sequence, uint32_t value) {
        Command command{.targetTick = targetTick, .sequence = sequence, .type = 1, .size = 8};
        command.payload[0] = value;
        command.payload[1] = value * 3;
        command.payload[11] = 0xDEADBEEFu;  // payload の最後まで残るか

        return command;
    }

    ReplayFile MakeReplay() {
        ReplayFile replay{.tableVersion = 0x0123456789ABCDEFull, .seed = 42, .startTick = 3};
        replay.initialDelta = {std::byte{1}, std::byte{2}, std::byte{3}};  // 8 の倍数でない(埋めの確認)
        replay.commands = {MakeCommand(3, 0, 10), MakeCommand(3, 1, 11), MakeCommand(9, 2, 12)};
        replay.tickHashes = {{.tick = 4, .hash = 0xAAu}, {.tick = 5, .hash = 0xBBu}, {.tick = 12, .hash = ~0ull}};

        return replay;
    }

    // 表を 2 つ持つ記録(初期状態の表 + 差し替えた表。版の昇順)
    ReplayFile MakeReplayWithTables() {
        ReplayFile replay = MakeReplay();
        replay.tables = {{.version = replay.tableVersion,
                          .loadOrder = {"combustion_test", "mod-a"},
                          .modifiedWorld = true,
                          .content = "13-bytes-here"},
                         {.version = 0xFEDC000000000000ull, .content = "x"}};

        return replay;
    }

    constexpr size_t MACHINE_SECTION = 64;  // 版 3 の機械のブロック(アダプタ名が空の時)

    // 版 3 のバイト列を版 1・2 の形にする(見出しの後ろの機械のブロックとアダプタ名を外し、版を書き換える)
    std::vector<std::byte> ToOldVersion(std::vector<std::byte> bytes, uint32_t version) {
        uint64_t nameBytes = 0;
        std::memcpy(&nameBytes, bytes.data() + 64 + 48, 8);
        const size_t section = MACHINE_SECTION + static_cast<size_t>((nameBytes + 7) / 8 * 8);
        bytes.erase(bytes.begin() + 64, bytes.begin() + 64 + static_cast<ptrdiff_t>(section));
        std::memcpy(bytes.data() + 4, &version, 4);

        return bytes;
    }

    save::ReplayMachine MakeMachine(uint32_t deviceId) {
        return save::ReplayMachine{.known = true,
                                   .vendorId = 0x10DE,
                                   .deviceId = deviceId,
                                   .subSysId = 0x12345678,
                                   .revision = 0xA1,
                                   .driverVersion = 0x0020'0000'3B06'17D6ull,
                                   .adapterName = "Test GPU 名前",  // 8 の倍数でない(埋めの確認)
                                   .engineBuild = 0x1111222233334444ull,
                                   .shaderVersion = 0x5555666677778888ull};
    }

    // --- 往復 ---

    void TestRoundTrip() {
        const ReplayFile replay = MakeReplay();
        const auto bytes = save::SerializeReplay(replay);
        EXPECT(bytes.has_value());
        if (!bytes)
            return;

        EXPECT(bytes->size() == 64 + MACHINE_SECTION + 8 + 3 * 64 + 3 * 16);
        const auto parsed = save::ParseReplay(*bytes);
        EXPECT(parsed.has_value() && *parsed == replay);

        // 空(コマンドもハッシュも無い)も往復する
        const ReplayFile empty;
        const auto emptyBytes = save::SerializeReplay(empty);
        EXPECT(emptyBytes.has_value() && emptyBytes->size() == 64 + MACHINE_SECTION);
        if (emptyBytes)
            EXPECT(save::ParseReplay(*emptyBytes) == empty);
    }

    void TestTablesRoundTrip() {
        const ReplayFile replay = MakeReplayWithTables();
        const auto bytes = save::SerializeReplay(replay);
        EXPECT(bytes.has_value());
        if (!bytes)
            return;

        // 表 1: 見出し 32 + 名前 (4 + 15) + (4 + 5) = 28 → 32 + 中身 13 → 16。表 2: 見出し 32 + 名前 0 + 中身 1 → 8
        EXPECT(bytes->size() == 64 + MACHINE_SECTION + 8 + 3 * 64 + 3 * 16 + (32 + 32 + 16) + (32 + 8));
        const auto parsed = save::ParseReplay(*bytes);
        EXPECT(parsed.has_value() && *parsed == replay);
        if (!parsed)
            return;

        EXPECT(parsed->FindTable(replay.tableVersion) != nullptr &&
               parsed->FindTable(replay.tableVersion)->modifiedWorld);
        EXPECT(parsed->FindTable(0xFEDC000000000000ull) != nullptr && parsed->FindTable(1) == nullptr);
    }

    void TestFile() {
        const fs::path path = fs::temp_directory_path() / "bicameral_replay_file_test.bcreplay";
        const ReplayFile replay = MakeReplay();
        EXPECT(save::WriteReplayFile(path, replay).has_value());
        const auto read = save::ReadReplayFile(path);
        EXPECT(read.has_value() && *read == replay);
        std::error_code ignored;
        fs::remove(path, ignored);
        EXPECT(!save::ReadReplayFile(path).has_value());  // 無いファイル
    }

    // --- 拒否 ---

    void TestRejectsBrokenBytes() {
        const auto bytes = save::SerializeReplay(MakeReplay());
        if (!bytes)
            return;

        std::vector<std::byte> badMagic = *bytes;
        badMagic[0] = std::byte{'X'};
        EXPECT(!save::ParseReplay(badMagic).has_value());

        std::vector<std::byte> badVersion = *bytes;
        const uint32_t futureVersion = save::REPLAY_FORMAT_VERSION + 1;
        std::memcpy(badVersion.data() + 4, &futureVersion, 4);
        EXPECT(!save::ParseReplay(badVersion).has_value());

        std::vector<std::byte> truncated = *bytes;
        truncated.pop_back();
        EXPECT(!save::ParseReplay(truncated).has_value());
        EXPECT(!save::ParseReplay(std::span(*bytes).first(10)).has_value());

        std::vector<std::byte> hugeCount = *bytes;
        const uint64_t huge = ~0ull;
        std::memcpy(hugeCount.data() + 48, &huge, 8);  // コマンドの数
        EXPECT(!save::ParseReplay(hugeCount).has_value());
    }

    // 表の壊れ方: 途中で切れる・余りがある・見出しの数が大きすぎる
    void TestRejectsBrokenTables() {
        const auto bytes = save::SerializeReplay(MakeReplayWithTables());
        if (!bytes)
            return;

        std::vector<std::byte> truncated = *bytes;
        truncated.resize(truncated.size() - 8);
        EXPECT(!save::ParseReplay(truncated).has_value());

        std::vector<std::byte> trailing = *bytes;
        trailing.resize(trailing.size() + 8, std::byte{0});
        EXPECT(!save::ParseReplay(trailing).has_value());

        std::vector<std::byte> hugeTables = *bytes;
        const uint32_t huge = ~0u;
        std::memcpy(hugeTables.data() + 12, &huge, 4);  // 表の数
        EXPECT(!save::ParseReplay(hugeTables).has_value());

        std::vector<std::byte> hugeContent = *bytes;
        const uint64_t hugeBytes = ~0ull;
        std::memcpy(hugeContent.data() + 64 + MACHINE_SECTION + 8 + 3 * 64 + 3 * 16 + 16, &hugeBytes,
                    8);  // 表 1 の中身のバイト数
        EXPECT(!save::ParseReplay(hugeContent).has_value());

        ReplayFile outOfOrder = MakeReplayWithTables();
        std::swap(outOfOrder.tables[0], outOfOrder.tables[1]);
        EXPECT(!save::SerializeReplay(outOfOrder).has_value());

        ReplayFile noInitial = MakeReplayWithTables();
        noInitial.tables.erase(noInitial.tables.begin());  // 初期状態の表が無い
        EXPECT(!save::SerializeReplay(noInitial).has_value());

        ReplayFile emptyContent = MakeReplayWithTables();
        emptyContent.tables[1].content.clear();
        EXPECT(!save::SerializeReplay(emptyContent).has_value());
    }

    // 古い形式(版 1。T-0086〜T-0139): 見出しの [12] が予約(0)で表が無い。表の無い形として読む(15 §1 の変換)
    void TestReadsVersion1() {
        const ReplayFile replay = MakeReplay();
        auto bytes = save::SerializeReplay(replay);
        if (!bytes)
            return;

        bytes = ToOldVersion(std::move(*bytes), 1);
        const auto parsed = save::ParseReplay(*bytes);
        EXPECT(parsed.has_value() && *parsed == replay && parsed->tables.empty());

        // 版 1 の予約の欄が 0 でない・版 0 は読まない
        std::vector<std::byte> reserved = *bytes;
        const uint32_t one = 1;
        std::memcpy(reserved.data() + 12, &one, 4);
        EXPECT(!save::ParseReplay(reserved).has_value());

        std::vector<std::byte> version0 = *bytes;
        const uint32_t zero = 0;
        std::memcpy(version0.data() + 4, &zero, 4);
        EXPECT(!save::ParseReplay(version0).has_value());
    }

    // 版 2(T-0170〜T-1515): 機械のブロックが無い。世界の作りは Unknown・指紋なしとして読む
    void TestReadsVersion2() {
        const ReplayFile replay = MakeReplayWithTables();
        const auto bytes = save::SerializeReplay(replay);
        if (!bytes)
            return;

        const auto parsed = save::ParseReplay(ToOldVersion(*bytes, 2));
        EXPECT(parsed.has_value() && *parsed == replay);
        EXPECT(parsed.has_value() && parsed->simulation == save::ReplaySimulation::Unknown && !parsed->machine.known);
    }

    // 版 3: 世界の作りと機械の指紋が往復する(アダプタ名は 8 バイトの境界まで埋める)
    void TestMachineRoundTrip() {
        ReplayFile replay = MakeReplayWithTables();
        replay.simulation = save::ReplaySimulation::GpuWorld;
        replay.machine = MakeMachine(0x2684);
        replay.machine.software = true;
        const auto bytes = save::SerializeReplay(replay);
        EXPECT(bytes.has_value());
        if (!bytes)
            return;

        const size_t nameBytes = replay.machine.adapterName.size();
        EXPECT(bytes->size() ==
               64 + MACHINE_SECTION + (nameBytes + 7) / 8 * 8 + 8 + 3 * 64 + 3 * 16 + (32 + 32 + 16) + (32 + 8));
        const auto parsed = save::ParseReplay(*bytes);
        EXPECT(parsed.has_value() && *parsed == replay);

        // 版 3 を版 2 の形にすると、世界の作りと指紋だけが落ちる
        const auto old = save::ParseReplay(ToOldVersion(*bytes, 2));
        EXPECT(old.has_value() && old->simulation == save::ReplaySimulation::Unknown && !old->machine.known &&
               old->tables == replay.tables && old->tickHashes == replay.tickHashes);
    }

    // 機械のブロックの壊れ方: 知らない世界の作り・知らないフラグ・予約が 0 でない・アダプタ名が長すぎる・途中で切れる
    void TestRejectsBrokenMachine() {
        ReplayFile replay = MakeReplay();
        replay.machine = MakeMachine(1);
        const auto bytes = save::SerializeReplay(replay);
        if (!bytes)
            return;

        auto patched = [&](size_t offset, uint64_t value, size_t size) {
            std::vector<std::byte> copy = *bytes;
            std::memcpy(copy.data() + offset, &value, size);

            return copy;
        };

        EXPECT(!save::ParseReplay(patched(64, 3, 4)).has_value());         // 世界の作り
        EXPECT(!save::ParseReplay(patched(68, 4, 4)).has_value());         // フラグ
        EXPECT(!save::ParseReplay(patched(64 + 56, 1, 8)).has_value());    // 予約
        EXPECT(!save::ParseReplay(patched(64 + 48, 257, 8)).has_value());  // アダプタ名の長さ
        EXPECT(!save::ParseReplay(patched(64 + 48, ~0ull, 8)).has_value());
        EXPECT(!save::ParseReplay(std::span(*bytes).first(64 + 40)).has_value());

        ReplayFile longName = MakeReplay();
        longName.machine.adapterName.assign(save::REPLAY_MAX_ADAPTER_NAME_BYTES + 1, 'x');
        EXPECT(!save::SerializeReplay(longName).has_value());

        ReplayFile badSimulation = MakeReplay();
        badSimulation.simulation = static_cast<save::ReplaySimulation>(7);
        EXPECT(!save::SerializeReplay(badSimulation).has_value());
    }

    void TestRejectsBadOrder() {
        ReplayFile commandsOutOfOrder = MakeReplay();
        std::swap(commandsOutOfOrder.commands[0], commandsOutOfOrder.commands[2]);
        EXPECT(!save::SerializeReplay(commandsOutOfOrder).has_value());

        ReplayFile sameKey = MakeReplay();
        sameKey.commands[1].sequence = sameKey.commands[0].sequence;  // 同じ (刻み, 番号) は並びが決まらない
        EXPECT(!save::SerializeReplay(sameKey).has_value());

        ReplayFile beforeStart = MakeReplay();
        beforeStart.commands[0].targetTick = beforeStart.startTick - 1;
        EXPECT(!save::SerializeReplay(beforeStart).has_value());

        ReplayFile hashesOutOfOrder = MakeReplay();
        hashesOutOfOrder.tickHashes[1].tick = hashesOutOfOrder.tickHashes[0].tick;
        EXPECT(!save::SerializeReplay(hashesOutOfOrder).has_value());
    }

}  // namespace

namespace {

    // 記録中の巻き戻し(T-0143)・筆の元に戻す(T-0278・ADR-0101): 戻した刻みから先のコマンドとハッシュを捨て、流し直した分で
    // 書き直すと、元に戻した運び(足し直さなかったコマンド)は記録に残らない
    void TestRecorderRewind() {
        auto command = [](uint64_t tick, uint32_t sequence) {
            return sim::Command{.targetTick = tick, .sequence = sequence, .type = 1, .size = 0};
        };

        save::ReplayRecorder recorder;
        const std::vector<sim::Command> first = {command(2, 0), command(5, 1), command(5, 2), command(7, 3)};
        recorder.AddCommands(first);
        for (uint64_t tick = 1; tick <= 9; ++tick)
            recorder.AddHash(tick, tick * 100);

        recorder.Rewind(4);  // S(4) の保存点へ。番号 1・2 の運びを元に戻した
        const std::vector<sim::Command> again = {command(7, 3)};
        recorder.AddCommands(again);
        for (uint64_t tick = 5; tick <= 9; ++tick)
            recorder.AddHash(tick, tick * 1000);

        const save::ReplayFile replay = recorder.Build();
        EXPECT(replay.commands.size() == 2 && replay.commands[0].sequence == 0 && replay.commands[1].sequence == 3);
        EXPECT(replay.tickHashes.size() == 9);
        EXPECT(replay.tickHashes[3].tick == 4 && replay.tickHashes[3].hash == 400);   // 戻した刻みの状態は残す
        EXPECT(replay.tickHashes[4].tick == 5 && replay.tickHashes[4].hash == 5000);  // 先は書き直した
        EXPECT(replay.tickHashes[8].tick == 9 && replay.tickHashes[8].hash == 9000);
    }

    // 再生のずれの扱い(D-709・T-1516): 記録 S(1)〜S(4)。S(2)・S(3) がずれた再生を、今の機械の指紋を変えて流す
    struct DriftRun {
        bool passed = false;
        bool drifted = false;
        uint64_t driftTick = 0;
        uint64_t driftedHashes = 0;
        uint64_t mismatches = 0;
    };

    DriftRun RunDrift(const save::ReplayMachine& recorded, const save::ReplayMachine& current, bool strict) {
        ReplayFile replay{.tickHashes = {{.tick = 1, .hash = 10},
                                         {.tick = 2, .hash = 20},
                                         {.tick = 3, .hash = 30},
                                         {.tick = 4, .hash = 40}},
                          .machine = recorded};
        save::ReplayPlayer player(std::move(replay));
        player.SetCurrentMachine(current, strict);
        player.CheckHash(1, 10);
        player.CheckHash(2, 21);
        player.CheckHash(3, 31);
        player.CheckHash(4, 40);

        return {.passed = player.Passed(),
                .drifted = player.Drifted(),
                .driftTick = player.DriftTick(),
                .driftedHashes = player.DriftedHashes(),
                .mismatches = player.Mismatches()};
    }

    void TestPlayerDrift() {
        const save::ReplayMachine recorded = MakeMachine(1);
        const save::ReplayMachine other = MakeMachine(2);

        // 同じ機械: ずれは今まで通り失敗(不具合)
        const DriftRun same = RunDrift(recorded, recorded, false);
        EXPECT(!same.passed && !same.drifted && same.mismatches == 2);

        // 指紋が違う: 止めずに、最初にずれたティック(2)を知らせて数える。失敗にしない
        const DriftRun differ = RunDrift(recorded, other, false);
        EXPECT(differ.passed && differ.drifted && differ.driftTick == 2 && differ.driftedHashes == 2 &&
               differ.mismatches == 0);

        // --replay-strict: 指紋が違っても失敗
        const DriftRun strict = RunDrift(recorded, other, true);
        EXPECT(!strict.passed && !strict.drifted && strict.mismatches == 2);

        // 指紋の無い記録(版 1・2): 今まで通り失敗
        const DriftRun unknown = RunDrift(save::ReplayMachine{}, other, false);
        EXPECT(!unknown.passed && !unknown.drifted && unknown.mismatches == 2);

        // 今の機械の指紋が取れない(known = false)のも「違う機械」
        const DriftRun noCurrent = RunDrift(recorded, save::ReplayMachine{}, false);
        EXPECT(noCurrent.passed && noCurrent.drifted);
    }

    // --forge-other-machine: 記録の指紋を別の機械にし、真ん中のハッシュを 1 つ変える(窓の試験の材料)
    int ForgeOtherMachine(const fs::path& input, const fs::path& output) {
        auto replay = save::ReadReplayFile(input);
        if (!replay || replay->tickHashes.empty()) {
            std::printf("FAILED: 記録を読めない・ハッシュが無い: %s\n", replay ? "" : replay.error().c_str());
            return 1;
        }

        replay->machine.known = true;
        replay->machine.deviceId ^= 0xFFFFu;
        replay->machine.adapterName = "forged other machine";
        replay->tickHashes[replay->tickHashes.size() / 2].hash ^= 1;
        if (const auto written = save::WriteReplayFile(output, *replay); !written) {
            std::printf("FAILED: %s\n", written.error().c_str());
            return 1;
        }

        std::printf("replay_file_test: 別の機械の記録を書いた(ずれる S(%llu))\n",
                    static_cast<unsigned long long>(replay->tickHashes[replay->tickHashes.size() / 2].tick));

        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::string_view(argv[1]) == "--forge-other-machine")
        return ForgeOtherMachine(argv[2], argv[3]);

    TestRecorderRewind();
    TestRoundTrip();
    TestTablesRoundTrip();
    TestFile();
    TestRejectsBrokenBytes();
    TestRejectsBrokenTables();
    TestReadsVersion1();
    TestReadsVersion2();
    TestMachineRoundTrip();
    TestRejectsBrokenMachine();
    TestRejectsBadOrder();
    TestPlayerDrift();
    std::printf("replay_file_test: %s\n", failureCount == 0 ? "OK" : "FAILED");

    return failureCount == 0 ? 0 : 1;
}
