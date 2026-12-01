// image_out.cpp — O-3 の試作(T-1413)の絵: 断面と斜めの図を描き、無圧縮の PNG に書く。
// 断面: ボクセル 1 個を scale 画素の四角で塗る。塊の境は、つなぎ目が切れていれば黒の太線、つながっていれば灰の細線。
// 斜め: 空気(離した図では別の欠片)に触れる面を正射影の四角で描き、面ごとの奥行きで前後を決める。
#include "image_out.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>

namespace bicameral::impact {

    namespace {

        constexpr Rgb BACKGROUND = {246, 246, 244};
        constexpr Rgb CUT_LINE = {15, 15, 15};
        constexpr Rgb JOINT_LINE = {105, 105, 105};
        constexpr Rgb MARK = {220, 30, 30};

        // --- 色 ---
        Rgb HsvToRgb(double hue, double saturation, double value) {
            const double h6 = hue * 6.0;
            const int sector = static_cast<int>(h6) % 6;
            const double f = h6 - std::floor(h6);
            const double p = value * (1 - saturation);
            const double q = value * (1 - saturation * f);
            const double t = value * (1 - saturation * (1 - f));
            double r = value;
            double g = t;
            double b = p;
            switch (sector) {
                case 1: r = q, g = value, b = p; break;
                case 2: r = p, g = value, b = t; break;
                case 3: r = p, g = q, b = value; break;
                case 4: r = t, g = p, b = value; break;
                case 5: r = value, g = p, b = q; break;
                default: break;
            }
            return {static_cast<uint8_t>(r * 255), static_cast<uint8_t>(g * 255), static_cast<uint8_t>(b * 255)};
        }

        Rgb LabelColor(uint32_t label, uint64_t domain) {
            const uint64_t hash = HashKey(domain, label);
            return HsvToRgb(Unit(Mix64(hash)), 0.45 + 0.4 * Unit(Mix64(hash + 1)), 0.72 + 0.25 * Unit(Mix64(hash + 2)));
        }

        Rgb Shade(Rgb color, double factor) {
            auto scale = [&](uint8_t c) {
                return static_cast<uint8_t>(std::clamp(c * factor, 0.0, 255.0));
            };
            return {scale(color.r), scale(color.g), scale(color.b)};
        }

        // --- PNG(格納ブロックの deflate)---
        uint32_t Crc32(const uint8_t* data, size_t size, uint32_t crc = 0) {
            static const std::array<uint32_t, 256> TABLE = [] {
                std::array<uint32_t, 256> table{};
                for (uint32_t n = 0; n < 256; ++n) {
                    uint32_t c = n;
                    for (int k = 0; k < 8; ++k)
                        c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                    table[n] = c;
                }
                return table;
            }();
            crc = ~crc;
            for (size_t i = 0; i < size; ++i)
                crc = TABLE[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
            return ~crc;
        }

        void PutU32(std::vector<uint8_t>& out, uint32_t value) {
            for (int shift = 24; shift >= 0; shift -= 8)
                out.push_back(static_cast<uint8_t>(value >> shift));
        }

        void PutChunk(std::ofstream& file, const char* type, const std::vector<uint8_t>& payload) {
            std::vector<uint8_t> block;
            PutU32(block, static_cast<uint32_t>(payload.size()));
            block.insert(block.end(), type, type + 4);
            block.insert(block.end(), payload.begin(), payload.end());
            PutU32(block, Crc32(block.data() + 4, block.size() - 4));
            file.write(reinterpret_cast<const char*>(block.data()), static_cast<std::streamsize>(block.size()));
        }

        std::vector<uint8_t> StoredZlib(const std::vector<uint8_t>& raw) {
            std::vector<uint8_t> out = {0x78, 0x01};
            uint32_t a = 1;
            uint32_t b = 0;
            for (const uint8_t byte : raw) {
                a = (a + byte) % 65521u;
                b = (b + a) % 65521u;
            }
            size_t offset = 0;
            do {
                const size_t length = std::min<size_t>(65535, raw.size() - offset);
                const bool last = offset + length == raw.size();
                out.push_back(last ? 1 : 0);
                out.push_back(static_cast<uint8_t>(length & 0xFF));
                out.push_back(static_cast<uint8_t>(length >> 8));
                out.push_back(static_cast<uint8_t>(~length & 0xFF));
                out.push_back(static_cast<uint8_t>((~length >> 8) & 0xFF));
                out.insert(out.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                           raw.begin() + static_cast<std::ptrdiff_t>(offset + length));
                offset += length;
            } while (offset < raw.size());
            PutU32(out, (b << 16) | a);
            return out;
        }

        // --- 線と円 ---
        void DrawDisc(Image& image, double cx, double cy, double radius, Rgb color) {
            const int r = static_cast<int>(std::ceil(radius));
            for (int dy = -r; dy <= r; ++dy) {
                for (int dx = -r; dx <= r; ++dx) {
                    if (dx * dx + dy * dy <= radius * radius)
                        image.Set(static_cast<int>(cx) + dx, static_cast<int>(cy) + dy, color);
                }
            }
        }

        void DrawRing(Image& image, double cx, double cy, double radius, Rgb color) {
            for (int step = 0; step < 96; ++step) {
                const double angle = step * (6.283185307179586 / 96);
                DrawDisc(image, cx + radius * std::cos(angle), cy + radius * std::sin(angle), 1.2, color);
            }
        }

        void DrawSegment(Image& image, double x0, double y0, double x1, double y1, double width, Rgb color) {
            const double length = std::hypot(x1 - x0, y1 - y0);
            const int steps = std::max(1, static_cast<int>(length));
            for (int i = 0; i <= steps; ++i) {
                const double t = static_cast<double>(i) / steps;
                DrawDisc(image, x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, width, color);
            }
        }

        void DrawMarks(Image& image, const ImpactMarks& marks, auto project) {
            const auto [px, py] = project(marks.pointM);
            if (marks.line) {
                const auto [ax, ay] = project(marks.lineA);
                const auto [bx, by] = project(marks.lineB);
                DrawSegment(image, ax, ay, bx, by, 1.6, MARK);
            }
            DrawRing(image, px, py, 9.0, MARK);
            DrawDisc(image, px, py, 2.0, MARK);
        }

        // --- 断面の座標(axis に垂直な面の u・v)---
        void PlaneAxes(int axis, int& uAxis, int& vAxis) {
            uAxis = axis == 0 ? 1 : 0;
            vAxis = axis == 2 ? 1 : 2;
        }

        std::array<int, 3> VoxelAt(int axis, int u, int v, int slice) {
            if (axis == 0)
                return {slice, u, v};
            if (axis == 1)
                return {u, slice, v};
            return {u, v, slice};
        }

        int AxisSize(const VoxelObject& object, int axis) {
            return axis == 0 ? object.sizeX : (axis == 1 ? object.sizeY : object.sizeZ);
        }

        Rgb VoxelFill(const SectionInput& input, uint32_t chunk) {
            if (input.pieceOf != nullptr)
                return LabelColor((*input.pieceOf)[chunk], 0x9171ull);
            return LabelColor(chunk, 0xC4A1ull);
        }

        // 2 つの塊の境の線の色(切れていれば黒)
        bool BoundaryCut(const SectionInput& input, uint32_t a, uint32_t b) {
            const auto found = input.jointOf->find(PairKey(a, b));
            return found != input.jointOf->end() && (*input.joints)[found->second].cut;
        }

        void FillRect(Image& image, int left, int top, int width, int height, Rgb color) {
            for (int y = top; y < top + height; ++y) {
                for (int x = left; x < left + width; ++x)
                    image.Set(x, y, color);
            }
        }

        // 斜めの図の面 1 枚
        struct Face {
            std::array<Vec3, 4> corners;
            double depth = 0;
            Rgb color;
        };

        // 画面の凸な四角を、奥行きの欄で前後を見て塗る
        void RasterQuad(Image& image, std::vector<double>& depth, const std::array<std::pair<double, double>, 4>& p,
                        double faceDepth, Rgb color) {
            double area = 0;
            for (size_t i = 0; i < 4; ++i)
                area += p[i].first * p[(i + 1) % 4].second - p[(i + 1) % 4].first * p[i].second;
            const double sign = area >= 0 ? 1.0 : -1.0;

            double minX = p[0].first;
            double maxX = p[0].first;
            double minY = p[0].second;
            double maxY = p[0].second;
            for (const auto& [x, y] : p) {
                minX = std::min(minX, x);
                maxX = std::max(maxX, x);
                minY = std::min(minY, y);
                maxY = std::max(maxY, y);
            }
            const int x0 = std::max(0, static_cast<int>(std::floor(minX)));
            const int x1 = std::min(image.width - 1, static_cast<int>(std::ceil(maxX)));
            const int y0 = std::max(0, static_cast<int>(std::floor(minY)));
            const int y1 = std::min(image.height - 1, static_cast<int>(std::ceil(maxY)));
            for (int y = y0; y <= y1; ++y) {
                for (int x = x0; x <= x1; ++x) {
                    bool inside = true;
                    for (size_t i = 0; i < 4 && inside; ++i) {
                        const auto& a = p[i];
                        const auto& b = p[(i + 1) % 4];
                        const double edge = (b.first - a.first) * (y + 0.5 - a.second) -
                                            (b.second - a.second) * (x + 0.5 - a.first);
                        inside = sign * edge >= -0.01;
                    }
                    const size_t pixel = static_cast<size_t>(y) * static_cast<size_t>(image.width) +
                                         static_cast<size_t>(x);
                    if (!inside || faceDepth >= depth[pixel])
                        continue;

                    depth[pixel] = faceDepth;
                    image.Set(x, y, color);
                }
            }
        }

    }  // namespace

    Image::Image(int w, int h, Rgb fill) : width(w), height(h), rgb(static_cast<size_t>(w) * h * 3) {
        for (size_t i = 0; i < rgb.size(); i += 3) {
            rgb[i] = fill.r;
            rgb[i + 1] = fill.g;
            rgb[i + 2] = fill.b;
        }
    }

    void Image::Set(int x, int y, Rgb color) {
        if (x < 0 || y < 0 || x >= width || y >= height)
            return;
        const size_t i = (static_cast<size_t>(y) * width + x) * 3;
        rgb[i] = color.r;
        rgb[i + 1] = color.g;
        rgb[i + 2] = color.b;
    }

    void Image::Blit(const Image& source, int left, int top) {
        for (int y = 0; y < source.height; ++y) {
            for (int x = 0; x < source.width; ++x) {
                const size_t i = (static_cast<size_t>(y) * source.width + x) * 3;
                Set(left + x, top + y, {source.rgb[i], source.rgb[i + 1], source.rgb[i + 2]});
            }
        }
    }

    bool WritePng(const Image& image, const std::filesystem::path& path) {
        std::ofstream file(path, std::ios::binary);
        if (!file)
            return false;

        static constexpr uint8_t SIGNATURE[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        file.write(reinterpret_cast<const char*>(SIGNATURE), 8);

        std::vector<uint8_t> header;
        PutU32(header, static_cast<uint32_t>(image.width));
        PutU32(header, static_cast<uint32_t>(image.height));
        header.insert(header.end(), {8, 2, 0, 0, 0});
        PutChunk(file, "IHDR", header);

        std::vector<uint8_t> raw;
        raw.reserve(static_cast<size_t>(image.height) * (image.width * 3 + 1));
        for (int y = 0; y < image.height; ++y) {
            raw.push_back(0);
            const auto row = image.rgb.begin() + static_cast<std::ptrdiff_t>(y) * image.width * 3;
            raw.insert(raw.end(), row, row + image.width * 3);
        }
        PutChunk(file, "IDAT", StoredZlib(raw));
        PutChunk(file, "IEND", {});
        return static_cast<bool>(file);
    }

    Image DrawSection(const SectionInput& input, int axis, Vec3 throughM, double windowM, int panelWidth,
                      int panelHeight) {
        const VoxelObject& object = *input.object;
        int uAxis = 0;
        int vAxis = 0;
        PlaneAxes(axis, uAxis, vAxis);
        const int slice = std::clamp(static_cast<int>(Component(throughM, axis) / object.voxelM), 0,
                                     AxisSize(object, axis) - 1);

        // --- 描く範囲(ボクセルの番号)---
        int u0 = 0;
        int v0 = 0;
        int u1 = AxisSize(object, uAxis);
        int v1 = AxisSize(object, vAxis);
        if (windowM > 0) {
            const int reach = static_cast<int>(std::ceil(windowM / object.voxelM));
            const int cu = static_cast<int>(Component(throughM, uAxis) / object.voxelM);
            const int cv = static_cast<int>(Component(throughM, vAxis) / object.voxelM);
            u0 = std::max(0, cu - reach);
            v0 = std::max(0, cv - reach);
            u1 = std::min(u1, cu + reach + 1);
            v1 = std::min(v1, cv + reach + 1);
        }
        const int du = u1 - u0;
        const int dv = v1 - v0;
        const int scale = std::max(1, std::min((panelWidth - 16) / du, (panelHeight - 16) / dv));
        const int left = (panelWidth - du * scale) / 2;
        const int top = (panelHeight - dv * scale) / 2;

        Image image(panelWidth, panelHeight, BACKGROUND);
        auto chunkAt = [&](int u, int v) {
            if (u < u0 || v < v0 || u >= u1 || v >= v1)
                return NO_CHUNK;
            const auto c = VoxelAt(axis, u, v, slice);
            return object.ChunkAt(c[0], c[1], c[2]);
        };

        // --- 塗る ---
        for (int v = v0; v < v1; ++v) {
            for (int u = u0; u < u1; ++u) {
                const uint32_t chunk = chunkAt(u, v);
                if (chunk != NO_CHUNK)
                    FillRect(image, left + (u - u0) * scale, top + (v1 - 1 - v) * scale, scale, scale,
                             VoxelFill(input, chunk));
            }
        }

        // --- 塊の境の線(右と上の隣)---
        const int cutWidth = scale >= 4 ? 2 : 1;
        for (int v = v0; v < v1 && scale >= 3; ++v) {
            for (int u = u0; u < u1; ++u) {
                const uint32_t self = chunkAt(u, v);
                if (self == NO_CHUNK)
                    continue;

                const int x = left + (u - u0) * scale;
                const int y = top + (v1 - 1 - v) * scale;
                const uint32_t right = chunkAt(u + 1, v);
                if (right != NO_CHUNK && right != self) {
                    const bool cut = BoundaryCut(input, self, right);
                    FillRect(image, x + scale - (cut ? cutWidth : 1), y, cut ? cutWidth : 1, scale,
                             cut ? CUT_LINE : JOINT_LINE);
                }
                const uint32_t up = chunkAt(u, v + 1);
                if (up != NO_CHUNK && up != self) {
                    const bool cut = BoundaryCut(input, self, up);
                    FillRect(image, x, y, scale, cut ? cutWidth : 1, cut ? CUT_LINE : JOINT_LINE);
                }
            }
        }

        // --- 衝撃の印(面に写す)---
        auto project = [&](Vec3 p) {
            return std::pair{left + (Component(p, uAxis) / object.voxelM - u0) * scale,
                             top + (v1 - Component(p, vAxis) / object.voxelM) * scale};
        };
        DrawMarks(image, input.marks, project);
        return image;
    }

    Image DrawOblique(const SectionInput& input, double explodeM, int panelWidth, int panelHeight) {
        const VoxelObject& object = *input.object;
        const Vec3 view = Normalize({-1.0, 1.45, -1.05});  // 目から物へ(+x・−y・+z の側から見下ろす)
        const Vec3 right = Normalize(Cross(view, {0, 0, 1}));
        const Vec3 up = Cross(right, view);
        const Vec3 light = Normalize({0.35, -0.75, 1.0});
        const bool exploded = input.pieceOf != nullptr && explodeM > 0;

        // --- 欠片ごとのずらし(当たった所から外へ)---
        std::vector<Vec3> offsetOf(object.chunks.size());
        if (exploded) {
            std::vector<Vec3> sum(object.chunks.size());
            std::vector<double> mass(object.chunks.size(), 0);
            for (size_t c = 0; c < object.chunks.size(); ++c) {
                const uint32_t piece = (*input.pieceOf)[c];
                if (piece == NO_CHUNK)
                    continue;
                sum[piece] = sum[piece] + object.chunks[c].centroid * object.chunks[c].voxelCount;
                mass[piece] += object.chunks[c].voxelCount;
            }
            for (size_t c = 0; c < object.chunks.size(); ++c) {
                const uint32_t piece = (*input.pieceOf)[c];
                if (piece == NO_CHUNK || mass[piece] <= 0)
                    continue;
                const Vec3 away = sum[piece] * (1.0 / mass[piece]) - input.marks.pointM;
                offsetOf[c] = Normalize(away) * explodeM;
            }
        }

        // --- 見える面を集める ---
        std::vector<Face> faces;
        const double half = object.voxelM * 0.5;
        for (int z = 0; z < object.sizeZ; ++z) {
            for (int y = 0; y < object.sizeY; ++y) {
                for (int x = 0; x < object.sizeX; ++x) {
                    const uint32_t chunk = object.ChunkAt(x, y, z);
                    if (chunk == NO_CHUNK)
                        continue;
                    for (size_t d = 0; d < NEIGHBOR_STEPS.size(); ++d) {
                        const auto& step = NEIGHBOR_STEPS[d];
                        const Vec3 normal = {static_cast<double>(step[0]), static_cast<double>(step[1]),
                                             static_cast<double>(step[2])};
                        if (Dot(normal, view) >= 0)
                            continue;
                        const uint32_t other = object.ChunkAt(x + step[0], y + step[1], z + step[2]);
                        const bool open = other == NO_CHUNK ||
                                          (exploded && (*input.pieceOf)[other] != (*input.pieceOf)[chunk]);
                        if (!open)
                            continue;

                        const int axis = static_cast<int>(d / 2);
                        const Vec3 t1 = axis == 0 ? Vec3{0, half, 0} : Vec3{half, 0, 0};
                        const Vec3 t2 = axis == 2 ? Vec3{0, half, 0} : Vec3{0, 0, half};
                        const Vec3 center = object.Center(x, y, z) + offsetOf[chunk] + normal * half;
                        Face face;
                        face.corners = {center - t1 - t2, center + t1 - t2, center + t1 + t2, center - t1 + t2};
                        face.depth = Dot(center, view);
                        const double lambert = std::max(0.0, Dot(normal, light));
                        face.color = Shade(LabelColor(chunk, 0xC4A1ull), 0.5 + 0.5 * lambert);
                        faces.push_back(face);
                    }
                }
            }
        }

        // --- 画面への写し方(全部の面が収まる倍率)---
        double minX = 1e30;
        double maxX = -1e30;
        double minY = 1e30;
        double maxY = -1e30;
        for (const Face& face : faces) {
            for (const Vec3& corner : face.corners) {
                minX = std::min(minX, Dot(corner, right));
                maxX = std::max(maxX, Dot(corner, right));
                minY = std::min(minY, Dot(corner, up));
                maxY = std::max(maxY, Dot(corner, up));
            }
        }
        const double scale = std::min((panelWidth - 24) / std::max(1e-6, maxX - minX),
                                      (panelHeight - 24) / std::max(1e-6, maxY - minY));
        const double left = (panelWidth - (maxX - minX) * scale) * 0.5;
        const double top = (panelHeight - (maxY - minY) * scale) * 0.5;
        auto project = [&](Vec3 p) {
            return std::pair{left + (Dot(p, right) - minX) * scale, top + (maxY - Dot(p, up)) * scale};
        };

        // --- 面を塗る(奥行きの欄で前後)---
        Image image(panelWidth, panelHeight, BACKGROUND);
        std::vector<double> depth(static_cast<size_t>(panelWidth) * panelHeight, std::numeric_limits<double>::max());
        for (const Face& face : faces) {
            std::array<std::pair<double, double>, 4> corners;
            for (size_t i = 0; i < 4; ++i)
                corners[i] = project(face.corners[i]);
            RasterQuad(image, depth, corners, face.depth, face.color);
        }

        if (!exploded)
            DrawMarks(image, input.marks, project);
        return image;
    }

}  // namespace bicameral::impact
