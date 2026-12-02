// species_look.h — 物質の見え方(パッケージの species の欄 look。T-1451・物差し D-703 の ①・D-702)。
// 描画と表の網羅の検査(② 見え方の欄。tests/cell_rows_table.h → 本物の道は T-1450)が同じ値を読むように、形を 1 か所に置く。
//
// データの流れ: パッケージの species.<名前>.look(読み手 script/reaction_package)→ SpeciesDefinition::look
//   → ベイク(sim::BakeSpeciesLook。光の値 BakeSpeciesLight と合わせる)→ BakedReactionTable::speciesLook(添字 = 物質 ID)
//   → 描画(16 B のまま GPU へ写せる並び。描画の作り替えは R 列)と網羅の検査 ②。
//
// 光の値(23 §2.2・ADR-0395)との分け方(23 §2.2「一つの値は一つの意味」・D-621「色合いは描画だけ」):
//   明るさ・透け = 光の値(短い帯の吸い込み・照り返し・屈折)。法則と描画が同じ値を読む。look には書かない(二重に持たない)。
//   色合い・光り・何で見えるか = look。描画だけが読む(法則の光源ではない。D-628)。赤熱は温度と吸い込みから出るので書かない。
// 浮動小数点は使わない(engine/src/sim)。
#pragma once

#include <cstdint>
#include <optional>

namespace bicameral::sim {

    // それ自体では見えない物質(透明な気体など)が何で見えるか。描画への要求で、決まりは描画が持つ(名前は仮)
    enum class SeenBy : uint8_t {
        Itself = 0,    // それ自体が見える(光の値か光り)。書かない時
        Flame = 1,     // 燃える(入る物か相手になる行が進む)所で炎として見える(D-723)
        HeatHaze = 2,  // 周りとの温度の差で陽炎として見える
        Reaction = 3,  // 行で出来る、それ自体が見える物で見える(湯気 → 水 など)
    };

    // 色合いを書かない時の値(灰色 = 色合い無し)
    inline constexpr uint32_t LOOK_NEUTRAL_TINT_RGB = 0x808080;

    // SpeciesLook::flags
    inline constexpr uint32_t LOOK_FLAG_WRITTEN = 1u << 0;       // パッケージに look を書いた(作り手が見え方を決めた)
    inline constexpr uint32_t LOOK_FLAG_SELF_VISIBLE = 1u << 1;  // それ自体が見える(短い帯を吸う・曲げる・光る)

    // パッケージに書いた値(species.<名前>.look。どの欄も省ける)
    struct SpeciesLookDefinition {
        // 色合い(sRGB の 0xRRGGBB)。明るさは使わない(暗さ・白さは光の値の照り返しと吸い込みが決める)。黒は書けない
        std::optional<uint32_t> tintRgb;
        // 温度によらず自分で光る明るさ(cd/m²。セルがこの物質で満ちた時。描画だけの光で、法則の光源ではない。D-628)
        uint32_t glowCdPerM2 = 0;
        SeenBy seenBy = SeenBy::Itself;

        [[nodiscard]] bool operator==(const SpeciesLookDefinition&) const = default;
    };

    // ベイクした見え方(16 B。添字 = 物質 ID。ID 0 と look を書かない物質は flags = 0)
    struct SpeciesLook {
        uint32_t tintRgb = LOOK_NEUTRAL_TINT_RGB;
        uint32_t glowCdPerM2 = 0;
        uint32_t seenBy = 0;  // SeenBy
        uint32_t flags = 0;   // LOOK_FLAG_*

        [[nodiscard]] bool Written() const { return (flags & LOOK_FLAG_WRITTEN) != 0; }
        [[nodiscard]] bool SelfVisible() const { return (flags & LOOK_FLAG_SELF_VISIBLE) != 0; }
        [[nodiscard]] SeenBy Seen() const { return static_cast<SeenBy>(seenBy); }
    };

    static_assert(sizeof(SpeciesLook) == 16, "描画がそのまま写せる並び(4 × u32)");

}  // namespace bicameral::sim
