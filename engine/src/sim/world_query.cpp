// world_query.cpp — 世界の問い合わせの答えをセルごとに足す(T-1529。使い方は world_query.h)。
#include "sim/world_query.h"

#include <algorithm>

namespace bicameral::sim {

    bool WorldQueryBoxContains(const WorldQueryBox& box, const WorldPointMm& point) {
        if (box.wholeWorld)
            return true;

        const auto inside = [](int64_t value, int64_t low, int64_t high) {
            return value >= low && value < high;
        };
        return inside(point.x, box.minMm.x, box.maxMm.x) && inside(point.y, box.minMm.y, box.maxMm.y) &&
               inside(point.z, box.minMm.z, box.maxMm.z);
    }

    void WorldQueryAccumulator::Add(const WorldPointMm& centerMm, uint32_t cellSizeMm, uint32_t temperatureMilliKelvin,
                                    const reaction::RxCell& cell) {
        const uint64_t side = cellSizeMm;
        const uint64_t volumeMm3 = side * side * side;
        for (size_t index = 0; index < m_queries.size(); ++index) {
            const WorldQuery& query = m_queries[index];
            if (!WorldQueryBoxContains(query.box, centerMm))
                continue;

            uint64_t& answer = m_answers[index];
            switch (query.kind) {
                case WorldQueryKind::MaxTemperature: answer = std::max<uint64_t>(answer, temperatureMilliKelvin); break;

                case WorldQueryKind::VolumeAtOrAbove:
                    if (temperatureMilliKelvin >= query.temperatureMilliKelvin)
                        answer += volumeMm3;
                    break;

                case WorldQueryKind::SpeciesAmount: {
                    const uint32_t count = std::min<uint32_t>(cell.speciesCount, reaction::RX_MAX_CELL_SPECIES);
                    for (uint32_t slot = 0; slot < count; ++slot) {
                        if (cell.species[slot] == query.species)
                            answer += cell.amounts[slot];
                    }
                    break;
                }
            }
        }
    }

}  // namespace bicameral::sim
