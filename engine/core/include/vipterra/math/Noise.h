#pragma once
/**
 * @file Noise.h
 * @brief 确定性程序化噪声库（供无限体素世界、气候群系、洞穴与地形生成使用）
 * @details
 *  全部函数均为纯函数、线程安全、无全局可变状态，输入相同坐标与 seed 在 Win/macOS/Linux
 *  上产生完全一致的浮点输出：
 *   - Perlin2D / Perlin3D：经典梯度噪声，范围约 [-1, 1]
 *   - Simplex2D / Simplex3D：各向同性单纯形噪声，范围约 [-1, 1]
 *   - Fbm2D / Fbm3D：多倍频分形布朗运动（Fractal Brownian Motion）
 *   - Ridged3D：山脊分形噪声，适合峡谷/山脉与地形雕刻
 *   - Cellular2D：Voronoi 细胞噪声，适合群系分区与地表裂隙
 */

#include <cstdint>

namespace vipterra::Noise {

/// 二维经典梯度 Perlin 噪声（输出范围约 [-1, 1]）
float Perlin2D(float x, float y, std::uint32_t seed = 0) noexcept;

/// 三维经典梯度 Perlin 噪声（输出范围约 [-1, 1]）
float Perlin3D(float x, float y, float z, std::uint32_t seed = 0) noexcept;

/// 二维 Simplex 单纯形噪声（输出范围约 [-1, 1]）
float Simplex2D(float x, float y, std::uint32_t seed = 0) noexcept;

/// 三维 Simplex 单纯形噪声（输出范围约 [-1, 1]）
float Simplex3D(float x, float y, float z, std::uint32_t seed = 0) noexcept;

/// 二维分形布朗运动（fBm，归一化到 [-1, 1]）
float Fbm2D(
    float x,
    float y,
    int octaves = 4,
    float lacunarity = 2.0f,
    float gain = 0.5f,
    std::uint32_t seed = 0
) noexcept;

/// 三维分形布朗运动（fBm，归一化到 [-1, 1]，适合 3D 洞穴/浮岛密度场）
float Fbm3D(
    float x,
    float y,
    float z,
    int octaves = 4,
    float lacunarity = 2.0f,
    float gain = 0.5f,
    std::uint32_t seed = 0
) noexcept;

/// 三维山脊分形噪声（1 - |n|，输出范围 [0, 1]）
float Ridged3D(
    float x,
    float y,
    float z,
    int octaves = 4,
    float lacunarity = 2.0f,
    float gain = 0.5f,
    std::uint32_t seed = 0
) noexcept;

/// 二维 Voronoi 细胞噪声，返回最近特征点距离 F1，可选输出次近距离 F2
float Cellular2D(
    float x,
    float y,
    std::uint32_t seed = 0,
    float* outSecondDist = nullptr
) noexcept;

} // namespace vipterra::Noise
