/**
 * @file Noise.cpp
 * @brief 确定性程序化噪声库实现
 */

#include "vipterra/math/Noise.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace vipterra::Noise {
namespace {

inline int FastFloor(float x) noexcept {
    const int xi = static_cast<int>(x);
    return (x < static_cast<float>(xi)) ? (xi - 1) : xi;
}

inline float Fade(float t) noexcept {
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

inline float Lerp(float a, float b, float t) noexcept {
    return a + (b - a) * t;
}

// Murmur3 / SplitMix32 确定性整数格点哈希（避免共享置乱表，彻底支持任意 seed）
inline std::uint32_t Hash2(int x, int y, std::uint32_t seed) noexcept {
    std::uint32_t h = seed;
    h ^= static_cast<std::uint32_t>(x) * 0x27d4eb2du;
    h = (h ^ (h >> 15)) * 0x85ebca6bu;
    h ^= static_cast<std::uint32_t>(y) * 0x165667b1u;
    h = (h ^ (h >> 13)) * 0xc2b2ae35u;
    return h ^ (h >> 16);
}

inline std::uint32_t Hash3(int x, int y, int z, std::uint32_t seed) noexcept {
    std::uint32_t h = seed;
    h ^= static_cast<std::uint32_t>(x) * 0x27d4eb2du;
    h = (h ^ (h >> 15)) * 0x85ebca6bu;
    h ^= static_cast<std::uint32_t>(y) * 0x165667b1u;
    h = (h ^ (h >> 13)) * 0xc2b2ae35u;
    h ^= static_cast<std::uint32_t>(z) * 0x9e3779b1u;
    h = (h ^ (h >> 15)) * 0x85ebca6bu;
    return h ^ (h >> 16);
}

inline float Grad2(std::uint32_t hash, float x, float y) noexcept {
    const std::uint32_t h = hash & 7u;
    const float u = (h < 4u) ? x : y;
    const float v = (h < 4u) ? y : x;
    return ((h & 1u) ? -u : u) + ((h & 2u) ? -2.0f * v : 2.0f * v);
}

inline float Grad3(std::uint32_t hash, float x, float y, float z) noexcept {
    const std::uint32_t h = hash & 15u;
    const float u = (h < 8u) ? x : y;
    const float v = (h < 4u) ? y : ((h == 12u || h == 14u) ? x : z);
    return ((h & 1u) ? -u : u) + ((h & 2u) ? -v : v);
}

} // namespace

float Perlin2D(float x, float y, std::uint32_t seed) noexcept {
    const int x0 = FastFloor(x);
    const int y0 = FastFloor(y);
    const int x1 = x0 + 1;
    const int y1 = y0 + 1;

    const float fx = x - static_cast<float>(x0);
    const float fy = y - static_cast<float>(y0);
    const float u = Fade(fx);
    const float v = Fade(fy);

    const float n00 = Grad2(Hash2(x0, y0, seed), fx,        fy);
    const float n10 = Grad2(Hash2(x1, y0, seed), fx - 1.0f, fy);
    const float n01 = Grad2(Hash2(x0, y1, seed), fx,        fy - 1.0f);
    const float n11 = Grad2(Hash2(x1, y1, seed), fx - 1.0f, fy - 1.0f);

    const float res = Lerp(Lerp(n00, n10, u), Lerp(n01, n11, u), v) * 0.45f;
    return std::clamp(res, -1.0f, 1.0f);
}

float Perlin3D(float x, float y, float z, std::uint32_t seed) noexcept {
    const int x0 = FastFloor(x);
    const int y0 = FastFloor(y);
    const int z0 = FastFloor(z);
    const int x1 = x0 + 1;
    const int y1 = y0 + 1;
    const int z1 = z0 + 1;

    const float fx = x - static_cast<float>(x0);
    const float fy = y - static_cast<float>(y0);
    const float fz = z - static_cast<float>(z0);
    const float u = Fade(fx);
    const float v = Fade(fy);
    const float w = Fade(fz);

    const float n000 = Grad3(Hash3(x0, y0, z0, seed), fx,        fy,        fz);
    const float n100 = Grad3(Hash3(x1, y0, z0, seed), fx - 1.0f, fy,        fz);
    const float n010 = Grad3(Hash3(x0, y1, z0, seed), fx,        fy - 1.0f, fz);
    const float n110 = Grad3(Hash3(x1, y1, z0, seed), fx - 1.0f, fy - 1.0f, fz);
    const float n001 = Grad3(Hash3(x0, y0, z1, seed), fx,        fy,        fz - 1.0f);
    const float n101 = Grad3(Hash3(x1, y0, z1, seed), fx - 1.0f, fy,        fz - 1.0f);
    const float n011 = Grad3(Hash3(x0, y1, z1, seed), fx,        fy - 1.0f, fz - 1.0f);
    const float n111 = Grad3(Hash3(x1, y1, z1, seed), fx - 1.0f, fy - 1.0f, fz - 1.0f);

    const float nx00 = Lerp(n000, n100, u);
    const float nx10 = Lerp(n010, n110, u);
    const float nx01 = Lerp(n001, n101, u);
    const float nx11 = Lerp(n011, n111, u);

    const float nxy0 = Lerp(nx00, nx10, v);
    const float nxy1 = Lerp(nx01, nx11, v);
    return std::clamp(Lerp(nxy0, nxy1, w), -1.0f, 1.0f);
}

float Simplex2D(float x, float y, std::uint32_t seed) noexcept {
    constexpr float F2 = 0.366025403784f; // 0.5 * (sqrt(3) - 1)
    constexpr float G2 = 0.211324865405f; // (3 - sqrt(3)) / 6

    const float s = (x + y) * F2;
    const int i = FastFloor(x + s);
    const int j = FastFloor(y + s);
    const float t = static_cast<float>(i + j) * G2;

    const float x0 = x - (static_cast<float>(i) - t);
    const float y0 = y - (static_cast<float>(j) - t);

    const int i1 = (x0 > y0) ? 1 : 0;
    const int j1 = (x0 > y0) ? 0 : 1;

    const float x1 = x0 - static_cast<float>(i1) + G2;
    const float y1 = y0 - static_cast<float>(j1) + G2;
    const float x2 = x0 - 1.0f + 2.0f * G2;
    const float y2 = y0 - 1.0f + 2.0f * G2;

    auto contrib = [&](int cx, int cy, float dx, float dy) -> float {
        float t0 = 0.5f - dx * dx - dy * dy;
        if (t0 <= 0.0f) return 0.0f;
        t0 *= t0;
        return t0 * t0 * Grad2(Hash2(cx, cy, seed), dx, dy);
    };

    const float n = contrib(i, j, x0, y0)
                  + contrib(i + i1, j + j1, x1, y1)
                  + contrib(i + 1, j + 1, x2, y2);
    return std::clamp(n * 45.2f, -1.0f, 1.0f);
}

float Simplex3D(float x, float y, float z, std::uint32_t seed) noexcept {
    constexpr float F3 = 1.0f / 3.0f;
    constexpr float G3 = 1.0f / 6.0f;

    const float s = (x + y + z) * F3;
    const int i = FastFloor(x + s);
    const int j = FastFloor(y + s);
    const int k = FastFloor(z + s);
    const float t = static_cast<float>(i + j + k) * G3;

    const float x0 = x - (static_cast<float>(i) - t);
    const float y0 = y - (static_cast<float>(j) - t);
    const float z0 = z - (static_cast<float>(k) - t);

    int i1, j1, k1, i2, j2, k2;
    if (x0 >= y0) {
        if (y0 >= z0)      { i1=1; j1=0; k1=0; i2=1; j2=1; k2=0; }
        else if (x0 >= z0) { i1=1; j1=0; k1=0; i2=1; j2=0; k2=1; }
        else               { i1=0; j1=0; k1=1; i2=1; j2=0; k2=1; }
    } else {
        if (y0 < z0)       { i1=0; j1=0; k1=1; i2=0; j2=1; k2=1; }
        else if (x0 < z0)  { i1=0; j1=1; k1=0; i2=0; j2=1; k2=1; }
        else               { i1=0; j1=1; k1=0; i2=1; j2=1; k2=0; }
    }

    const float x1 = x0 - static_cast<float>(i1) + G3;
    const float y1 = y0 - static_cast<float>(j1) + G3;
    const float z1 = z0 - static_cast<float>(k1) + G3;
    const float x2 = x0 - static_cast<float>(i2) + 2.0f * G3;
    const float y2 = y0 - static_cast<float>(j2) + 2.0f * G3;
    const float z2 = z0 - static_cast<float>(k2) + 2.0f * G3;
    const float x3 = x0 - 1.0f + 3.0f * G3;
    const float y3 = y0 - 1.0f + 3.0f * G3;
    const float z3 = z0 - 1.0f + 3.0f * G3;

    auto contrib = [&](int cx, int cy, int cz, float dx, float dy, float dz) -> float {
        float c = 0.6f - dx * dx - dy * dy - dz * dz;
        if (c <= 0.0f) return 0.0f;
        c *= c;
        return c * c * Grad3(Hash3(cx, cy, cz, seed), dx, dy, dz);
    };

    const float n = contrib(i, j, k, x0, y0, z0)
                  + contrib(i + i1, j + j1, k + k1, x1, y1, z1)
                  + contrib(i + i2, j + j2, k + k2, x2, y2, z2)
                  + contrib(i + 1, j + 1, k + 1, x3, y3, z3);
    return std::clamp(n * 32.0f, -1.0f, 1.0f);
}

float Fbm2D(float x, float y, int octaves, float lacunarity, float gain, std::uint32_t seed) noexcept {
    octaves = std::max(1, octaves);
    float sum = 0.0f;
    float amp = 1.0f;
    float freq = 1.0f;
    float norm = 0.0f;
    for (int i = 0; i < octaves; ++i) {
        sum += amp * Perlin2D(x * freq, y * freq, seed + static_cast<std::uint32_t>(i) * 1013u);
        norm += amp;
        amp *= gain;
        freq *= lacunarity;
    }
    return (norm > 0.0f) ? (sum / norm) : 0.0f;
}

float Fbm3D(float x, float y, float z, int octaves, float lacunarity, float gain, std::uint32_t seed) noexcept {
    octaves = std::max(1, octaves);
    float sum = 0.0f;
    float amp = 1.0f;
    float freq = 1.0f;
    float norm = 0.0f;
    for (int i = 0; i < octaves; ++i) {
        sum += amp * Simplex3D(x * freq, y * freq, z * freq, seed + static_cast<std::uint32_t>(i) * 1013u);
        norm += amp;
        amp *= gain;
        freq *= lacunarity;
    }
    return (norm > 0.0f) ? (sum / norm) : 0.0f;
}

float Ridged3D(float x, float y, float z, int octaves, float lacunarity, float gain, std::uint32_t seed) noexcept {
    octaves = std::max(1, octaves);
    float sum = 0.0f;
    float amp = 0.5f;
    float freq = 1.0f;
    float norm = 0.0f;
    for (int i = 0; i < octaves; ++i) {
        const float n = Simplex3D(x * freq, y * freq, z * freq, seed + static_cast<std::uint32_t>(i) * 1619u);
        float r = 1.0f - std::fabs(n);
        r *= r;
        sum += r * amp;
        norm += amp;
        amp *= gain;
        freq *= lacunarity;
    }
    return std::clamp((norm > 0.0f) ? (sum / norm) : 0.0f, 0.0f, 1.0f);
}

float Cellular2D(float x, float y, std::uint32_t seed, float* outSecondDist) noexcept {
    const int xi = FastFloor(x);
    const int yi = FastFloor(y);
    float d1Sq = std::numeric_limits<float>::max();
    float d2Sq = std::numeric_limits<float>::max();

    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            const int cx = xi + dx;
            const int cy = yi + dy;
            const std::uint32_t h1 = Hash2(cx, cy, seed);
            const std::uint32_t h2 = Hash2(cx, cy, seed ^ 0x9e3779b9u);
            const float jx = static_cast<float>(cx) + static_cast<float>(h1 & 0xFFFFu) / 65535.0f;
            const float jy = static_cast<float>(cy) + static_cast<float>(h2 & 0xFFFFu) / 65535.0f;
            const float vx = jx - x;
            const float vy = jy - y;
            // 用平方距离比较极值，仅在 3x3 循环外做一次 sqrt
            const float dSq = vx * vx + vy * vy;
            if (dSq < d1Sq) {
                d2Sq = d1Sq;
                d1Sq = dSq;
            } else if (dSq < d2Sq) {
                d2Sq = dSq;
            }
        }
    }
    if (outSecondDist) *outSecondDist = std::sqrt(d2Sq);
    return std::sqrt(d1Sq);
}

} // namespace vipterra::Noise
