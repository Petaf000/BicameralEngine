// bench_image.h — 試験・ベンチの絵を PNG に書く小さな道具(T-1488。T-1471 の断面の画像を読める形にするため)。
// RGB の画像・塗り・5×7 の ASCII 文字(英大文字・数字・記号の一部)・横向きの色の帯・PNG(無圧縮の deflate の格納ブロック)。
// 外の依りを足さない(tools/impact_split/image_out.cpp と同じ書き方)。小さくしたい時は Linux 側で詰め直す。
// エンジンの本体からは使わない(tests の中だけ)。
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

namespace bicameral::bench {

    struct Rgb {
        uint8_t r = 0;
        uint8_t g = 0;
        uint8_t b = 0;
    };

    inline Rgb Mix(Rgb a, Rgb b, double t) {
        t = std::clamp(t, 0.0, 1.0);
        const auto channel = [t](uint8_t x, uint8_t y) {
            return static_cast<uint8_t>(x + (y - x) * t + 0.5);
        };
        return Rgb{channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b)};
    }

    // 順に並ぶ値の色(暗い紫 → 赤 → 黄。inferno に近い 5 点の折れ線)。t = 0〜1
    inline Rgb Sequential(double t) {
        static constexpr std::array<Rgb, 5> STOPS = {Rgb{10, 8, 40}, Rgb{90, 20, 110}, Rgb{190, 50, 80},
                                                     Rgb{245, 130, 30}, Rgb{250, 240, 150}};
        t = std::clamp(t, 0.0, 1.0) * static_cast<double>(STOPS.size() - 1);
        const size_t index = std::min<size_t>(static_cast<size_t>(t), STOPS.size() - 2);
        return Mix(STOPS[index], STOPS[index + 1], t - static_cast<double>(index));
    }

    struct Image {
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<Rgb> pixels;

        Image(uint32_t w, uint32_t h, Rgb fill) : width(w), height(h), pixels(size_t{w} * h, fill) {}

        void Set(uint32_t x, uint32_t y, Rgb color) {
            if (x < width && y < height)
                pixels[size_t{y} * width + x] = color;
        }

        void Fill(uint32_t left, uint32_t top, uint32_t w, uint32_t h, Rgb color) {
            for (uint32_t y = top; y < top + h; ++y)
                for (uint32_t x = left; x < left + w; ++x)
                    Set(x, y, color);
        }
    };

    // --- 5×7 の文字(1 行 = 下位 5 bit、上の bit が左)---
    struct Glyph {
        char letter = ' ';
        std::array<uint8_t, 7> rows{};
    };

    inline constexpr std::array<Glyph, 52> GLYPHS = {{
        {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, {'#', {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A}},
        {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}}, {'(', {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}},
        {')', {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08}}, {'*', {0x00, 0x04, 0x15, 0x0E, 0x15, 0x04, 0x00}},
        {'+', {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}}, {',', {0x00, 0x00, 0x00, 0x00, 0x0C, 0x04, 0x08}},
        {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}}, {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
        {'/', {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00}}, {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
        {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}}, {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
        {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}}, {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
        {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}}, {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
        {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}}, {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
        {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}}, {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
        {'<', {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}}, {'=', {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00}},
        {'>', {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08}}, {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
        {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}}, {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
        {'D', {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}}, {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
        {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}}, {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
        {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}}, {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
        {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}}, {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
        {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}}, {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
        {'N', {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}}, {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
        {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}}, {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
        {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}}, {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
        {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}}, {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
        {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}}, {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}},
        {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}}, {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
        {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}}, {'|', {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    }};

    inline constexpr uint32_t GLYPH_ADVANCE = 6;  // 1 文字の幅(隙間込み)。高さは 7

    // 文字の幅(px)。scale 倍で描く
    inline uint32_t TextWidth(std::string_view text, uint32_t scale) {
        return static_cast<uint32_t>(text.size()) * GLYPH_ADVANCE * scale;
    }

    // 左上 (left, top) から書く。小文字は大文字に直す。表に無い文字は空白
    inline void DrawText(Image& image, uint32_t left, uint32_t top, std::string_view text, Rgb color,
                         uint32_t scale = 2) {
        for (size_t i = 0; i < text.size(); ++i) {
            char letter = text[i];
            if (letter >= 'a' && letter <= 'z')
                letter = static_cast<char>(letter - 'a' + 'A');
            const auto found = std::ranges::find(GLYPHS, letter, &Glyph::letter);
            if (found == GLYPHS.end())
                continue;

            const uint32_t x0 = left + static_cast<uint32_t>(i) * GLYPH_ADVANCE * scale;
            for (uint32_t row = 0; row < 7; ++row) {
                for (uint32_t column = 0; column < 5; ++column) {
                    if (((found->rows[row] >> (4 - column)) & 1u) == 0)
                        continue;

                    image.Fill(x0 + column * scale, top + row * scale, scale, scale, color);
                }
            }
        }
    }

    // 横向きの色の帯(凡例)。colorOf(t) を t = 0〜1 で左から右へ
    template <typename ColorOf>
    void DrawColorBar(Image& image, uint32_t left, uint32_t top, uint32_t w, uint32_t h, ColorOf colorOf) {
        for (uint32_t x = 0; x < w; ++x) {
            const double t = w > 1 ? static_cast<double>(x) / (w - 1) : 0.0;
            image.Fill(left + x, top, 1, h, colorOf(t));
        }
    }

    // --- PNG(格納ブロックの deflate)---
    namespace png_detail {

        inline uint32_t Crc32(const uint8_t* data, size_t size) {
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
            uint32_t crc = 0xFFFFFFFFu;
            for (size_t i = 0; i < size; ++i)
                crc = TABLE[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
            return ~crc;
        }

        inline void PutU32(std::vector<uint8_t>& out, uint32_t value) {
            for (int shift = 24; shift >= 0; shift -= 8)
                out.push_back(static_cast<uint8_t>(value >> shift));
        }

        inline void PutChunk(std::ofstream& file, const char* type, const std::vector<uint8_t>& payload) {
            std::vector<uint8_t> block;
            PutU32(block, static_cast<uint32_t>(payload.size()));
            block.insert(block.end(), type, type + 4);
            block.insert(block.end(), payload.begin(), payload.end());
            PutU32(block, Crc32(block.data() + 4, block.size() - 4));
            file.write(reinterpret_cast<const char*>(block.data()), static_cast<std::streamsize>(block.size()));
        }

        inline std::vector<uint8_t> StoredZlib(const std::vector<uint8_t>& raw) {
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

    }  // namespace png_detail

    inline bool WritePng(const Image& image, const std::filesystem::path& path) {
        std::ofstream file(path, std::ios::binary);
        if (!file)
            return false;

        static constexpr uint8_t SIGNATURE[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        file.write(reinterpret_cast<const char*>(SIGNATURE), 8);

        std::vector<uint8_t> header;
        png_detail::PutU32(header, image.width);
        png_detail::PutU32(header, image.height);
        header.insert(header.end(), {8, 2, 0, 0, 0});
        png_detail::PutChunk(file, "IHDR", header);

        std::vector<uint8_t> raw;
        raw.reserve(size_t{image.height} * (size_t{image.width} * 3 + 1));
        for (uint32_t y = 0; y < image.height; ++y) {
            raw.push_back(0);
            for (uint32_t x = 0; x < image.width; ++x) {
                const Rgb& pixel = image.pixels[size_t{y} * image.width + x];
                raw.insert(raw.end(), {pixel.r, pixel.g, pixel.b});
            }
        }
        png_detail::PutChunk(file, "IDAT", png_detail::StoredZlib(raw));
        png_detail::PutChunk(file, "IEND", {});
        return static_cast<bool>(file);
    }

}  // namespace bicameral::bench
