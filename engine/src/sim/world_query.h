// world_query.h — 世界の問い合わせ(sim::WorldQuery。T-1529・design-rehome §2.1 の読む口 4)の答えを、セルを 1 つずつ足して作る(CPU)。
//
// 世界の作りごとに、読み戻したセル(仮の世界 = 64³ のセルと熱・新しい世界 = 箱の木のレベル 0 のセル)を「中心の mm・1 辺の mm・温度・
// セル」で Add し、Answers で問いの順の答えを返す。どの世界も同じ足し方なので、同じ状態なら同じ答え(セルの大きさが違っても
// 体積で重みを付けた和・最高値 = 同じ意味)。今は読み戻した状態を CPU で足す(GPU で縮める形は、重さが要る時に同じ答えで足す)。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "sim/reaction_table.h"
#include "sim/world_port.h"

namespace bicameral::sim {

    class WorldQueryAccumulator {
    public:
        explicit WorldQueryAccumulator(std::span<const WorldQuery> queries)
            : m_queries(queries.begin(), queries.end()), m_answers(queries.size(), 0) {}

        // 中心 centerMm・1 辺 cellSizeMm のセル 1 つ(温度 mK)
        void Add(const WorldPointMm& centerMm, uint32_t cellSizeMm, uint32_t temperatureMilliKelvin,
                 const reaction::RxCell& cell);

        [[nodiscard]] const std::vector<uint64_t>& Answers() const { return m_answers; }

    private:
        std::vector<WorldQuery> m_queries;
        std::vector<uint64_t> m_answers;
    };

    // 点が箱に入るか(世界全体は常に入る。箱は [minMm, maxMm))
    [[nodiscard]] bool WorldQueryBoxContains(const WorldQueryBox& box, const WorldPointMm& point);

}  // namespace bicameral::sim
