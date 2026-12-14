// gpu_world_pages.h — 新しい世界(GpuWorld)の真実の置き場を 48 B のページへ移す段 2(T-1652・ADR-0648・design-gpuworld-pages §1.2・§3.1・§4):
// 初めの世界(木の MultiresNest = MakeGpuWorldNest。lab_fill か world_cells の組み立て)から、ページの道の像を CPU で作る。
//
// データの流れ: 木の箱のレベル 0 のセル(LabBoxCell。µmol の RxCell)→ 入口の直し(物質の量 µmol → 体積の単位 u16・温度 mK → 1/16 K)
//   → ページ(8³)ごとに面 A〜E の 48 B(cell_planes.hlsli)。ページの全部のセルが同じなら一様の値のスロット(同じ値は 1 つを共有)、
//   違えばページのプールのスロット(表の番号の順に 0 から)→ レベルごとのページの表(cell_page_table.hlsli。レベル 1 以上は覆われた)
//   + 器の見出し(使うスロットに CP_FLAG_IN_USE。p' の基準 CP_SIDE_GAS_PRESSURE_BASE は 0)。
// GpuWorld は Pages の道(GpuWorldTruth::Pages)の時にこの像を最初のフレームで GPU へ写し、状態の置き場(StateSpans)に入れる。
// 段 2 では刻む段はまだページを読まない・書かない(真実は木のまま。段 3 以降で入口・出口・法則を足す)。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/cell_page_table.hlsli"
#include "sim/cell_page_store.h"
#include "sim/command.h"
#include "sim/lab_box.h"
#include "sim/multires_nest.h"
#include "sim/reaction_table.h"

namespace bicameral::sim {

    // 真実の置き場(段 1〜7 は既定 Tree = 木の RxCell。段 8 で既定を Pages へ替えて木の道を外す。ADR-0643)
    enum class GpuWorldTruth : uint8_t {
        Tree,   // 木(GpuMultires の RxCell)だけ
        Pages,  // 木に加えて 48 B のページの表・プール・一様の値を持つ(段 2: 置き場だけ。刻みはまだ木)
    };

    // 量の 1.0(セルいっぱい。ADR-0548 の 3)
    inline constexpr uint64_t CELL_UNITS_FULL = 60000;
    // 気体を体積の単位へ直す基準のモル体積の既定(mm³/mol。298.15 K・101325 Pa の理想気体 = 24.465 L/mol)。
    // 世界が基準の大気(table.atmosphere)を持てば、その一番低い点の温度と地面の圧力から出す(GasReferenceMolarVolume。T-1653)。
    // 持たない世界(ブランク)だけがこの物理の既定を使う(世界の中身ではなく SI の標準の状態)
    inline constexpr uint64_t GAS_REFERENCE_MOLAR_VOLUME_MM3 = 24465000;

    // 気体を体積の単位へ直す基準のモル体積(mm³/mol)= R × T ÷ P(世界の基準の大気の一番低い点の温度・地面の圧力。無ければ既定)
    [[nodiscard]] uint64_t GasReferenceMolarVolume(const BakedReactionTable& table);

    // 物質 species の µmol を、レベル level(セルの辺 = cellSizeMm × 2^level)のセルの体積の単位(レベル 0 のセルの体積の 1/60000 × 8^level)へ
    // 直す(切り捨て。切り捨てた分は捨てる = 入口は保存の外)。気体は基準のモル体積・ほかは表の speciesMolarVolume。
    // 密度を書いていない凝縮相(モル体積 0)は無し(ベイクの誤り = 新しい世界に置けない)。u16 を超える値もそのまま返す(呼ぶ側が止める)
    [[nodiscard]] std::optional<uint64_t> CellUnitsFromMicromoles(const BakedReactionTable& table, uint32_t species,
                                                                  uint64_t micromoles, uint32_t level,
                                                                  uint32_t cellSizeMm);

    // --- Q241(要約の ledger と置くコマンドの量の単位)の仮 = 体積(ユーザー未確認。T-1653・ADR-0654)---
    // 量の単位を変える所はこの 1 か所: 置くコマンドの量(µmol/m³)を、レベル 0 のセル(辺 cellSizeMm)あたりの体積の単位へ直す
    // (切り捨て・u16 で止める。密度の無い凝縮相は無し)。ledger(要約の液体・押す物質)はこの単位の和(shaders/sim/gpu_world_pages.hlsl)。
    // Q241 が µmol になったら: ここで直さず µmol のまま渡し、ledger は物質ごとにモル体積で µmol へ戻す形に替える(チケット T-1653)
    [[nodiscard]] std::optional<uint32_t> GpuWorldPlaceUnits(const BakedReactionTable& table, uint32_t species,
                                                             uint64_t micromolesPerCubicMeter, uint32_t cellSizeMm);

    // 標準の表などの密度の数え(段 2 の残り = design-gpuworld-pages §8): 密度を書いていない凝縮相(液体・固体でモル体積 0)の名前
    [[nodiscard]] std::vector<std::string> SpeciesWithoutDensity(const BakedReactionTable& table);

    // Pages の道の物質の印(common/cell_page_edit.hlsli の CPE_MASK_*: 液体・押す物質・固い物。ID u8 = 256 種)
    [[nodiscard]] std::vector<uint32_t> MakePageSpeciesMasks(const BakedReactionTable& table);

    // Pages の道の物質の熱の表(common/cell_page_conduct.hlsli の CPC_HEAT_*: 物質 ID ごとに伝導率 mW/(m·K)・
    // レベル 0 のセル(辺 cellSizeMm)の体積の 1 単位あたりの熱容量 µJ/K = モル比熱 × 1 単位の体積 ÷ モル体積。気体は基準のモル体積。
    // 密度の無い凝縮相は熱容量 0。T-1654・ADR-0655)
    [[nodiscard]] std::vector<uint32_t> MakePageHeatWords(const BakedReactionTable& table, uint32_t cellSizeMm);

    // 温度 mK → 面 C の温度 u16(1/16 K。切り捨て・0〜65535 で止める)
    [[nodiscard]] uint32_t CellTemperatureFromMilliKelvin(int64_t milliKelvin);

    // 入口の直しで落とした・止めたものの数(セルの数。段 2 の「密度の無い物質を数える」= design-gpuworld-pages §8)
    struct GpuWorldPagesStats {
        uint32_t missingDensity = 0;   // 密度を書いていない凝縮相が入っていたセル(その物質は置かない)
        uint32_t idTooLarge = 0;       // 物質 ID が u8 に入らないセル(その物質は置かない)
        uint32_t tooManySpecies = 0;   // 9 種以上が入っていたセル(量の少ない方を落とす。D-713)
        uint32_t truncatedToZero = 0;  // 直すと 0 単位になった物質があったセル
        uint32_t clamped = 0;          // u16 を超えて 65535 で止めたセル
    };

    // ページの道の像(CPU。GPU の置き場とビット単位で同じ並び)
    struct GpuWorldPagesImage {
        std::array<uint32_t, 3> pages0{};  // レベル 0 のページの数(x・y・z)
        uint32_t poolPages = 0;            // ページのプールのスロットの数(器の poolPages と同じ)
        uint32_t uniformSlots = 0;         // 一様の値のスロットの数
        uint32_t usedPages = 0;            // 初めの世界が使うプールのスロット
        uint32_t usedUniform = 0;          // 初めの世界が使う一様の値のスロット

        std::vector<uint32_t> table;    // レベルごとのページの表(CptTableWords 語)
        std::vector<uint32_t> pool;     // ページのプール(poolPages × CELL_PAGE_BYTES / 4 語)
        std::vector<uint32_t> uniform;  // 一様の値(uniformSlots × CPT_UNIFORM_WORDS 語)
        std::vector<uint32_t> side;     // 器の見出し + 密な並び(CellPageStore::SideImage と同じ並び)
        std::vector<uint32_t> bundle;   // 器の疎なフィールドの置き場の束(CellPageStore::BundleImage)
        GpuWorldPagesStats stats;
    };

    // 初めの世界の木 nest(箱の形 shape・レベル 0 のセルの辺 cellSizeMm)からページの道の像を作る。
    // cellPages.poolPages = 0 なら使う数(1 以上)・uniformSlots = 0 なら使う数(1 以上)。足りなければ理由
    [[nodiscard]] std::expected<GpuWorldPagesImage, std::string> BuildGpuWorldPages(
        const MultiresNest& nest, const BakedReactionTable& table, lab::LabBoxShape shape, uint32_t cellSizeMm,
        const CellPageStoreSizes& cellPages, uint32_t uniformSlots);

    // --- CPU の参照(GPU の段 shaders/sim/gpu_world_pages.hlsl と同じ common/cell_page_edit.hlsli の関数。ビット単位で同じ。T-1653)---

    // 箱のセルの形のコマンド 1 つ(ToGpuWorldBoxCommand で直したもの: つつく・Pages の道の置く。ほかは当てない)を当てる。
    // speciesCount = 表の物質の数。当てた(範囲が読めた)なら true
    bool ApplyGpuWorldPagesCommand(GpuWorldPagesImage& image, const Command& boxCommand, uint32_t speciesCount);

    // 要約: ledger(レベル 0 のセルの体積の単位の和)・真実の入り口の数・表・プール・一様の値の区画のハッシュ(GpuWorld の要約の区画と同じ)
    struct GpuWorldPagesSummary {
        uint64_t liquidUnits = 0;
        uint64_t pushedUnits = 0;
        uint32_t entries = 0;
        std::array<uint64_t, 3> regionHashes{};  // 表・プール・一様の値
    };
    [[nodiscard]] GpuWorldPagesSummary SummarizeGpuWorldPages(const GpuWorldPagesImage& image,
                                                              const BakedReactionTable& table);

    // 語の並びの区画のハッシュ(GpuWorld の SummarizeWorldRegion と同じ = 道 0 | 道 1 << 32)
    [[nodiscard]] uint64_t GpuWorldRegionWordsHash(std::span<const uint32_t> words);

    // 見る体積の箱のセル (x, y, z) の 4 語(温度 mK・見る物質 3 つの量)と固い物か(GPU の ExtractWorldPageView と同じ)
    [[nodiscard]] std::array<uint32_t, 5> GpuWorldPagesViewCell(const GpuWorldPagesImage& image,
                                                                const BakedReactionTable& table, uint32_t x, uint32_t y,
                                                                uint32_t z, const std::array<uint32_t, 3>& viewSpecies);

    // 温度の伝導の 1 ティック(GPU の ConductWorldPages* と同じ段・同じ関数 = common/cell_page_conduct.hlsli。T-1654 の段 4a)。
    // heatWords = MakePageHeatWords の表・tick = 鍵のティック。温度の変わったセルの数を返す
    uint32_t StepGpuWorldPagesConduction(GpuWorldPagesImage& image, std::span<const uint32_t> heatWords, uint64_t tick);

    // 物質の付け替え(今の ID → 新しい ID の表。消える物質の無い差し替えだけ)をプールの全部のセルと一様の値へ
    void RemapGpuWorldPages(GpuWorldPagesImage& image, std::span<const uint32_t> newIds);

    // 像の 1 セルの 48 B(面 A・B・C・D・E の順の 12 語 = 一様の値と同じ詰め方)を読む(レベル 0 の箱のセル x・y・z。試験用)
    [[nodiscard]] std::array<uint32_t, cell_table::CPT_UNIFORM_WORDS> GpuWorldPagesCell(const GpuWorldPagesImage& image,
                                                                                        uint32_t x, uint32_t y,
                                                                                        uint32_t z);

}  // namespace bicameral::sim
