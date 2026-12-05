// auto_reload.h — 窓での人がいないホットリロードの確認(--auto-reload。T-0195・14・ADR-0047)。
//
// データの流れ(フレームのループが毎フレーム、ホットリロードの Poll の後に Update を呼ぶ):
//   世界が刻み START_TICK に着いた → パッケージの写しの reactions.luau を壊す(Luau の構文の誤り)
//   → TableHotReload が読み直しに失敗した(古い表のまま。差し替えが起きていない)のを見て、速度を書き換えた正しい中身にする
//   → 差し替わった(AppliedCount)のを見て、そこから RUN_TICKS_AFTER_SWAP 刻み流す
//   → 物質を足す(species.luau にオゾンを足す。後ろの物質の ID がずれる)→ 差し替わってオゾンが表にあるのを見て流す
//   → 物質を消す(オゾンの無い中身に戻す)→ 差し替わってオゾンが無くなったのを見て流す(T-0242・ADR-0065)
//   → 元の中身に戻して終える(Done)。
//   withEnvironment(--auto-reload-environment。T-0444): 速度を直す時に環境(combustion_test/environment.luau)の重力も月の値にする
//   (差し替えの刻みから物理の重力が替わる)。終える時に元の中身に戻す。
// 記録(--record)と一緒に使い、記録の再生(--replay。表の中身は再生ファイルにある。T-0193)でハッシュ列が一致するかを
// 別の起動で確かめる(ctest window_hot_reload_*)。書き換えるのは --packages で渡した写しだけ(ゲーム本体のデータは書かない)。
#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <vector>

#include "core/aliases.h"
#include "frame/table_hot_reload.h"

namespace bicameral::frame {

    // 試験のパッケージの 1 ファイルの書き換え(元の中身と書き換えた中身)
    struct PackageEdit {
        fs::path file;
        std::string original;
        std::string edited;
    };

    // サンプルのパッケージに物質(オゾン。水蒸気・木などの ID がずれる)と環境の値(月の重力)を足し、木(セルロース)の比熱を
    // 少し上げる書き換え(--auto-play-table。T-0548。比熱は重力の効かない新しい世界でも結果が変わるように足した。T-1611)。
    // --auto-reload の --species-remap・--auto-reload-environment と同じ所を書き換える。読めない・書き換える所が無ければ error
    [[nodiscard]] std::expected<std::vector<PackageEdit>, std::string> MakeSpeciesAndGravityEdit(
        const fs::path& packageRoot);

    // edited なら書き換えた中身を、でなければ元の中身を書く(書けなければ error)
    [[nodiscard]] std::expected<void, std::string> WritePackageEdits(const std::vector<PackageEdit>& edits,
                                                                     bool edited);

    class AutoReload {
    public:
        // packageRoot の中の試験のパッケージ(combustion_test/reactions.luau)を書き換える準備。読めない・書き換える所が無ければ error
        // withSpecies: 速度の書き換えの後に物質を足す・消す段も(--species-remap。T-0242)
        [[nodiscard]] static std::expected<AutoReload, std::string> Create(const fs::path& packageRoot,
                                                                           bool withSpecies = false,
                                                                           bool withEnvironment = false);

        // 毎フレーム。tick は世界の次に投げる刻み
        void Update(uint64_t tick, const TableHotReload& tables);

        [[nodiscard]] bool Done() const { return m_stage == Stage::Done; }
        [[nodiscard]] bool Failed() const { return m_stage == Stage::Failed; }
        [[nodiscard]] const std::string& Failure() const { return m_failure; }

    private:
        enum class Stage : uint8_t {
            Start,
            Broken,
            Edited,
            Swapped,
            SpeciesAdded,
            AddApplied,
            SpeciesRemoved,
            RemoveApplied,
            Done,
            Failed
        };

        AutoReload(fs::path file, std::string original, std::string edited, fs::path speciesFile,
                   std::string speciesOriginal, std::string speciesAdded)
            : m_file(std::move(file)),
              m_original(std::move(original)),
              m_edited(std::move(edited)),
              m_speciesFile(std::move(speciesFile)),
              m_speciesOriginal(std::move(speciesOriginal)),
              m_speciesAdded(std::move(speciesAdded)) {}

        void Write(const std::string& text) { WriteFile(m_file, text); }
        void WriteEnvironment(bool edited);
        void WriteFile(const fs::path& file, const std::string& text);
        void UpdateSpecies(uint64_t tick, const TableHotReload& tables);
        [[nodiscard]] bool WaitApplied(uint64_t tick, const TableHotReload& tables, uint32_t count, bool hasOzone);
        void Fail(std::string why);

        fs::path m_file;
        std::string m_original;  // 元の中身(終える時に戻す)
        std::string m_edited;    // 速度を書き換えた中身
        fs::path m_speciesFile;  // 物質を足す・消す所(combustion_test/species.luau。T-0242)
        std::string m_speciesOriginal;
        std::string m_speciesAdded;  // オゾンを足した中身(空 = 物質を足す・消す段をしない)
        fs::path m_environmentFile;  // 重力を替える所(combustion_test/environment.luau。T-0444)
        std::string m_environmentOriginal;
        std::string m_environmentEdited;  // 重力を月にした中身(空 = 環境は替えない)
        Stage m_stage = Stage::Start;
        uint64_t m_swapTick = 0;  // 差し替わったのを見た刻み
        std::string m_failure;
    };

}  // namespace bicameral::frame
