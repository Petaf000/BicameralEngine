// brush_preview.cpp — カーソルの下に筆の形を描くための線(T-0279)。流れは brush_preview.h。
#include "editor/brush_preview.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <tuple>
#include <utility>

namespace bicameral::editor {
    namespace {

        using render::Vector3;

        // 軸 axis が a、残りの 2 つの軸 (u, v)(x → y → z の順)の点
        Vector3 SlicePoint(uint32_t axis, float along, float u, float v) {
            if (axis == 0)
                return {along, u, v};

            if (axis == 1)
                return {u, along, v};

            return {u, v, along};
        }

        // 形を囲む箱の半幅(mm。中心から各軸の端のセルの中心まで。sim/world_command.h の WorldPlace の大きさの読み方)
        std::array<int64_t, 3> ExtentsMm(const sim::WorldPlace& place) {
            const int64_t size1 = place.size1Mm;
            if (place.kind == sim::WorldPlaceKind::Box)
                return {size1, place.size2Mm, place.size3Mm};

            std::array<int64_t, 3> extents = {size1, size1, size1};
            if (place.kind == sim::WorldPlaceKind::Cylinder)
                extents[place.axis] = place.size2Mm;

            return extents;
        }

        // --- 見る体積のセルの中心と中か(sim::WorldViewVolume の CellCenter・CellOf と同じ式。editor のライブラリは GPU を知らないので
        //     bicameral_sim を結ばない = 写して持つ)---
        sim::WorldPointMm CellCenterMm(const sim::WorldViewVolume& volume, const render::CellCoordinate& cell) {
            const int64_t size = volume.cellSizeMm;
            return {.x = volume.originMm.x + (cell.x * size) + (size / 2),
                    .y = volume.originMm.y + (cell.y * size) + (size / 2),
                    .z = volume.originMm.z + (cell.z * size) + (size / 2)};
        }

        bool InsideVolume(const sim::WorldViewVolume& volume, const sim::WorldPointMm& point) {
            const int64_t extent = static_cast<int64_t>(volume.cellSizeMm) * volume.cellsPerSide;
            const std::array<int64_t, 3> offset = {point.x - volume.originMm.x, point.y - volume.originMm.y,
                                                   point.z - volume.originMm.z};

            return extent > 0 &&
                   std::ranges::all_of(offset, [&](int64_t value) { return value >= 0 && value < extent; });
        }

        // 置く形として描ける(物質は見ない): 中心が見る体積の中・大きさが上限以内・知っている形と軸
        bool ShapeReadable(const sim::WorldPlace& place, const sim::WorldViewVolume& volume, uint32_t maxSizeMm) {
            const bool inside = InsideVolume(volume, place.center);
            const bool sizes = place.size1Mm <= maxSizeMm && place.size2Mm <= maxSizeMm && place.size3Mm <= maxSizeMm;
            const bool kind = place.kind == sim::WorldPlaceKind::Sphere || place.kind == sim::WorldPlaceKind::Box ||
                              place.kind == sim::WorldPlaceKind::Cylinder;

            return inside && sizes && kind && place.axis <= 2;
        }

        // 点(mm)が形の中か。球: 中心からの距離の 2 乗 ≤ 半径の 2 乗。直方体: 各軸で半幅の中。
        // 円柱: 軸に垂直な 2 方向の距離の 2 乗 ≤ 半径の 2 乗 かつ 軸の向きで半幅の中
        bool Covers(const sim::WorldPlace& place, const std::array<int64_t, 3>& extents,
                    const sim::WorldPointMm& point) {
            const std::array<int64_t, 3> delta = {point.x - place.center.x, point.y - place.center.y,
                                                  point.z - place.center.z};
            for (size_t axis = 0; axis < 3; ++axis) {
                if (std::abs(delta[axis]) > extents[axis])
                    return false;
            }

            // ここから先の差は 16 bit の大きさ以内(2 乗の和は 64 bit に収まる)
            const int64_t radius = place.size1Mm;
            if (place.kind == sim::WorldPlaceKind::Box)
                return true;

            if (place.kind == sim::WorldPlaceKind::Cylinder) {
                const int64_t across1 = place.axis == 0 ? delta[1] : delta[0];
                const int64_t across2 = place.axis == 2 ? delta[1] : delta[2];

                return (across1 * across1) + (across2 * across2) <= radius * radius;
            }

            return (delta[0] * delta[0]) + (delta[1] * delta[1]) + (delta[2] * delta[2]) <= radius * radius;
        }

        // 負へ丸める割り算
        int64_t FloorDivide(int64_t value, int64_t divisor) {
            const int64_t quotient = value / divisor;
            return (value % divisor != 0 && value < 0) ? quotient - 1 : quotient;
        }

        // 1 軸で、セルの中心が [centerMm − extentMm, centerMm + extentMm] に入る見る体積のセルの範囲 [begin, end)(体積の中に切る)
        std::pair<uint32_t, uint32_t> CellRange(const sim::WorldViewVolume& volume, int64_t originMm, int64_t centerMm,
                                                int64_t extentMm) {
            const int64_t size = volume.cellSizeMm;
            const int64_t base = originMm + (size / 2);  // セル 0 の中心
            const int64_t first = -FloorDivide(-(centerMm - extentMm - base), size);
            const int64_t last = FloorDivide(centerMm + extentMm - base, size);
            const int64_t cells = volume.cellsPerSide;
            const int64_t begin = std::clamp<int64_t>(first, 0, cells);
            const int64_t end = std::clamp<int64_t>(last + 1, begin, cells);

            return {static_cast<uint32_t>(begin), static_cast<uint32_t>(end)};
        }

    }  // namespace

    BrushPreview BuildBrushPreview(const sim::WorldPlace& place, const sim::WorldViewVolume& volume, uint32_t maxSizeMm,
                                   uint32_t sliceAxis, uint32_t slicePlane) {
        BrushPreview preview;
        if (!ShapeReadable(place, volume, maxSizeMm) || sliceAxis > 2)
            return preview;

        // --- 形を囲む箱(見る体積の中に切る。置くコマンドが触る範囲と同じ)---
        const std::array<int64_t, 3> extents = ExtentsMm(place);
        const std::array<int64_t, 3> center = {place.center.x, place.center.y, place.center.z};
        const std::array<int64_t, 3> origin = {volume.originMm.x, volume.originMm.y, volume.originMm.z};
        std::array<uint32_t, 3> begin{};
        std::array<uint32_t, 3> end{};
        for (size_t axis = 0; axis < 3; ++axis)
            std::tie(begin[axis], end[axis]) = CellRange(volume, origin[axis], center[axis], extents[axis]);

        const auto corner = [&](uint32_t bits) {
            return Vector3(static_cast<float>((bits & 1u) != 0 ? end[0] : begin[0]),
                           static_cast<float>((bits & 2u) != 0 ? end[1] : begin[1]),
                           static_cast<float>((bits & 4u) != 0 ? end[2] : begin[2]));
        };
        for (uint32_t bits = 0; bits < 8; ++bits) {
            for (uint32_t axisBit = 1; axisBit < 8; axisBit <<= 1) {
                if ((bits & axisBit) == 0)
                    preview.segments.push_back({.from = corner(bits), .to = corner(bits | axisBit), .onSlice = false});
            }
        }

        // --- 断面の上で覆うセルの縁(隣が覆われていない辺)---
        if (slicePlane < begin[sliceAxis] || slicePlane >= end[sliceAxis] || slicePlane >= volume.cellsPerSide)
            return preview;

        const uint32_t axisU = sliceAxis == 0 ? 1 : 0;
        const uint32_t axisV = sliceAxis == 2 ? 1 : 2;
        const auto covers = [&](int64_t u, int64_t v) {
            if (u < 0 || v < 0 || u >= volume.cellsPerSide || v >= volume.cellsPerSide)
                return false;

            const render::CellCoordinate cell = render::CellOnSlice(sliceAxis, slicePlane, static_cast<uint32_t>(u),
                                                                    static_cast<uint32_t>(v));
            return Covers(place, extents, CellCenterMm(volume, cell));
        };

        const float along = static_cast<float>(slicePlane) + 0.5f;
        for (uint32_t v = begin[axisV]; v < end[axisV]; ++v) {
            for (uint32_t u = begin[axisU]; u < end[axisU]; ++u) {
                if (!covers(u, v))
                    continue;

                ++preview.sliceCells;
                const auto fu = static_cast<float>(u);
                const auto fv = static_cast<float>(v);
                const auto edge = [&](float u0, float v0, float u1, float v1) {
                    preview.segments.push_back({.from = SlicePoint(sliceAxis, along, u0, v0),
                                                .to = SlicePoint(sliceAxis, along, u1, v1),
                                                .onSlice = true});
                };
                if (!covers(static_cast<int64_t>(u) - 1, v))
                    edge(fu, fv, fu, fv + 1.0f);
                if (!covers(static_cast<int64_t>(u) + 1, v))
                    edge(fu + 1.0f, fv, fu + 1.0f, fv + 1.0f);
                if (!covers(u, static_cast<int64_t>(v) - 1))
                    edge(fu, fv, fu + 1.0f, fv);
                if (!covers(u, static_cast<int64_t>(v) + 1))
                    edge(fu, fv + 1.0f, fu + 1.0f, fv + 1.0f);
            }
        }

        return preview;
    }

    std::vector<BrushPreviewLine> ProjectBrushPreview(const BrushPreview& preview, const render::CameraBasis& basis,
                                                      uint32_t width, uint32_t height) {
        std::vector<BrushPreviewLine> lines;
        lines.reserve(preview.segments.size());
        for (const BrushPreviewSegment& segment : preview.segments) {
            const auto from = render::ProjectToPixel(basis, segment.from, width, height);
            const auto to = render::ProjectToPixel(basis, segment.to, width, height);
            if (from && to)
                lines.push_back({.from = *from, .to = *to, .onSlice = segment.onSlice});
        }

        return lines;
    }

}  // namespace bicameral::editor
