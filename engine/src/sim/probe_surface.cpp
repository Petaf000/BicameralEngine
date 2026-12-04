// probe_surface.cpp — 仮の世界の固い物の印の CPU リファレンス(T-0332・T-1441。説明は probe_surface.h)。
#include "sim/probe_surface.h"

#include <algorithm>

namespace bicameral::sim {

    std::vector<uint32_t> BuildProbeSurfaceMask(std::span<const reaction::RxCell> cells) {
        std::vector<uint32_t> words(PROBE_SURFACE_WORDS, 0);
        const size_t count = std::min<size_t>(cells.size(), PROBE_CELL_COUNT);
        for (size_t index = 0; index < count; ++index) {
            if (ProbeIsSolidCell(cells[index], PROBE_SURFACE_THRESHOLD_MICROMOLES))
                words[index / 32] |= 1u << (index % 32);
        }

        return words;
    }

}  // namespace bicameral::sim
