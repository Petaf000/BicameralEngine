#pragma once
// cell_coarsen.h — C-6「器が尽きたらその場所のセルを粗くする」(D-725)の世界の値と制御の CPU の参照(T-1565・ADR-0607)。
// 並びと制御の式は shaders/common/cell_coarsen.hlsli(GPU の段 shaders/sim/gpu_world_cell_pages.hlsl と共通)。
// 作り手が決める値(CellCoarsenSettings)は GpuWorldOptions::coarsen。ページのプールの上限は GpuWorldOptions::cellPages(器の大きさ)。
// 1 ティック(Step): 器の段の後に、疎なフィールドの断った数の増え(CPS_H_SHORTAGE の和)とセルのページの断った数(CC_W_PAGE_SHORTAGE)
// を足して「取れない要求」とし、⑤ の制御を 1 回回す(眠らせている時は計器だけ数える)。粗くする段そのもの(輪のセルを移す)はまだ無い
// (輪 R-11 と液体・スリープのページの表の後。T-1565 の段 2・段 3)。
#include <cstdint>
#include <vector>

#include "common/cell_coarsen.hlsli"

namespace bicameral::sim {

    class CellPageStore;

    // 作り手が決める値(E-4。既定は T-1488・T-1489 の試作の値。ティック = 1/60 s)
    struct CellCoarsenSettings {
        bool enabled = false;  // 偽 = 眠らせる(取れない要求と計器だけ数え、粗くしない)
        uint32_t initialRadiusPages[cell_coarsen::CC_BOUNDARIES] = {4, 16,
                                                                    40};  // 輪の境の初めの半径(レベル 0 のページ)
        uint32_t holdTicks = 120;
        uint32_t holdMaxTicks = 1920;
        uint32_t calmTicks = 600;
        uint32_t oscillationWindowTicks = 300;
        uint32_t maxSteps = cell_coarsen::CC_STACK_MAX;
        uint32_t restoreNumerator = 17;  // 戻した後の予測が上限の 17 / 20 = 85 % 以下なら戻す
        uint32_t restoreDenominator = 20;
    };

    // 制御の並びの初めの像(CC_WORDS 語)。値が並びに入らなければ(段の上限・半径の大きさ)空
    [[nodiscard]] std::vector<uint32_t> MakeCellCoarsenImage(const CellCoarsenSettings& settings);

    // 1 ティックの計器(WorldTickSummary の coarsenSteps・pageShortage・coarsenChange と同じ値)
    struct CellCoarsenTick {
        uint32_t steps = 0;
        uint32_t shortage = 0;
        uint32_t change = cell_coarsen::CC_CHANGE_NONE;

        friend bool operator==(const CellCoarsenTick&, const CellCoarsenTick&) = default;
    };

    class CellCoarsenControl {
    public:
        explicit CellCoarsenControl(const CellCoarsenSettings& settings);

        // 器の段(CellPageStore::Step)の後に 1 回。GPU の GwCellCoarsenControl と同じ
        CellCoarsenTick Step(uint64_t tick, const CellPageStore& store);

        [[nodiscard]] const std::vector<uint32_t>& Image() const { return m_words; }
        [[nodiscard]] uint32_t Word(uint32_t word) const { return m_words[word]; }
        // ほかの段の代わり(試験): CC_W_PAGE_SHORTAGE・CC_W_USED_PAGES・CC_W_PREDICT を書く
        void SetWord(uint32_t word, uint32_t value) { m_words[word] = value; }

    private:
        std::vector<uint32_t> m_words;
    };

}  // namespace bicameral::sim
