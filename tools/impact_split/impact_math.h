// impact_math.h — O-3 の試作(T-1413)の小さな算数: 3 次元のベクトルと、決まった種からの乱数。
// 道具なので double を使う(CLAUDE.md 原則 2)。同じ入力で同じ割れ方になるよう、乱数は全部ハッシュから引く(D-709)。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace bicameral::impact {

    struct Vec3 {
        double x = 0;
        double y = 0;
        double z = 0;
    };

    inline Vec3 operator+(Vec3 a, Vec3 b) {
        return {a.x + b.x, a.y + b.y, a.z + b.z};
    }
    inline Vec3 operator-(Vec3 a, Vec3 b) {
        return {a.x - b.x, a.y - b.y, a.z - b.z};
    }
    inline Vec3 operator*(Vec3 a, double s) {
        return {a.x * s, a.y * s, a.z * s};
    }
    inline double Dot(Vec3 a, Vec3 b) {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }
    inline Vec3 Cross(Vec3 a, Vec3 b) {
        return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    }
    inline double Length(Vec3 a) {
        return std::sqrt(Dot(a, a));
    }

    inline Vec3 Normalize(Vec3 a) {
        const double length = Length(a);
        if (length <= 0)
            return {};
        return a * (1.0 / length);
    }

    inline double Component(Vec3 a, int axis) {
        if (axis == 0)
            return a.x;
        if (axis == 1)
            return a.y;
        return a.z;
    }

    // --- 決まった種からの乱数(splitmix64) ---
    inline uint64_t Mix64(uint64_t value) {
        value += 0x9E3779B97F4A7C15ull;
        value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
        value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
        return value ^ (value >> 31);
    }

    inline uint64_t HashKey(uint64_t a, uint64_t b) {
        return Mix64(a ^ Mix64(b));
    }

    // [0, 1) の一様な値
    inline double Unit(uint64_t hash) {
        return static_cast<double>(hash >> 11) * (1.0 / 9007199254740992.0);
    }

    // 点と線分 ab の距離
    inline double DistanceToSegment(Vec3 point, Vec3 a, Vec3 b) {
        const Vec3 ab = b - a;
        const double lengthSquared = Dot(ab, ab);
        if (lengthSquared <= 0)
            return Length(point - a);

        const double t = std::clamp(Dot(point - a, ab) / lengthSquared, 0.0, 1.0);
        return Length(point - (a + ab * t));
    }

}  // namespace bicameral::impact
