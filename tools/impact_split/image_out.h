// image_out.h — O-3 の試作(T-1413)の絵: 断面(塊の色分け・つなぎ目の線)と斜めからの図(組んだまま・欠片を離した図)を PNG に書く。
// PNG は無圧縮(deflate の格納ブロック)で書く(外の依りを足さない)。小さくしたい時は Linux 側で zlib で詰め直す。
#pragma once

#include <cstdint>
#include <filesystem>
#include <unordered_map>
#include <vector>

#include "impact_split.h"

namespace bicameral::impact {

    struct Rgb {
        uint8_t r = 0;
        uint8_t g = 0;
        uint8_t b = 0;
    };

    struct Image {
        int width = 0;
        int height = 0;
        std::vector<uint8_t> rgb;

        Image() = default;
        Image(int w, int h, Rgb fill);
        void Set(int x, int y, Rgb color);
        void Blit(const Image& source, int left, int top);
    };

    bool WritePng(const Image& image, const std::filesystem::path& path);

    // 絵に描く衝撃の印
    struct ImpactMarks {
        Vec3 pointM;
        bool line = false;
        Vec3 lineA;
        Vec3 lineB;
    };

    // 断面に描くもの
    struct SectionInput {
        const VoxelObject* object = nullptr;
        const std::vector<Joint>* joints = nullptr;
        const std::unordered_map<uint64_t, uint32_t>* jointOf = nullptr;  // 塊の対 → つなぎ目の番号
        const std::vector<uint32_t>* pieceOf = nullptr;                   // あれば欠片で色分け(無ければ塊)
        ImpactMarks marks;
    };

    // axis の向きに垂直な断面(throughM を通る)。切れたつなぎ目は黒・つながったつなぎ目は灰の線。
    // windowM > 0 なら throughM を中心に ±windowM の範囲だけを拡大して描く
    Image DrawSection(const SectionInput& input, int axis, Vec3 throughM, double windowM, int panelWidth,
                      int panelHeight);

    // 斜めから(正射影)。pieceOf があれば欠片ごとに当たった所から離して描く(離した図)
    Image DrawOblique(const SectionInput& input, double explodeM, int panelWidth, int panelHeight);

}  // namespace bicameral::impact
