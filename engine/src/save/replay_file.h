// replay_file.h — 再生ファイル(初期状態 + コマンドの列 + 刻みごとのハッシュ)の形と読み書き(T-0086、15 §2・06 §3)。
//
// 世界は「初期状態 + その刻みに当たるコマンド」だけで決まる(06 §1・D-205)ので、コマンドの列を持てば世界が再現できる。
// 刻みごとの状態のハッシュ S(t) は検査用(再生して同じハッシュ列になれば同じ世界。間引いてよい)。
//   書く: フレームのループ(--record)が、GPU のキューへ足したコマンドと、読み戻したハッシュを集めて終わりに書く。
//   読む: フレームのループ(--replay)が、コマンドを刻みに間に合うように GPU のキューへ足し、読み戻したハッシュを突き合わせる。
// 使い道はバグの再現・発見の共有(D-110)・デモの撮影(15 §2)。決定性は同じ機械・同じ入力まで(D-709)なので、機種間の比較には使わない。
// 版 3(T-1516・ADR-0584)から、記録した機械の指紋を持つ。指紋が今の機械と同じならハッシュのずれは不具合(失敗)、
// 違えばずれうる(失敗にせず最初にずれたティックを知らせる。ReplayPlayer::SetCurrentMachine)。
//
// ファイルの形(リトルエンディアン。形式の版を変えたら、古い版を読む変換とテストを足す。15 §1):
//   [0]  "BCRP"(4 バイト)   [4] 形式の版 u32   [8] 世界の種類 u32   [12] 表の数 u32(版 1 は予約で 0)
//   [16] 表の版 u64(初期状態の表)  [24] シード u64      [32] 初期状態の刻み u64
//   [40] 初期状態の差分のバイト数 u64   [48] コマンドの数 u64   [56] ハッシュの数 u64
//   [64] (版 3〜)機械のブロック 64 バイト: 世界の作り u32(ReplaySimulation)・フラグ u32(1 = 指紋あり・2 = ソフトウェアの GPU)・
//        ベンダー u32・デバイス u32・サブシステム u32・リビジョン u32・ドライバの版 u64・エンジンのビルド u64・シェーダーの版 u64・
//        アダプタ名のバイト数 u64・予約 u64(0)→ アダプタ名(UTF-8。8 バイトの境界まで 0 で埋める)。版 1・2 はこのブロックが無い
//   → 初期状態の差分(8 バイトの境界まで 0 で埋める)→ コマンド × 64 バイト(sim/command.h)→ ハッシュ × 16 バイト(刻み u64・値 u64)
//   → (版 2〜)表 × 表の数(T-0170・T-0193・ADR-0050): 見出し 32 バイト(表の版 u64・印 u32〔1 = 改造された世界〕・パッケージの数 u32・
//     中身のバイト数 u64・名前のバイト数 u64)→ 名前(パッケージごとに 長さ u32 + バイト)→ 中身(script::TableBytes)。名前と中身はそれぞれ 8 バイトの境界まで 0 で埋める。
// 表は、初期状態の表と、記録の中で差し替えた表(WORLD_COMMAND_TYPE_TABLE の版)の全部。版の昇順に 1 つずつ。
// 中身は「合わせた表」の正準なバイト列なので、元のパッケージのフォルダが無くても同じ表をベイクし直せる(版 = 中身のハッシュで確かめる。script 側)。
// 版 1(T-0086〜T-0139)のファイルは表が無い形として読む(表の数 0。再生は今のパッケージの表を使う)。
// 版 1・2 のファイルは世界の作りが Unknown・指紋なしとして読む(再生は起動の値の世界の作りで、ハッシュのずれは今まで通り失敗)。
// 読むときは大きさ・並び((targetTick, sequence) の昇順・ハッシュの刻みの昇順・表の版の昇順)を確かめ、合わなければ理由を返す。
// ここは CPU だけ(GPU も Luau も知らない。表の中身はバイト列のまま持つ)。
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/aliases.h"
#include "sim/command.h"

namespace bicameral::save {

    inline constexpr uint32_t REPLAY_FORMAT_VERSION = 3;         // 書く版(3: 世界の作りと機械の指紋。T-1516・ADR-0584)
    inline constexpr uint32_t REPLAY_OLDEST_FORMAT_VERSION = 1;  // 読める一番古い版(1: 表が無い。T-0086)

    // 世界の種類(どのシミュのコマンドと状態か)。ファイルには u32 で書く
    enum class ReplayWorld : uint8_t {
        // サンプルの世界(空気の中の木箱と積み木。T-0004〜。D-456)。初期状態は記録した表の世界の組み立て(sim::MakeProbeInitialWorld。
        // T-0398 から。それより前の記録の表には組み立てが無いので、初めの世界が空になり再生のハッシュが合わない)
        Sample = 1,
        // ブランクの世界(D-455・T-0371): セルは全部空・積み木なし。表は記録した表(パッケージ無しなら空の表)
        Blank = 2,
    };

    // どの世界の作り(シミュ)の記録か。世界の種類(中身。ReplayWorld)とは別の軸(--new-world)。版 3 から
    enum class ReplaySimulation : uint8_t {
        Unknown = 0,          // 版 1・2 のファイル(書いていない)。再生は起動の値(--new-world の有無)のまま
        Probe = 1,            // 仮の世界(64³。sim::ProbeWorld)
        GpuWorld = 2,         // 新しい世界(sim::GpuWorld。--new-world。R-7)
        GpuWorldObjects = 3,  // 新しい世界 + 物(--new-world-objects。T-1685・ADR-0659)
    };

    // 記録した機械の指紋(版 3〜。D-709: 決定性は同じ機械・同じ入力まで)。全部同じなら再生のハッシュのずれは不具合、
    // どれかが違えばずれうる。取り方は frame/replay_machine(GPU とファイルを読む。ここは値を持つだけ)
    struct ReplayMachine {
        // --- 取れたか ---
        bool known = false;     // 指紋を取れた(版 1・2 と、GPU の無い記録は false)
        bool software = false;  // ソフトウェアの GPU(WARP)

        // --- GPU とドライバ ---
        uint32_t vendorId = 0;
        uint32_t deviceId = 0;
        uint32_t subSysId = 0;
        uint32_t revision = 0;
        uint64_t driverVersion = 0;  // ドライバ(UMD)の版(16 ビット × 4)
        std::string adapterName;     // アダプタの名前(UTF-8。人が読む用)

        // --- エンジン ---
        uint64_t engineBuild = 0;    // 実行ファイルの中身のハッシュ
        uint64_t shaderVersion = 0;  // シェーダー(.cso)の中身のハッシュ

        friend bool operator==(const ReplayMachine&, const ReplayMachine&) = default;
    };

    inline constexpr size_t REPLAY_MAX_ADAPTER_NAME_BYTES = 256;

    // ログ用の 1 行(「NVIDIA ...(10de:2684 rev a1)ドライバ 32.0.15.6094 / ビルド xxxx / シェーダー yyyy」)
    [[nodiscard]] std::string DescribeMachine(const ReplayMachine& machine);

    // 指紋だけのバイト列(版 3 の機械のブロック + アダプタ名と同じ形。世界の作りの欄は 0)。実験室の記録(BLAB 版 7)が持つ(T-1533)
    [[nodiscard]] std::string SerializeReplayMachine(const ReplayMachine& machine);
    [[nodiscard]] std::expected<ReplayMachine, std::string> ParseReplayMachine(std::string_view bytes);

    struct ReplayTickHash {
        uint64_t tick = 0;  // 状態 S(tick)(刻み tick の始め)
        uint64_t hash = 0;

        friend bool operator==(const ReplayTickHash&, const ReplayTickHash&) = default;
    };

    // 記録の中で使った反応表(T-0170・T-0193・ADR-0050)。中身があれば、パッケージのフォルダが無くても同じ表で再生できる
    struct ReplayTable {
        uint64_t version = 0;                // 表の版(script::TableVersion = 中身のハッシュ)
        std::vector<std::string> loadOrder;  // 読んだパッケージ(読んだ順。人が読む・知らせる用)
        bool modifiedWorld = false;          // 「改造された世界」の印(ADR-0031 の 4)
        std::string content;                 // 合わせた表の中身(script::TableBytes。バイト列のまま)

        friend bool operator==(const ReplayTable&, const ReplayTable&) = default;
    };

    struct ReplayFile {
        // --- どの世界の、どの状態から始まるか ---
        ReplayWorld world = ReplayWorld::Sample;
        ReplaySimulation simulation = ReplaySimulation::Unknown;  // 版 3〜(版 1・2 は Unknown)
        uint64_t tableVersion = 0;            // 初期状態の反応表の版(script::TableVersion。版 1 のファイルは 0)
        uint64_t seed = 0;                    // 世界の生成のシード(D-312)
        uint64_t startTick = 0;               // 初期状態の刻み
        std::vector<std::byte> initialDelta;  // シードからの差分(05 §6)。仮の世界は空

        // --- 進め方と検査 ---
        std::vector<sim::Command> commands;      // (targetTick, sequence) の昇順
        std::vector<ReplayTickHash> tickHashes;  // 刻みの昇順

        // --- 表(版 2〜)---
        std::vector<ReplayTable> tables;  // 版の昇順。空でなければ tableVersion の表を含む(版 1 のファイルは空)

        // --- 記録した機械(版 3〜。版 1・2 は known = false)---
        ReplayMachine machine;

        friend bool operator==(const ReplayFile&, const ReplayFile&) = default;

        // 版 version の表(無ければ nullptr)
        [[nodiscard]] const ReplayTable* FindTable(uint64_t version) const;
    };

    // バイト列との変換(ファイルを介さないテスト用にも)
    [[nodiscard]] std::expected<std::vector<std::byte>, std::string> SerializeReplay(const ReplayFile& replay);
    [[nodiscard]] std::expected<ReplayFile, std::string> ParseReplay(std::span<const std::byte> bytes);

    [[nodiscard]] std::expected<void, std::string> WriteReplayFile(const fs::path& path, const ReplayFile& replay);
    [[nodiscard]] std::expected<ReplayFile, std::string> ReadReplayFile(const fs::path& path);

}  // namespace bicameral::save
