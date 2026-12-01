// world_port.cpp — 世界の口の値の型の小さな計算(R-1・T-1405。world_port.h)

#include "sim/world_port.h"

namespace bicameral::sim {

    std::optional<std::array<uint32_t, 3>> WorldViewVolume::CellOf(const WorldPointMm& point) const {
        if (cellSizeMm == 0)
            return std::nullopt;

        const std::array<int64_t, 3> offset = {point.x - originMm.x, point.y - originMm.y, point.z - originMm.z};
        const int64_t extent = static_cast<int64_t>(cellSizeMm) * cellsPerSide;
        std::array<uint32_t, 3> cell{};
        for (size_t axis = 0; axis < 3; ++axis) {
            if (offset[axis] < 0 || offset[axis] >= extent)
                return std::nullopt;

            cell[axis] = static_cast<uint32_t>(offset[axis] / cellSizeMm);
        }

        return cell;
    }

    WorldPointMm WorldViewVolume::CellCenter(uint32_t x, uint32_t y, uint32_t z) const {
        const int64_t size = cellSizeMm;
        const int64_t centerOffset = size / 2;
        return {.x = originMm.x + x * size + centerOffset,
                .y = originMm.y + y * size + centerOffset,
                .z = originMm.z + z * size + centerOffset};
    }

}  // namespace bicameral::sim
