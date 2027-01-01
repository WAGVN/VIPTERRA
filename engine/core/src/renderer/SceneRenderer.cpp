/**
 * @file SceneRenderer.cpp
 * @brief VIPTERRA 高性能前向 PBR 渲染管线完整实现
 * @details
 *  核心优化架构：
 *   - 44B GpuVertex 紧凑顶点格式 + ObjectSSBO / BoneSSBO + 16B PushConstants
 *   - 4 层 Texture2DArray CSM 级联阴影 + Hardware Compare PCF + 远景级联跳帧缓存
 *   - 紧凑渲染目标（R10G10B10A2 法线 / R8 SSAO / R11G11B10 HDR）+ 按需懒分配 + RenderScale + CAS 锐化
 *   - 自动静态实例化（>= 4 同材质实体合并）、TerrainPatch 视锥裁剪、Top-16 光源视锥优先裁剪
 *   - 惰性着色变体特化编译（VIPTERRA_SHADING_MODEL 0..3）与延迟 IBL Fallback 烘焙
 */

#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/animation/AnimationSystem.h"
#include "vipterra/asset/AssetPipeline.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/core/Profiler.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/rhi/ShaderCompiler.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <random>

namespace vipterra {

namespace {

constexpr std::uint32_t kNoSkinBoneBase = 0xFFFFFFFFu;
constexpr std::uint32_t kInitialObjectSsboCap = 256u;
constexpr std::uint32_t kInitialBoneSsboCap = 256u;
constexpr std::uint32_t kInitialAutoInstCap = 256u;

struct LightGpu {
    Vec4 positionType;
    Vec4 directionRange;
    Vec4 colorIntensity;
    Vec4 spotParams;
};

struct SceneUboData {
    Mat4 viewProj{1.0f};
    Mat4 view{1.0f};
    Mat4 proj{1.0f};
    Mat4 cascadeViewProj[4]{Mat4(1.0f), Mat4(1.0f), Mat4(1.0f), Mat4(1.0f)};
    Vec4 cascadeSplits{16.0f, 50.0f, 130.0f, 280.0f};
    Vec4 cameraPos{0.0f, 0.0f, 0.0f, 1.0f};
    Vec4 renderFlags{1.0f, 1.0f, 0.0f, 0.85f};
    Vec4 shadowParams{0.002f, 0.02f, 1.0f / 1024.0f, 0.0f};
    Vec4 screenParams{1.0f / 1280.0f, 1.0f / 720.0f, 1280.0f, 720.0f};
    Vec4 fogParams1{0.62f, 0.73f, 0.86f, 0.0f};
    Vec4 fogParams2{0.008f, 15.0f, 0.02f, 1.0f};
    Vec4 timeParams{0.0f, 1.0f, 1.0f, 0.3f};
    Vec4 voxelGrassTint{1.0f, 1.0f, 1.0f, 4.0f};
    Vec4 voxelLeavesTint{1.0f, 1.0f, 1.0f, 1.0f};
    LightGpu lights[16]{};
    Vec4 clusterParams{0.0f, 0.1f, 500.0f, 0.0f}; // x=enableClustered, y=near, z=far, w=clusterLightCount
};

struct ClusterCullUboData {
    Mat4 invProj{1.0f};
    Mat4 view{1.0f};
    Vec4 screenParams{1.0f / 1280.0f, 1.0f / 720.0f, 1280.0f, 720.0f};
    Vec4 zParams{0.1f, 500.0f, 0.0f, 64.0f};
};

struct TaaUboData {
    Mat4 invViewProj{1.0f};
    Mat4 prevViewProj{1.0f};
    Vec4 params{0.12f, 0.0f, 1.0f / 1280.0f, 1.0f / 720.0f};
};

constexpr std::uint32_t kClusterGridX = 16u;
constexpr std::uint32_t kClusterGridY = 9u;
constexpr std::uint32_t kClusterGridZ = 24u;
constexpr std::uint32_t kClusterCount = kClusterGridX * kClusterGridY * kClusterGridZ;
constexpr std::uint32_t kMaxLightsPerCluster = 64u;
constexpr std::uint32_t kMaxClusterLights = 256u;

/// 256x144 CPU Hi-Z 保守遮挡剔除器（Vulkan [0,1] 深度：较小值更近，测试对象 minZ > 遮挡体 maxZ 才剔除）
class CpuHiZCuller {
public:
    static constexpr int kW = 256;
    static constexpr int kH = 144;

    CpuHiZCuller() {
        int w = kW;
        int h = kH;
        while (true) {
            m_mips.push_back({w, h, std::vector<float>(static_cast<std::size_t>(w) * h, 1.0f)});
            if (w == 1 && h == 1) break;
            w = std::max(1, w / 2);
            h = std::max(1, h / 2);
        }
    }

    void BeginFrame(const Mat4& viewProj, const Vec3& camPos, float nearPlane) {
        m_viewProj = viewProj;
        m_camPos = camPos;
        m_nearPlane = nearPlane;
        std::fill(m_mips[0].depth.begin(), m_mips[0].depth.end(), 1.0f);
    }

    void RasterizeOccluderAabb(const AABB& box) {
        if (!box.valid) return;
        const Vec3 expandedMin = box.min - Vec3(0.5f);
        const Vec3 expandedMax = box.max + Vec3(0.5f);
        if (m_camPos.x >= expandedMin.x && m_camPos.x <= expandedMax.x &&
            m_camPos.y >= expandedMin.y && m_camPos.y <= expandedMax.y &&
            m_camPos.z >= expandedMin.z && m_camPos.z <= expandedMax.z) {
            return;
        }
        float minU = 1.0f, minV = 1.0f, maxU = 0.0f, maxV = 0.0f;
        float maxZ = 0.0f;
        for (int i = 0; i < 8; ++i) {
            const Vec3 c(
                (i & 1) ? box.max.x : box.min.x,
                (i & 2) ? box.max.y : box.min.y,
                (i & 4) ? box.max.z : box.min.z
            );
            const Vec4 clip = m_viewProj * Vec4(c, 1.0f);
            if (clip.w <= m_nearPlane) return; // 部分角点在近平面后方时不作为遮挡体（保守）
            const float invW = 1.0f / clip.w;
            const float u = (clip.x * invW) * 0.5f + 0.5f;
            const float v = (clip.y * invW) * 0.5f + 0.5f;
            const float z = std::clamp(clip.z * invW, 0.0f, 1.0f);
            minU = std::min(minU, u);
            maxU = std::max(maxU, u);
            minV = std::min(minV, v);
            maxV = std::max(maxV, v);
            maxZ = std::max(maxZ, z);
        }
        // 内缩 1 像素保证保守性，绝不因光栅化边界误差误剔除可见物体
        const int x0 = std::max(0, static_cast<int>(std::floor(minU * kW)) + 1);
        const int x1 = std::min(kW - 1, static_cast<int>(std::ceil(maxU * kW)) - 2);
        const int y0 = std::max(0, static_cast<int>(std::floor(minV * kH)) + 1);
        const int y1 = std::min(kH - 1, static_cast<int>(std::ceil(maxV * kH)) - 2);
        if (x0 > x1 || y0 > y1) return;

        auto& d0 = m_mips[0].depth;
        for (int y = y0; y <= y1; ++y) {
            float* row = d0.data() + static_cast<std::size_t>(y) * kW;
            for (int x = x0; x <= x1; ++x) {
                row[x] = std::min(row[x], maxZ);
            }
        }
    }

    void BuildPyramid() {
        for (std::size_t m = 1; m < m_mips.size(); ++m) {
            const auto& prev = m_mips[m - 1];
            auto& cur = m_mips[m];
            for (int y = 0; y < cur.h; ++y) {
                const int py0 = std::min(prev.h - 1, y * 2);
                const int pyEnd = (y == cur.h - 1) ? (prev.h - 1) : std::min(prev.h - 1, y * 2 + 1);
                for (int x = 0; x < cur.w; ++x) {
                    const int px0 = std::min(prev.w - 1, x * 2);
                    const int pxEnd = (x == cur.w - 1) ? (prev.w - 1) : std::min(prev.w - 1, x * 2 + 1);
                    float maxD = 0.0f;
                    for (int py = py0; py <= pyEnd; ++py) {
                        for (int px = px0; px <= pxEnd; ++px) {
                            maxD = std::max(maxD, prev.depth[static_cast<std::size_t>(py) * prev.w + px]);
                        }
                    }
                    cur.depth[static_cast<std::size_t>(y) * cur.w + x] = maxD;
                }
            }
        }
    }

    bool IsOccluded(const AABB& box) const {
        if (!box.valid) return false;
        const Vec3 expandedMin = box.min - Vec3(0.5f);
        const Vec3 expandedMax = box.max + Vec3(0.5f);
        if (m_camPos.x >= expandedMin.x && m_camPos.x <= expandedMax.x &&
            m_camPos.y >= expandedMin.y && m_camPos.y <= expandedMax.y &&
            m_camPos.z >= expandedMin.z && m_camPos.z <= expandedMax.z) {
            return false;
        }
        float minU = 1.0f, minV = 1.0f, maxU = 0.0f, maxV = 0.0f;
        float minZ = 1.0f;
        for (int i = 0; i < 8; ++i) {
            const Vec3 c(
                (i & 1) ? box.max.x : box.min.x,
                (i & 2) ? box.max.y : box.min.y,
                (i & 4) ? box.max.z : box.min.z
            );
            const Vec4 clip = m_viewProj * Vec4(c, 1.0f);
            if (clip.w <= m_nearPlane) return false;
            const float invW = 1.0f / clip.w;
            const float u = (clip.x * invW) * 0.5f + 0.5f;
            const float v = (clip.y * invW) * 0.5f + 0.5f;
            const float z = std::clamp(clip.z * invW, 0.0f, 1.0f);
            minU = std::min(minU, u);
            maxU = std::max(maxU, u);
            minV = std::min(minV, v);
            maxV = std::max(maxV, v);
            minZ = std::min(minZ, z);
        }
        minU = std::clamp(minU, 0.0f, 1.0f);
        maxU = std::clamp(maxU, 0.0f, 1.0f);
        minV = std::clamp(minV, 0.0f, 1.0f);
        maxV = std::clamp(maxV, 0.0f, 1.0f);
        const float pxSpan = std::max((maxU - minU) * kW, (maxV - minV) * kH);
        const std::size_t mipIdx = std::min(
            m_mips.size() - 1u,
            static_cast<std::size_t>(std::max(0, static_cast<int>(std::ceil(std::log2(std::max(pxSpan, 1.0f))))))
        );
        const auto& mip = m_mips[mipIdx];
        const int x0 = std::clamp(static_cast<int>(std::floor(minU * mip.w)), 0, mip.w - 1);
        const int x1 = std::clamp(static_cast<int>(std::floor(maxU * mip.w)), 0, mip.w - 1);
        const int y0 = std::clamp(static_cast<int>(std::floor(minV * mip.h)), 0, mip.h - 1);
        const int y1 = std::clamp(static_cast<int>(std::floor(maxV * mip.h)), 0, mip.h - 1);
        float maxOcclZ = 0.0f;
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                maxOcclZ = std::max(maxOcclZ, mip.depth[static_cast<std::size_t>(y) * mip.w + x]);
            }
        }
        return minZ > maxOcclZ + 1e-4f;
    }

private:
    struct MipLevel {
        int w = 1;
        int h = 1;
        std::vector<float> depth;
    };
    std::vector<MipLevel> m_mips;
    Mat4 m_viewProj{1.0f};
    Vec3 m_camPos{0.0f};
    float m_nearPlane = 0.1f;
};

struct ShadowSceneUboData {
    Mat4 cascadeViewProj[4]{Mat4(1.0f), Mat4(1.0f), Mat4(1.0f), Mat4(1.0f)};
    Vec4 timeParams{0.0f};
};

struct DepthNormalSceneUboData {
    Mat4 view{1.0f};
    Mat4 proj{1.0f};
    Mat4 viewProj{1.0f};
    Vec4 timeParams{0.0f};
};

struct SsaoUboData {
    Mat4 proj{1.0f};
    Mat4 invProj{1.0f};
    Vec4 samples[32]{};
    Vec4 params{0.65f, 0.025f, 1.6f, 16.0f};
    Vec4 noiseScale{160.0f, 90.0f, 640.0f, 360.0f};
    Vec4 projParams{0.0f}; // x = 1 透视快速线性 Z 重建 (y = -proj[3][2], z = proj[2][2]), 0 正交回退 invProj
};

struct BlurUboData {
    Vec4 texelSize{1.0f / 640.0f, 1.0f / 360.0f, 0.0f, 0.0f};
};

struct SkyboxUboData {
    Mat4 viewNoTranslation{1.0f};
    Mat4 proj{1.0f};
    Vec4 params{1.0f, 0.0f, 0.0f, 0.25f};
    Vec4 sunDir{0.45f, 0.82f, 0.35f, 0.0f};
    Vec4 zenithColor{0.18f, 0.44f, 0.88f, 0.45f};
    Vec4 horizonColor{0.68f, 0.82f, 0.96f, 0.02f};
    Vec4 groundColor{0.22f, 0.25f, 0.28f, 0.8f};
    Vec4 sunColor{1.0f, 0.95f, 0.84f, 1.0f};
};

struct BloomUboData {
    Vec4 texelMode{1.0f / 640.0f, 1.0f / 360.0f, 1.05f, 0.0f};
};

struct TonemapUboData {
    Vec4 params{0.95f, 0.0f, 2.2f, 0.25f};
    Vec4 screenTint{1.0f, 1.0f, 1.0f, 0.12f};
    Vec4 colorGrade{1.0f, 1.0f, 0.0f, 0.0f}; // z = sharpenStrength
};

struct ParticleUboData {
    Mat4 viewProj{1.0f};
    Vec4 params{0.0f};
};

struct UiCanvasUboData {
    Vec4 screenSize{1280.0f, 720.0f, 0.0f, 0.0f};
};

struct DebugUboData {
    Mat4 viewProj{1.0f};
};

struct Frustum6 {
    Vec4 planes[6]{}; // Ax + By + Cz + D >= 0 表示在视锥内
};

inline Vec4 NormalizePlane(const Vec4& p) noexcept {
    const float len = glm::length(Vec3(p));
    return (len > 1e-6f) ? (p / len) : p;
}

Frustum6 ExtractFrustum(const Mat4& vp) noexcept {
    Frustum6 f;
    const Vec4 r0(vp[0][0], vp[1][0], vp[2][0], vp[3][0]);
    const Vec4 r1(vp[0][1], vp[1][1], vp[2][1], vp[3][1]);
    const Vec4 r2(vp[0][2], vp[1][2], vp[2][2], vp[3][2]);
    const Vec4 r3(vp[0][3], vp[1][3], vp[2][3], vp[3][3]);
    f.planes[0] = NormalizePlane(r3 + r0); // Left
    f.planes[1] = NormalizePlane(r3 - r0); // Right
    f.planes[2] = NormalizePlane(r3 + r1); // Bottom
    f.planes[3] = NormalizePlane(r3 - r1); // Top
    f.planes[4] = NormalizePlane(r2);      // Near (Vulkan [0, 1])
    f.planes[5] = NormalizePlane(r3 - r2); // Far
    return f;
}

AABB TransformAabb(const AABB& local, const Mat4& m) noexcept {
    if (!local.valid) return AABB{};
    const Vec3 center = (local.min + local.max) * 0.5f;
    const Vec3 extents = (local.max - local.min) * 0.5f;
    const Vec3 wc = Vec3(m * Vec4(center, 1.0f));
    const Vec3 ax = glm::abs(Vec3(m[0]));
    const Vec3 ay = glm::abs(Vec3(m[1]));
    const Vec3 az = glm::abs(Vec3(m[2]));
    const Vec3 we = ax * extents.x + ay * extents.y + az * extents.z;
    AABB out;
    out.min = wc - we;
    out.max = wc + we;
    out.valid = true;
    return out;
}

bool AabbInFrustum(const Frustum6& f, const AABB& box) noexcept {
    if (!box.valid) return true;
    for (int i = 0; i < 6; ++i) {
        const Vec4& pl = f.planes[i];
        const Vec3 pv(
            (pl.x >= 0.0f) ? box.max.x : box.min.x,
            (pl.y >= 0.0f) ? box.max.y : box.min.y,
            (pl.z >= 0.0f) ? box.max.z : box.min.z
        );
        if (glm::dot(Vec3(pl), pv) + pl.w < 0.0f) return false;
    }
    return true;
}

bool SphereInFrustum(const Frustum6& f, const Vec3& center, float radius) noexcept {
    for (int i = 0; i < 6; ++i) {
        if (glm::dot(Vec3(f.planes[i]), center) + f.planes[i].w < -radius) return false;
    }
    return true;
}

std::uint64_t HashMaterialUniformTail(const void* data, std::size_t sizeBytes) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t i = 0; i < sizeBytes; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/// 生成供 CPU 线性化 sRGB 降采样 Mipmap 使用的 256 项查找表
/// 将 80 字节 CPU 顶点压缩打包至 44 字节紧凑 GPU 顶点
template <typename GpuVertT>
void PackVerticesToGpu(const std::vector<Vertex>& src, std::vector<GpuVertT>& dst) {
    dst.resize(src.size());
    for (std::size_t i = 0; i < src.size(); ++i) {
        const Vertex& v = src[i];
        GpuVertT& g = dst[i];
        g.position[0] = v.position.x;
        g.position[1] = v.position.y;
        g.position[2] = v.position.z;

        g.normal[0] = static_cast<std::int16_t>(std::lround(std::clamp(v.normal.x, -1.0f, 1.0f) * 32767.0f));
        g.normal[1] = static_cast<std::int16_t>(std::lround(std::clamp(v.normal.y, -1.0f, 1.0f) * 32767.0f));
        g.normal[2] = static_cast<std::int16_t>(std::lround(std::clamp(v.normal.z, -1.0f, 1.0f) * 32767.0f));
        g.normal[3] = 0;

        g.texCoord[0] = v.texCoord.x;
        g.texCoord[1] = v.texCoord.y;

        g.tangent[0] = static_cast<std::int8_t>(std::lround(std::clamp(v.tangent.x, -1.0f, 1.0f) * 127.0f));
        g.tangent[1] = static_cast<std::int8_t>(std::lround(std::clamp(v.tangent.y, -1.0f, 1.0f) * 127.0f));
        g.tangent[2] = static_cast<std::int8_t>(std::lround(std::clamp(v.tangent.z, -1.0f, 1.0f) * 127.0f));
        g.tangent[3] = static_cast<std::int8_t>(std::lround(std::clamp(v.tangent.w, -1.0f, 1.0f) * 127.0f));

        g.joints[0] = static_cast<std::uint8_t>(std::min<std::uint32_t>(v.joints.x, 255u));
        g.joints[1] = static_cast<std::uint8_t>(std::min<std::uint32_t>(v.joints.y, 255u));
        g.joints[2] = static_cast<std::uint8_t>(std::min<std::uint32_t>(v.joints.z, 255u));
        g.joints[3] = static_cast<std::uint8_t>(std::min<std::uint32_t>(v.joints.w, 255u));

        g.weights[0] = static_cast<std::uint8_t>(std::lround(std::clamp(v.weights.x, 0.0f, 1.0f) * 255.0f));
        g.weights[1] = static_cast<std::uint8_t>(std::lround(std::clamp(v.weights.y, 0.0f, 1.0f) * 255.0f));
        g.weights[2] = static_cast<std::uint8_t>(std::lround(std::clamp(v.weights.z, 0.0f, 1.0f) * 255.0f));
        g.weights[3] = static_cast<std::uint8_t>(std::lround(std::clamp(v.weights.w, 0.0f, 1.0f) * 255.0f));

        g.color[0] = static_cast<std::uint8_t>(std::lround(std::clamp(v.color.r, 0.0f, 1.0f) * 255.0f));
        g.color[1] = static_cast<std::uint8_t>(std::lround(std::clamp(v.color.g, 0.0f, 1.0f) * 255.0f));
        g.color[2] = static_cast<std::uint8_t>(std::lround(std::clamp(v.color.b, 0.0f, 1.0f) * 255.0f));
        g.color[3] = static_cast<std::uint8_t>(std::lround(std::clamp(v.color.a, 0.0f, 1.0f) * 255.0f));
    }
}

bool SupportsRenderTargetFormat(nvrhi::IDevice* device, nvrhi::Format fmt, bool needBlend) {
    if (!device) return false;
    auto req = nvrhi::FormatSupport::Texture | nvrhi::FormatSupport::RenderTarget | nvrhi::FormatSupport::ShaderSample;
    if (needBlend) req = req | nvrhi::FormatSupport::Blendable;
    return (device->queryFormatSupport(fmt) & req) == req;
}

} // namespace

SceneRenderer::~SceneRenderer() {
    Shutdown();
}

Mat4 SceneRenderer::BuildVulkanPerspective(float fovDegrees, float aspect, float nearPlane, float farPlane) {
    // NVRHI Vulkan 使用 VKViewportWithDXCoords（负视口高度），直接返回标准右手系透视矩阵
    return glm::perspectiveRH_ZO(glm::radians(fovDegrees), std::max(aspect, 0.01f), nearPlane, farPlane);
}

Mat4 SceneRenderer::BuildVulkanOrtho(float left, float right, float bottom, float top, float nearPlane, float farPlane) {
    return glm::orthoRH_ZO(left, right, bottom, top, nearPlane, farPlane);
}

bool SceneRenderer::Initialize(VulkanContext* context, AssetManager* assets, std::uint32_t width, std::uint32_t height) {
    if (m_initialized) return true;
    if (!context || !context->GetDevice() || !assets) return false;

    m_context = context;
    m_device = context->GetDevice();
    m_assets = assets;

    m_outputWidth = std::max(1u, width);
    m_outputHeight = std::max(1u, height);
    m_effectiveRenderScale = std::clamp(m_settings.renderScale, 0.5f, 1.0f);
    m_sceneWidth = std::max(2u, (static_cast<std::uint32_t>(std::lround(m_outputWidth * m_effectiveRenderScale)) + 1u) & ~1u);
    m_sceneHeight = std::max(2u, (static_cast<std::uint32_t>(std::lround(m_outputHeight * m_effectiveRenderScale)) + 1u) & ~1u);
    m_shadowResolution = m_settings.shadowMapResolution;

    // 探测硬件紧凑渲染目标格式并回退保底
    m_hdrFormat = SupportsRenderTargetFormat(m_device, nvrhi::Format::R11G11B10_FLOAT, true)
        ? nvrhi::Format::R11G11B10_FLOAT
        : nvrhi::Format::RGBA16_FLOAT;
    m_normalFormat = SupportsRenderTargetFormat(m_device, nvrhi::Format::R10G10B10A2_UNORM, false)
        ? nvrhi::Format::R10G10B10A2_UNORM
        : nvrhi::Format::RGBA16_FLOAT;
    m_ssaoFormat = SupportsRenderTargetFormat(m_device, nvrhi::Format::R8_UNORM, false)
        ? nvrhi::Format::R8_UNORM
        : nvrhi::Format::R16_FLOAT;

    if (!CreateSamplersAndDefaults()) return false;
    if (!CreateSsaoKernelAndNoise()) return false;
    if (!CreatePipelines()) return false;
    if (!CreateShadowTarget(m_shadowResolution)) return false;
    if (!CreateOutputTargets(m_outputWidth, m_outputHeight)) return false;
    if (!CreateSceneTargets(m_sceneWidth, m_sceneHeight)) return false;

    if (!m_iblBaker.Initialize(m_device)) {
        VIPTERRA_LOG_ERROR("SceneRenderer", "Failed to initialize IblBaker");
        return false;
    }

    // 预分配 3 帧环 ObjectSSBO / BoneSSBO / AutoInstance 缓冲（禁止传空指针给 StructuredBuffer_SRV）
    ObjectGpuData dummyObj{};
    Mat4 identityBone(1.0f);
    EnsureUploadCmdOpen();
    for (std::size_t s = 0; s < kFrameRingCount; ++s) {
        if (!EnsureObjectSsboCapacity(s, kInitialObjectSsboCap)) return false;
        if (!EnsureBoneSsboCapacity(s, kInitialBoneSsboCap)) return false;
        if (!EnsureAutoInstanceBufferCapacity(s, kInitialAutoInstCap)) return false;
        m_uploadCmd->writeBuffer(m_objectSsbo[s], &dummyObj, sizeof(dummyObj));
        m_uploadCmd->writeBuffer(m_boneSsbo[s], &identityBone, sizeof(identityBone));
    }
    FlushUploadCmd();

    m_initialized = true;
    VIPTERRA_LOG_INFO("SceneRenderer", "Initialized (", m_outputWidth, "x", m_outputHeight,
                     ", HDR=", (m_hdrFormat == nvrhi::Format::R11G11B10_FLOAT ? "R11G11B10F" : "RGBA16F"),
                     ", Nrm=", (m_normalFormat == nvrhi::Format::R10G10B10A2_UNORM ? "R10G10B10A2" : "RGBA16F"), ")");
    return true;
}

bool SceneRenderer::CreateSamplersAndDefaults() {
    auto clampDesc = nvrhi::SamplerDesc().setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Clamp);
    m_linearClampSampler = m_device->createSampler(clampDesc);

    auto repeatDesc = nvrhi::SamplerDesc().setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
    repeatDesc.maxAnisotropy = 4.0f;
    m_linearRepeatSampler = m_device->createSampler(repeatDesc);

    auto nearestClampDesc = nvrhi::SamplerDesc().setAllFilters(false).setAllAddressModes(nvrhi::SamplerAddressMode::Clamp);
    m_nearestClampSampler = m_device->createSampler(nearestClampDesc);

    auto nearestDesc = nvrhi::SamplerDesc().setAllFilters(false).setAllAddressModes(nvrhi::SamplerAddressMode::Wrap);
    m_nearestRepeatSampler = m_device->createSampler(nearestDesc);

    // 硬件 2x2 双线性 Compare PCF 采样器（Texture2DArrayShadow）
    auto shadowDesc = nvrhi::SamplerDesc()
        .setAllFilters(true)
        .setAllAddressModes(nvrhi::SamplerAddressMode::ClampToBorder)
        .setBorderColor(nvrhi::Color(1.0f, 1.0f, 1.0f, 1.0f))
        .setReductionType(nvrhi::SamplerReductionType::Comparison);
    m_shadowSampler = m_device->createSampler(shadowDesc);

    auto make1x1Tex = [&](std::uint32_t rgba, const char* name) {
        nvrhi::TextureDesc td;
        td.width = 1;
        td.height = 1;
        td.format = nvrhi::Format::RGBA8_UNORM;
        td.isShaderResource = true;
        td.initialState = nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.debugName = name;
        auto tex = m_device->createTexture(td);
        EnsureUploadCmdOpen();
        m_uploadCmd->writeTexture(tex, 0, 0, &rgba, 4);
        return tex;
    };

    m_whiteTex = make1x1Tex(0xFFFFFFFFu, "DefaultWhite1x1");
    m_flatNormalTex = make1x1Tex(0xFFFF8080u, "DefaultNormal1x1"); // (128,128,255,255) -> (0,0,+1)
    m_blackTex = make1x1Tex(0xFF000000u, "DefaultBlack1x1");
    FlushUploadCmd();

    return m_linearClampSampler && m_linearRepeatSampler && m_nearestClampSampler && m_nearestRepeatSampler && m_shadowSampler &&
           m_whiteTex && m_flatNormalTex && m_blackTex;
}

bool SceneRenderer::CreateSsaoKernelAndNoise() {
    std::mt19937 rng(2026u);
    std::uniform_real_distribution<float> dist01(0.0f, 1.0f);
    for (int i = 0; i < 32; ++i) {
        Vec3 sample(dist01(rng) * 2.0f - 1.0f, dist01(rng) * 2.0f - 1.0f, dist01(rng));
        sample = glm::normalize(sample);
        sample *= dist01(rng);
        float scale = static_cast<float>(i) / 32.0f;
        scale = 0.1f + 0.9f * (scale * scale);
        m_ssaoKernel[i] = Vec4(sample * scale, 0.0f);
    }

    std::array<std::uint8_t, 16 * 4> noisePixels{};
    for (int i = 0; i < 16; ++i) {
        Vec3 n(dist01(rng) * 2.0f - 1.0f, dist01(rng) * 2.0f - 1.0f, 0.0f);
        n = glm::normalize(n) * 0.5f + 0.5f;
        noisePixels[i * 4 + 0] = static_cast<std::uint8_t>(n.x * 255.0f);
        noisePixels[i * 4 + 1] = static_cast<std::uint8_t>(n.y * 255.0f);
        noisePixels[i * 4 + 2] = 0;
        noisePixels[i * 4 + 3] = 255;
    }

    nvrhi::TextureDesc td;
    td.width = 4;
    td.height = 4;
    td.format = nvrhi::Format::RGBA8_UNORM;
    td.isShaderResource = true;
    td.initialState = nvrhi::ResourceStates::ShaderResource;
    td.keepInitialState = true;
    td.debugName = "SSAO_Noise4x4";
    m_ssaoNoiseTex = m_device->createTexture(td);
    EnsureUploadCmdOpen();
    m_uploadCmd->writeTexture(m_ssaoNoiseTex, 0, 0, noisePixels.data(), 16);
    FlushUploadCmd();
    return m_ssaoNoiseTex != nullptr;
}

bool SceneRenderer::CreatePipelines() {
    auto createConstBuf = [&](std::size_t bytes, const char* name) {
        nvrhi::BufferDesc bd;
        bd.byteSize = bytes;
        bd.isConstantBuffer = true;
        bd.isVolatile = true;
        bd.maxVersions = 128;
        bd.debugName = name;
        return m_device->createBuffer(bd);
    };

    m_shadowUbo = createConstBuf(sizeof(ShadowSceneUboData), "ShadowSceneUBO");
    m_depthNormalUbo = createConstBuf(sizeof(DepthNormalSceneUboData), "DepthNormalSceneUBO");
    m_terrainUbo = createConstBuf(sizeof(TerrainObjUboData), "TerrainObjUBO");
    m_sceneUbo = createConstBuf(sizeof(SceneUboData), "SceneUBO");
    m_clusterCullUbo = createConstBuf(sizeof(ClusterCullUboData), "ClusterCullUBO");
    m_taaUbo = createConstBuf(sizeof(TaaUboData), "TaaUBO");
    m_ssaoUbo = createConstBuf(sizeof(SsaoUboData), "SsaoUBO");
    m_blurUbo = createConstBuf(sizeof(BlurUboData), "BlurUBO");
    m_skyboxUbo = createConstBuf(sizeof(SkyboxUboData), "SkyboxUBO");
    m_bloomUbo = createConstBuf(sizeof(BloomUboData), "BloomUBO");
    m_tonemapUbo = createConstBuf(sizeof(TonemapUboData), "TonemapUBO");
    {
        nvrhi::BufferDesc bd;
        bd.byteSize = sizeof(ParticleUboData);
        bd.isConstantBuffer = true;
        bd.isVolatile = true;
        bd.maxVersions = 512;
        bd.debugName = "ParticleUBO";
        m_particleUbo = m_device->createBuffer(bd);

        bd.byteSize = sizeof(UiCanvasUboData);
        bd.maxVersions = 1024;
        bd.debugName = "UiCanvasUBO";
        m_uiUbo = m_device->createBuffer(bd);
    }
    m_debugUbo = createConstBuf(sizeof(DebugUboData), "DebugUBO");

    // 1. 44 字节紧凑 GpuVertex 输入布局
    const std::array<nvrhi::VertexAttributeDesc, 7> meshAttrs = {{
        {"POSITION", nvrhi::Format::RGB32_FLOAT,  1, 0, offsetof(GpuVertex, position), sizeof(GpuVertex), false},
        {"NORMAL",   nvrhi::Format::RGBA16_SNORM, 1, 0, offsetof(GpuVertex, normal),   sizeof(GpuVertex), false},
        {"TEXCOORD", nvrhi::Format::RG32_FLOAT,   1, 0, offsetof(GpuVertex, texCoord), sizeof(GpuVertex), false},
        {"TANGENT",  nvrhi::Format::RGBA8_SNORM,  1, 0, offsetof(GpuVertex, tangent),  sizeof(GpuVertex), false},
        {"JOINTS",   nvrhi::Format::RGBA8_UINT,   1, 0, offsetof(GpuVertex, joints),   sizeof(GpuVertex), false},
        {"WEIGHTS",  nvrhi::Format::RGBA8_UNORM,  1, 0, offsetof(GpuVertex, weights),  sizeof(GpuVertex), false},
        {"COLOR",    nvrhi::Format::RGBA8_UNORM,  1, 0, offsetof(GpuVertex, color),    sizeof(GpuVertex), false},
    }};
    m_meshInputLayout = m_device->createInputLayout(meshAttrs.data(), static_cast<std::uint32_t>(meshAttrs.size()));

    const std::array<nvrhi::VertexAttributeDesc, 12> instAttrs = {{
        {"POSITION",   nvrhi::Format::RGB32_FLOAT,  1, 0, offsetof(GpuVertex, position), sizeof(GpuVertex), false},
        {"NORMAL",     nvrhi::Format::RGBA16_SNORM, 1, 0, offsetof(GpuVertex, normal),   sizeof(GpuVertex), false},
        {"TEXCOORD",   nvrhi::Format::RG32_FLOAT,   1, 0, offsetof(GpuVertex, texCoord), sizeof(GpuVertex), false},
        {"TANGENT",    nvrhi::Format::RGBA8_SNORM,  1, 0, offsetof(GpuVertex, tangent),  sizeof(GpuVertex), false},
        {"JOINTS",     nvrhi::Format::RGBA8_UINT,   1, 0, offsetof(GpuVertex, joints),   sizeof(GpuVertex), false},
        {"WEIGHTS",    nvrhi::Format::RGBA8_UNORM,  1, 0, offsetof(GpuVertex, weights),  sizeof(GpuVertex), false},
        {"COLOR",      nvrhi::Format::RGBA8_UNORM,  1, 0, offsetof(GpuVertex, color),    sizeof(GpuVertex), false},
        {"INST_COL0",  nvrhi::Format::RGBA32_FLOAT, 1, 1, 0,  sizeof(InstanceGpuData), true},
        {"INST_COL1",  nvrhi::Format::RGBA32_FLOAT, 1, 1, 16, sizeof(InstanceGpuData), true},
        {"INST_COL2",  nvrhi::Format::RGBA32_FLOAT, 1, 1, 32, sizeof(InstanceGpuData), true},
        {"INST_COL3",  nvrhi::Format::RGBA32_FLOAT, 1, 1, 48, sizeof(InstanceGpuData), true},
        {"INST_COLOR", nvrhi::Format::RGBA32_FLOAT, 1, 1, 64, sizeof(InstanceGpuData), true},
    }};
    m_instancedInputLayout = m_device->createInputLayout(instAttrs.data(), static_cast<std::uint32_t>(instAttrs.size()));

    nvrhi::VertexAttributeDesc posAttr{"POSITION", nvrhi::Format::RGB32_FLOAT, 1, 0, offsetof(GpuVertex, position), sizeof(GpuVertex), false};
    m_posOnlyInputLayout = m_device->createInputLayout(&posAttr, 1);

    const std::array<nvrhi::VertexAttributeDesc, 2> debugAttrs = {{
        {"POSITION", nvrhi::Format::RGB32_FLOAT,  1, 0, offsetof(DebugVertex, position), sizeof(DebugVertex), false},
        {"COLOR",    nvrhi::Format::RGBA32_FLOAT, 1, 0, offsetof(DebugVertex, color),    sizeof(DebugVertex), false},
    }};
    m_debugInputLayout = m_device->createInputLayout(debugAttrs.data(), static_cast<std::uint32_t>(debugAttrs.size()));

    const std::array<nvrhi::VertexAttributeDesc, 3> partAttrs = {{
        {"POSITION", nvrhi::Format::RGB32_FLOAT,  1, 0, offsetof(ParticleVertex, position), sizeof(ParticleVertex), false},
        {"TEXCOORD", nvrhi::Format::RG32_FLOAT,   1, 0, offsetof(ParticleVertex, texCoord), sizeof(ParticleVertex), false},
        {"COLOR",    nvrhi::Format::RGBA32_FLOAT, 1, 0, offsetof(ParticleVertex, color),    sizeof(ParticleVertex), false},
    }};
    m_particleInputLayout = m_device->createInputLayout(partAttrs.data(), static_cast<std::uint32_t>(partAttrs.size()));

    const std::array<nvrhi::VertexAttributeDesc, 3> uiAttrs = {{
        {"POSITION", nvrhi::Format::RG32_FLOAT,   1, 0, offsetof(UiVertex, posPx), sizeof(UiVertex), false},
        {"TEXCOORD", nvrhi::Format::RG32_FLOAT,   1, 0, offsetof(UiVertex, uv),    sizeof(UiVertex), false},
        {"COLOR",    nvrhi::Format::RGBA32_FLOAT, 1, 0, offsetof(UiVertex, color), sizeof(UiVertex), false},
    }};
    m_uiInputLayout = m_device->createInputLayout(uiAttrs.data(), static_cast<std::uint32_t>(uiAttrs.size()));

    // 2. 绑定布局（严格使用 ZeroVulkanBindingOffsets + setRegisterSpaceAndDescriptorSet）
    m_shadowLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Vertex)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::PushConstants(15, sizeof(DrawPushConstants)))
    );

    m_depthNormalLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::PushConstants(15, sizeof(DrawPushConstants)))
    );

    m_pbrSceneLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Sampler(2))
            .addItem(nvrhi::BindingLayoutItem::Sampler(3))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(6))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(7))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(8))
            .addItem(nvrhi::BindingLayoutItem::Sampler(9))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(10))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(11))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(12))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(13))
            .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(14))
            .addItem(nvrhi::BindingLayoutItem::PushConstants(15, sizeof(DrawPushConstants)))
    );

    // 预分配 Clustered Forward+ 缓冲（即使未启用也始终保持有效绑定，杜绝验证层报错）
    {
        for (std::size_t s = 0; s < kFrameRingCount; ++s) {
            nvrhi::BufferDesc lbd;
            lbd.byteSize = kMaxClusterLights * sizeof(LightGpu);
            lbd.structStride = sizeof(LightGpu);
            lbd.initialState = nvrhi::ResourceStates::ShaderResource;
            lbd.keepInitialState = true;
            lbd.debugName = "ClusterLightData";
            m_clusterLightBuffer[s] = m_device->createBuffer(lbd);
        }

        nvrhi::BufferDesc gbd;
        gbd.byteSize = kClusterCount * sizeof(std::uint32_t) * 2u;
        gbd.structStride = sizeof(std::uint32_t) * 2u;
        gbd.canHaveUAVs = true;
        gbd.initialState = nvrhi::ResourceStates::ShaderResource;
        gbd.keepInitialState = true;
        gbd.debugName = "ClusterLightGrid";
        m_clusterGridBuffer = m_device->createBuffer(gbd);

        nvrhi::BufferDesc ibd;
        ibd.byteSize = kClusterCount * kMaxLightsPerCluster * sizeof(std::uint32_t);
        ibd.structStride = sizeof(std::uint32_t);
        ibd.canHaveUAVs = true;
        ibd.initialState = nvrhi::ResourceStates::ShaderResource;
        ibd.keepInitialState = true;
        ibd.debugName = "ClusterLightIndices";
        m_clusterIndexBuffer = m_device->createBuffer(ibd);
    }

    m_pbrObjectLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Pixel)
            .setRegisterSpaceAndDescriptorSet(1)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::Sampler(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
    );

    m_terrainObjectLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(1)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
    );

    m_ssaoLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Sampler(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
    );

    m_ssaoBlurLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
    );

    m_skyboxLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
    );

    m_bloomLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
    );

    m_tonemapLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
    );

    m_blitLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Pixel)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::Sampler(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::PushConstants(0, 16))
    );

    m_particleLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
    );

    m_uiLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Sampler(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
    );

    m_debugLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Vertex)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
    );

    // 3. 编译核心常驻着色器（Toon/Unlit/Water/Outline/Terrain/Instanced/SSAO/Bloom 均按需懒编译）
    m_shadowVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/shadow_depth.vert", ShaderStage::Vertex);
    m_shadowPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/shadow_depth.frag", ShaderStage::Fragment);
    m_depthNormalVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/depth_normal.vert", ShaderStage::Vertex);
    m_depthNormalPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/depth_normal.frag", ShaderStage::Fragment);
    m_pbrVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/pbr_forward.vert", ShaderStage::Vertex);
    m_pbrFragShaders[0] = ShaderCompiler::CreateShaderFromFile(
        m_device, "engine://shaders/pbr_forward.frag", ShaderStage::Fragment, {"VIPTERRA_SHADING_MODEL=0"}
    );

    auto skyboxVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/skybox.vert", ShaderStage::Vertex);
    auto skyboxPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/skybox.frag", ShaderStage::Fragment);
    m_fullscreenVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/fullscreen.vert", ShaderStage::Vertex);
    m_tonemapPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/tonemap.frag", ShaderStage::Fragment);
    m_blitPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/blit.frag", ShaderStage::Fragment);
    auto particleVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/particle.vert", ShaderStage::Vertex);
    auto particlePS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/particle.frag", ShaderStage::Fragment);
    m_uiVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/ui_canvas.vert", ShaderStage::Vertex);
    m_uiPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/ui_canvas.frag", ShaderStage::Fragment);
    auto debugVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/debug_line.vert", ShaderStage::Vertex);
    auto debugPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/debug_line.frag", ShaderStage::Fragment);

    if (!m_shadowVS || !m_shadowPS || !m_depthNormalVS || !m_depthNormalPS ||
        !m_pbrVS || !m_pbrFragShaders[0] || !skyboxVS || !skyboxPS ||
        !m_fullscreenVS || !m_tonemapPS || !m_blitPS || !particleVS || !particlePS ||
        !m_uiVS || !m_uiPS || !debugVS || !debugPS) {
        VIPTERRA_LOG_ERROR("SceneRenderer", "Core shader compilation failed");
        return false;
    }

    // Shadow Pipeline
    {
        nvrhi::FramebufferInfo fbInfo;
        fbInfo.depthFormat = nvrhi::Format::D32;
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = m_shadowVS;
        pso.PS = m_shadowPS;
        pso.inputLayout = m_meshInputLayout;
        pso.bindingLayouts = {m_shadowLayout};
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Front;
        pso.renderState.rasterState.frontCounterClockwise = true;
        pso.renderState.rasterState.depthBias = 1200;
        pso.renderState.rasterState.slopeScaledDepthBias = 2.0f;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = true;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        m_shadowPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        m_shadowDoubleSidedPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    }

    // Depth-Normal Pipeline
    {
        nvrhi::FramebufferInfo fbInfo;
        fbInfo.addColorFormat(m_normalFormat);
        fbInfo.depthFormat = nvrhi::Format::D32;
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = m_depthNormalVS;
        pso.PS = m_depthNormalPS;
        pso.inputLayout = m_meshInputLayout;
        pso.bindingLayouts = {m_depthNormalLayout};
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Back;
        pso.renderState.rasterState.frontCounterClockwise = true;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = true;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        m_depthNormalPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        m_depthNormalDoubleSidedPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    }

    // PBR (ShadingModel 0) 3 变体预创建
    for (int b = 0; b < 3; ++b) {
        if (!GetOrCreatePbrPipeline(0, b, false)) return false;
    }

    // Skybox Pipeline
    {
        nvrhi::FramebufferInfo fbInfo;
        fbInfo.addColorFormat(m_hdrFormat);
        fbInfo.depthFormat = nvrhi::Format::D32;
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = skyboxVS;
        pso.PS = skyboxPS;
        pso.inputLayout = m_posOnlyInputLayout;
        pso.bindingLayouts = {m_skyboxLayout};
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        m_skyboxPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    }

    // Tonemap Pipeline
    {
        nvrhi::FramebufferInfo fbInfo;
        fbInfo.addColorFormat(nvrhi::Format::RGBA8_UNORM);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = m_fullscreenVS;
        pso.PS = m_tonemapPS;
        pso.bindingLayouts = {m_tonemapLayout};
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = false;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        m_tonemapPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    }

    // Particle Pipelines (Alpha & Additive)
    {
        nvrhi::FramebufferInfo fbInfo;
        fbInfo.addColorFormat(m_hdrFormat);
        fbInfo.depthFormat = nvrhi::Format::D32;
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = particleVS;
        pso.PS = particlePS;
        pso.inputLayout = m_particleInputLayout;
        pso.bindingLayouts = {m_particleLayout};
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        pso.renderState.blendState.targets[0]
            .setBlendEnable(true)
            .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
            .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha)
            .setSrcBlendAlpha(nvrhi::BlendFactor::One)
            .setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);
        m_particleAlphaPipeline = m_device->createGraphicsPipeline(pso, fbInfo);

        pso.renderState.blendState.targets[0]
            .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
            .setDestBlend(nvrhi::BlendFactor::One)
            .setSrcBlendAlpha(nvrhi::BlendFactor::One)
            .setDestBlendAlpha(nvrhi::BlendFactor::One);
        m_particleAddPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    }

    // UiCanvas Pipeline
    {
        nvrhi::FramebufferInfo fbInfo;
        fbInfo.addColorFormat(nvrhi::Format::RGBA8_UNORM);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = m_uiVS;
        pso.PS = m_uiPS;
        pso.inputLayout = m_uiInputLayout;
        pso.bindingLayouts = {m_uiLayout};
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = false;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        pso.renderState.blendState.targets[0]
            .setBlendEnable(true)
            .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
            .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha)
            .setSrcBlendAlpha(nvrhi::BlendFactor::One)
            .setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);
        m_uiPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    }

    // DebugDraw Pipelines
    {
        nvrhi::FramebufferInfo fbInfo;
        fbInfo.addColorFormat(m_hdrFormat);
        fbInfo.depthFormat = nvrhi::Format::D32;
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = debugVS;
        pso.PS = debugPS;
        pso.primType = nvrhi::PrimitiveType::LineList;
        pso.inputLayout = m_debugInputLayout;
        pso.bindingLayouts = {m_debugLayout};
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        pso.renderState.blendState.targets[0]
            .setBlendEnable(true)
            .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
            .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha);
        m_debugDepthPipeline = m_device->createGraphicsPipeline(pso, fbInfo);

        pso.renderState.depthStencilState.depthTestEnable = false;
        m_debugOverlayPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    }

    // 构建天空盒立方体网格（44 字节 GpuVertex）
    auto cubeCpu = m_assets->GetMesh("primitive://cube", PrimitiveMeshType::Cube);
    if (cubeCpu && !cubeCpu->vertices.empty()) {
        PackVerticesToGpu(cubeCpu->vertices, m_vertexPackScratch);
        nvrhi::BufferDesc vbd;
        vbd.byteSize = m_vertexPackScratch.size() * sizeof(GpuVertex);
        vbd.isVertexBuffer = true;
        vbd.initialState = nvrhi::ResourceStates::VertexBuffer;
        vbd.keepInitialState = true;
        m_skyboxCube.vertexBuffer = m_device->createBuffer(vbd);

        nvrhi::BufferDesc ibd;
        ibd.byteSize = cubeCpu->indices.size() * sizeof(std::uint32_t);
        ibd.isIndexBuffer = true;
        ibd.initialState = nvrhi::ResourceStates::IndexBuffer;
        ibd.keepInitialState = true;
        m_skyboxCube.indexBuffer = m_device->createBuffer(ibd);
        m_skyboxCube.indexCount = static_cast<std::uint32_t>(cubeCpu->indices.size());

        EnsureUploadCmdOpen();
        m_uploadCmd->writeBuffer(m_skyboxCube.vertexBuffer, m_vertexPackScratch.data(), vbd.byteSize);
        m_uploadCmd->writeBuffer(m_skyboxCube.indexBuffer, cubeCpu->indices.data(), ibd.byteSize);
        FlushUploadCmd();
    }

    return m_shadowPipeline && m_depthNormalPipeline && m_skyboxPipeline &&
           m_tonemapPipeline && m_particleAlphaPipeline && m_particleAddPipeline &&
           m_uiPipeline && m_debugDepthPipeline && m_debugOverlayPipeline;
}

nvrhi::GraphicsPipelineHandle SceneRenderer::GetOrCreatePbrPipeline(int shadingModel, int bucket, bool instanced) {
    const int sm = std::clamp(shadingModel, 0, 3);
    const int bk = std::clamp(bucket, 0, 2);
    auto& slot = instanced ? m_instancedPbrPipelines[sm][bk] : m_pbrPipelines[sm][bk];
    if (slot) return slot;

    if (!m_pbrFragShaders[sm]) {
        const std::string defStr = "VIPTERRA_SHADING_MODEL=" + std::to_string(sm);
        m_pbrFragShaders[sm] = ShaderCompiler::CreateShaderFromFile(
            m_device, "engine://shaders/pbr_forward.frag", ShaderStage::Fragment, {defStr}
        );
        if (!m_pbrFragShaders[sm]) return nullptr;
    }

    nvrhi::ShaderHandle vs = m_pbrVS;
    if (instanced) {
        if (!m_instancedPbrVS) {
            m_instancedPbrVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/instanced_pbr.vert", ShaderStage::Vertex);
        }
        vs = m_instancedPbrVS;
        if (!vs) return nullptr;
    }

    nvrhi::FramebufferInfo fbInfo;
    fbInfo.addColorFormat(m_hdrFormat);
    fbInfo.depthFormat = nvrhi::Format::D32;

    nvrhi::GraphicsPipelineDesc pso;
    pso.VS = vs;
    pso.PS = m_pbrFragShaders[sm];
    pso.inputLayout = instanced ? m_instancedInputLayout : m_meshInputLayout;
    pso.bindingLayouts = {m_pbrSceneLayout, m_pbrObjectLayout};
    pso.renderState.rasterState.frontCounterClockwise = true;
    pso.renderState.depthStencilState.depthTestEnable = true;

    if (bk == 0) {
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Back;
        pso.renderState.depthStencilState.depthWriteEnable = true;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
    } else if (bk == 1) {
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthWriteEnable = true;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
    } else {
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        pso.renderState.blendState.targets[0]
            .setBlendEnable(true)
            .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
            .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha)
            .setSrcBlendAlpha(nvrhi::BlendFactor::One)
            .setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);
    }

    slot = m_device->createGraphicsPipeline(pso, fbInfo);
    return slot;
}

bool SceneRenderer::EnsureOutlinePipeline() {
    if (m_outlinePipeline) return true;
    auto outlineVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/outline.vert", ShaderStage::Vertex);
    auto outlinePS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/outline.frag", ShaderStage::Fragment);
    if (!outlineVS || !outlinePS) return false;

    nvrhi::FramebufferInfo fbInfo;
    fbInfo.addColorFormat(m_hdrFormat);
    fbInfo.depthFormat = nvrhi::Format::D32;
    nvrhi::GraphicsPipelineDesc pso;
    pso.VS = outlineVS;
    pso.PS = outlinePS;
    pso.inputLayout = m_meshInputLayout;
    pso.bindingLayouts = {m_pbrSceneLayout};
    pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Front;
    pso.renderState.rasterState.frontCounterClockwise = true;
    pso.renderState.depthStencilState.depthTestEnable = true;
    pso.renderState.depthStencilState.depthWriteEnable = true;
    pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
    m_outlinePipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    return m_outlinePipeline != nullptr;
}

bool SceneRenderer::EnsureTerrainPipeline() {
    if (m_terrainPipeline) return true;
    auto terrainVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/terrain_splat.vert", ShaderStage::Vertex);
    auto terrainPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/terrain_splat.frag", ShaderStage::Fragment);
    if (!terrainVS || !terrainPS) return false;

    nvrhi::FramebufferInfo fbInfo;
    fbInfo.addColorFormat(m_hdrFormat);
    fbInfo.depthFormat = nvrhi::Format::D32;
    nvrhi::GraphicsPipelineDesc pso;
    pso.VS = terrainVS;
    pso.PS = terrainPS;
    pso.inputLayout = m_meshInputLayout;
    pso.bindingLayouts = {m_pbrSceneLayout, m_terrainObjectLayout};
    pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Back;
    pso.renderState.rasterState.frontCounterClockwise = true;
    pso.renderState.depthStencilState.depthTestEnable = true;
    pso.renderState.depthStencilState.depthWriteEnable = true;
    pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
    m_terrainPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    return m_terrainPipeline != nullptr;
}

bool SceneRenderer::EnsureSsaoPipelines() {
    if (m_ssaoPipeline && m_ssaoBlurPipeline) return true;
    auto ssaoPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/ssao.frag", ShaderStage::Fragment);
    auto blurPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/ssao_blur.frag", ShaderStage::Fragment);
    if (!ssaoPS || !blurPS) return false;

    nvrhi::FramebufferInfo fbInfo;
    fbInfo.addColorFormat(m_ssaoFormat);
    nvrhi::GraphicsPipelineDesc pso;
    pso.VS = m_fullscreenVS;
    pso.PS = ssaoPS;
    pso.bindingLayouts = {m_ssaoLayout};
    pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
    pso.renderState.depthStencilState.depthTestEnable = false;
    pso.renderState.depthStencilState.depthWriteEnable = false;
    m_ssaoPipeline = m_device->createGraphicsPipeline(pso, fbInfo);

    pso.PS = blurPS;
    pso.bindingLayouts = {m_ssaoBlurLayout};
    m_ssaoBlurPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    return m_ssaoPipeline && m_ssaoBlurPipeline;
}

bool SceneRenderer::EnsureBloomPipeline() {
    if (m_bloomPipeline) return true;
    auto bloomPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/bloom.frag", ShaderStage::Fragment);
    if (!bloomPS) return false;

    nvrhi::FramebufferInfo fbInfo;
    fbInfo.addColorFormat(m_hdrFormat);
    nvrhi::GraphicsPipelineDesc pso;
    pso.VS = m_fullscreenVS;
    pso.PS = bloomPS;
    pso.bindingLayouts = {m_bloomLayout};
    pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
    pso.renderState.depthStencilState.depthTestEnable = false;
    pso.renderState.depthStencilState.depthWriteEnable = false;
    m_bloomPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    return m_bloomPipeline != nullptr;
}

void SceneRenderer::ClearBackBufferCache() {
    m_backBufferFbs.clear();
}

void SceneRenderer::EnsureUploadCmdOpen() {
    if (!m_uploadCmd) m_uploadCmd = m_device->createCommandList();
    if (!m_uploadCmdOpen) {
        m_uploadCmd->open();
        m_uploadCmdOpen = true;
    }
}

void SceneRenderer::FlushUploadCmd() {
    if (m_uploadCmdOpen && m_uploadCmd) {
        m_uploadCmd->close();
        m_device->executeCommandList(m_uploadCmd);
        m_uploadCmdOpen = false;
    }
}

void SceneRenderer::RetireGpuMesh(GpuMesh& gpu) {
    const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
    if (gpu.vertexBuffer) m_retiredBuffers.push_back({retireAt, std::move(gpu.vertexBuffer)});
    if (gpu.indexBuffer) m_retiredBuffers.push_back({retireAt, std::move(gpu.indexBuffer)});
    m_totalMeshBytes = (m_totalMeshBytes >= gpu.approxBytes) ? (m_totalMeshBytes - gpu.approxBytes) : 0;
    gpu.approxBytes = 0;
}

void SceneRenderer::RetireBindingSetsUsingTexture(nvrhi::ITexture* tex) {
    if (!tex) return;
    const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
    auto retireMapIfMatches = [&](auto& map) {
        for (auto it = map.begin(); it != map.end();) {
            bool matches = false;
            for (nvrhi::ITexture* slot : it->first.tex) {
                if (slot == tex) {
                    matches = true;
                    break;
                }
            }
            if (matches) {
                if (it->second) m_retiredBindingSets.push_back({retireAt, std::move(it->second)});
                it = map.erase(it);
            } else {
                ++it;
            }
        }
    };
    retireMapIfMatches(m_objectBsCache);
    retireMapIfMatches(m_terrainBsCache);
    if (auto it = m_particleBsCache.find(tex); it != m_particleBsCache.end()) {
        if (it->second) m_retiredBindingSets.push_back({retireAt, std::move(it->second)});
        m_particleBsCache.erase(it);
    }
    if (auto it = m_uiBsCache.find(tex); it != m_uiBsCache.end()) {
        if (it->second) m_retiredBindingSets.push_back({retireAt, std::move(it->second)});
        m_uiBsCache.erase(it);
    }
}

void SceneRenderer::RetireBindingSetsForCacheReset() {
    const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
    for (auto& kv : m_objectBsCache) {
        if (kv.second) m_retiredBindingSets.push_back({retireAt, std::move(kv.second)});
    }
    for (auto& kv : m_terrainBsCache) {
        if (kv.second) m_retiredBindingSets.push_back({retireAt, std::move(kv.second)});
    }
    for (auto& kv : m_particleBsCache) {
        if (kv.second) m_retiredBindingSets.push_back({retireAt, std::move(kv.second)});
    }
    for (auto& kv : m_uiBsCache) {
        if (kv.second) m_retiredBindingSets.push_back({retireAt, std::move(kv.second)});
    }
    m_objectBsCache.clear();
    m_terrainBsCache.clear();
    m_particleBsCache.clear();
    m_uiBsCache.clear();
}

void SceneRenderer::FlushRetiredResources(bool forceAll) {
    auto eraseIfReady = [&](auto& vec) {
        vec.erase(
            std::remove_if(vec.begin(), vec.end(), [&](const auto& item) {
                return forceAll || m_renderFrameIndex >= item.retireFrame;
            }),
            vec.end()
        );
    };
    eraseIfReady(m_retiredBindingSets);
    eraseIfReady(m_retiredBuffers);
    eraseIfReady(m_retiredTextures);
}

void SceneRenderer::InvalidateMesh(const std::string& key) {
    if (key.empty()) return;
    if (auto it = m_meshCache.find(key); it != m_meshCache.end()) {
        RetireGpuMesh(it->second);
        m_meshCache.erase(it);
        ++m_resourceCacheEpoch;
    }
    const std::string morphPrefix = key + "#morph:";
    for (auto it = m_morphMeshCache.begin(); it != m_morphMeshCache.end();) {
        if (it->first.rfind(morphPrefix, 0) == 0) {
            RetireGpuMesh(it->second.mesh);
            it = m_morphMeshCache.erase(it);
        } else {
            ++it;
        }
    }
}

void SceneRenderer::InvalidateTexture(const std::string& key) {
    if (key.empty()) return;
    bool removedAny = false;
    const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
    for (bool hwSrgb : {false, true}) {
        for (bool genMips : {false, true}) {
            const TextureCacheKey ck{key, hwSrgb, genMips};
            if (auto it = m_textureCache.find(ck); it != m_textureCache.end()) {
                if (it->second.texture) m_retiredTextures.push_back({retireAt, std::move(it->second.texture)});
                m_totalTextureBytes = (m_totalTextureBytes >= it->second.approxBytes)
                    ? (m_totalTextureBytes - it->second.approxBytes) : 0;
                m_textureCache.erase(it);
                removedAny = true;
            }
        }
    }
    if (removedAny) {
        ++m_resourceCacheEpoch;
        RetireBindingSetsForCacheReset();
    }
}

bool SceneRenderer::UploadVtexTexture(const std::string& key, const VtexAsset& vtex) {
    if (!m_initialized || !m_device || key.empty() ||
        vtex.width == 0 || vtex.height == 0 || vtex.width > 16384u || vtex.height > 16384u ||
        vtex.mips.empty() || vtex.mips.size() > 16u || vtex.data.empty()) {
        return false;
    }
    nvrhi::Format fmt = nvrhi::Format::BC7_UNORM_SRGB;
    bool hwSrgb = true;
    switch (vtex.format) {
        case VtexFormat::BC1_UNORM:      fmt = nvrhi::Format::BC1_UNORM;      hwSrgb = false; break;
        case VtexFormat::BC1_UNORM_SRGB: fmt = nvrhi::Format::BC1_UNORM_SRGB; hwSrgb = true;  break;
        case VtexFormat::BC5_UNORM:      fmt = nvrhi::Format::BC5_UNORM;      hwSrgb = false; break;
        case VtexFormat::BC7_UNORM:      fmt = nvrhi::Format::BC7_UNORM;      hwSrgb = false; break;
        case VtexFormat::BC7_UNORM_SRGB: fmt = nvrhi::Format::BC7_UNORM_SRGB; hwSrgb = true;  break;
    }

    const auto fmtReq = nvrhi::FormatSupport::Texture | nvrhi::FormatSupport::ShaderSample;
    if ((m_device->queryFormatSupport(fmt) & fmtReq) != fmtReq) {
        VIPTERRA_LOG_WARN("SceneRenderer", "Unsupported VTEX GPU format for ", key);
        return false;
    }

    for (const auto& mip : vtex.mips) {
        if (mip.width == 0 || mip.height == 0 || mip.rowPitch == 0 || mip.byteSize == 0 ||
            mip.offset > vtex.data.size() || mip.byteSize > vtex.data.size() - mip.offset) {
            VIPTERRA_LOG_WARN("SceneRenderer", "Invalid VTEX mip slice bounds for ", key);
            return false;
        }
    }

    InvalidateTexture(key);

    nvrhi::TextureDesc td;
    td.width = vtex.width;
    td.height = vtex.height;
    td.mipLevels = static_cast<std::uint32_t>(vtex.mips.size());
    td.format = fmt;
    td.isShaderResource = true;
    td.initialState = nvrhi::ResourceStates::ShaderResource;
    td.keepInitialState = true;
    td.debugName = key.c_str();

    nvrhi::TextureHandle tex = m_device->createTexture(td);
    if (!tex) return false;

    EnsureUploadCmdOpen();
    for (std::uint32_t m = 0; m < static_cast<std::uint32_t>(vtex.mips.size()); ++m) {
        const auto& mip = vtex.mips[m];
        m_uploadCmd->writeTexture(tex, 0, m, vtex.data.data() + mip.offset, mip.rowPitch);
    }
    FlushUploadCmd();

    const TextureCacheKey ck{key, hwSrgb, vtex.mips.size() > 1u};
    CachedTextureEntry entry;
    entry.texture = tex;
    entry.format = fmt;
    entry.width = vtex.width;
    entry.height = vtex.height;
    entry.approxBytes = vtex.data.size();
    entry.lastUsedFrame = m_renderFrameIndex;
    m_totalTextureBytes += entry.approxBytes;
    m_textureCache[ck] = std::move(entry);
    ++m_resourceCacheEpoch;
    return true;
}

void SceneRenderer::UpdateTextureInPlace(const std::string& key, const ImageDataRGBA8& img, bool hwSrgb) {
    if (!m_initialized || key.empty() || !img.IsValid()) return;
    const nvrhi::Format targetFmt = hwSrgb ? nvrhi::Format::SRGBA8_UNORM : nvrhi::Format::RGBA8_UNORM;
    const TextureCacheKey ck{key, hwSrgb, false};

    auto it = m_textureCache.find(ck);
    if (it != m_textureCache.end() && it->second.texture &&
        it->second.width == static_cast<std::uint32_t>(img.width) &&
        it->second.height == static_cast<std::uint32_t>(img.height) &&
        it->second.format == targetFmt) {
        EnsureUploadCmdOpen();
        m_uploadCmd->writeTexture(it->second.texture, 0, 0, img.pixels.data(),
                                  static_cast<std::size_t>(img.width) * 4u);
        it->second.lastUsedFrame = m_renderFrameIndex;
        ++m_pendingExternalGpuUploads;
        return;
    }

    InvalidateTexture(key);
    m_assets->RegisterTexture(key, img);
    (void)GetOrUploadTexture(key, hwSrgb, false, false);
}

void SceneRenderer::UpdateAlpha8TextureInPlace(
    const std::string& key,
    int width,
    int height,
    const std::uint8_t* alphaPixels
) {
    if (!m_initialized || key.empty() || width <= 0 || height <= 0 || !alphaPixels) return;
    const TextureCacheKey ck{key, false, false};

    auto it = m_textureCache.find(ck);
    if (it != m_textureCache.end() && it->second.texture &&
        it->second.width == static_cast<std::uint32_t>(width) &&
        it->second.height == static_cast<std::uint32_t>(height) &&
        it->second.format == nvrhi::Format::R8_UNORM) {
        EnsureUploadCmdOpen();
        m_uploadCmd->writeTexture(it->second.texture, 0, 0, alphaPixels, static_cast<std::size_t>(width));
        it->second.lastUsedFrame = m_renderFrameIndex;
        ++m_pendingExternalGpuUploads;
        return;
    }

    if (it != m_textureCache.end()) {
        const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
        if (it->second.texture) m_retiredTextures.push_back({retireAt, std::move(it->second.texture)});
        m_totalTextureBytes = (m_totalTextureBytes >= it->second.approxBytes)
            ? (m_totalTextureBytes - it->second.approxBytes) : 0;
        m_textureCache.erase(it);
        RetireBindingSetsForCacheReset();
    }

    nvrhi::TextureDesc td;
    td.width = static_cast<std::uint32_t>(width);
    td.height = static_cast<std::uint32_t>(height);
    td.mipLevels = 1;
    td.format = nvrhi::Format::R8_UNORM;
    td.isShaderResource = true;
    td.initialState = nvrhi::ResourceStates::ShaderResource;
    td.keepInitialState = true;
    td.debugName = key.c_str();
    auto tex = m_device->createTexture(td);
    if (!tex) return;

    EnsureUploadCmdOpen();
    m_uploadCmd->writeTexture(tex, 0, 0, alphaPixels, static_cast<std::size_t>(width));
    ++m_pendingExternalGpuUploads;

    const std::size_t approxBytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    m_totalTextureBytes += approxBytes;
    m_textureCache.emplace(ck, CachedTextureEntry{tex, nvrhi::Format::R8_UNORM, td.width, td.height, approxBytes, m_renderFrameIndex});
    EvictTexturesIfNeeded();
}

void SceneRenderer::InvalidateShadowCascades() {
    m_shadowCascadeValid.fill(false);
    m_cachedCascadeCasterHash.fill(0);
}

void SceneRenderer::OnWorldOriginShifted(const Vec3&, const glm::dvec3&) {
    InvalidateShadowCascades();
    m_taaHistoryValid = false;
    ++m_resourceCacheEpoch;
}

void SceneRenderer::NotifyFrameTimeMs(float wallFrameMs) noexcept {
    if (wallFrameMs <= 0.0f) return;
    m_lastWallFrameMs = wallFrameMs;
    if (!m_hasWallFrameSample) {
        m_smoothedWallFrameMs = wallFrameMs;
        m_hasWallFrameSample = true;
    } else {
        m_smoothedWallFrameMs = m_smoothedWallFrameMs * 0.60f + wallFrameMs * 0.40f;
    }
}

void SceneRenderer::InvalidatePassBindingSets() {
    m_ssaoBs = nullptr;
    m_blurBs = nullptr;
    m_pbrSceneBs.fill(nullptr);
    m_skyboxBs = nullptr;
    m_bloomExtractBs = nullptr;
    m_bloomBlurHBs = nullptr;
    m_bloomBlurVBs = nullptr;
    m_tonemapBs = nullptr;
    m_taaBs[0] = nullptr;
    m_taaBs[1] = nullptr;
    m_blitBs = nullptr;
    m_backBufferFbs.clear();
}

bool SceneRenderer::EnsureClusterCullPipeline(std::size_t ringSlot) {
    if (m_clusterCullPipeline && m_clusterCullBs[ringSlot]) return true;
    if (!m_clusterCullLayout) {
        m_clusterCullLayout = m_device->createBindingLayout(
            nvrhi::BindingLayoutDesc()
                .setVisibility(nvrhi::ShaderType::Compute)
                .setRegisterSpaceAndDescriptorSet(0)
                .setBindingOffsets(ZeroVulkanBindingOffsets())
                .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
                .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(1))
                .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(2))
                .addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(3))
        );
    }
    if (!m_clusterCullPipeline) {
        auto cs = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/cluster_cull.comp", ShaderStage::Compute);
        if (!cs) return false;
        nvrhi::ComputePipelineDesc cpd;
        cpd.CS = cs;
        cpd.bindingLayouts = {m_clusterCullLayout};
        m_clusterCullPipeline = m_device->createComputePipeline(cpd);
    }
    if (!m_clusterCullBs[ringSlot] && m_clusterCullLayout && m_clusterCullUbo &&
        m_clusterLightBuffer[ringSlot] && m_clusterGridBuffer && m_clusterIndexBuffer) {
        m_clusterCullBs[ringSlot] = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_clusterCullUbo))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, m_clusterLightBuffer[ringSlot]))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(2, m_clusterGridBuffer))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(3, m_clusterIndexBuffer)),
            m_clusterCullLayout
        );
    }
    return m_clusterCullPipeline && m_clusterCullBs[ringSlot];
}

bool SceneRenderer::EnsureTaaPipeline() {
    if (!m_taaLayout) {
        m_taaLayout = m_device->createBindingLayout(
            nvrhi::BindingLayoutDesc()
                .setVisibility(nvrhi::ShaderType::Pixel)
                .setRegisterSpaceAndDescriptorSet(0)
                .setBindingOffsets(ZeroVulkanBindingOffsets())
                .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
                .addItem(nvrhi::BindingLayoutItem::Sampler(1))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
                .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
        );
    }
    if (!m_taaPipeline) {
        auto ps = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/taa_resolve.frag", ShaderStage::Fragment);
        if (!ps || !m_fullscreenVS) return false;
        nvrhi::FramebufferInfo fbInfo;
        fbInfo.addColorFormat(m_hdrFormat);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = m_fullscreenVS;
        pso.PS = ps;
        pso.bindingLayouts = {m_taaLayout};
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = false;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        m_taaPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
    }
    if (!m_taaHistoryTex[0] || !m_taaHistoryTex[1]) {
        for (int i = 0; i < 2; ++i) {
            nvrhi::TextureDesc td;
            td.width = m_sceneWidth;
            td.height = m_sceneHeight;
            td.format = m_hdrFormat;
            td.isRenderTarget = true;
            td.isShaderResource = true;
            td.initialState = nvrhi::ResourceStates::ShaderResource;
            td.keepInitialState = true;
            td.debugName = (i == 0) ? "TAA_History0" : "TAA_History1";
            m_taaHistoryTex[i] = m_device->createTexture(td);
            m_taaHistoryFb[i] = m_device->createFramebuffer(
                nvrhi::FramebufferDesc().addColorAttachment(m_taaHistoryTex[i])
            );
        }
        m_taaHistoryValid = false;
    }
    for (int i = 0; i < 2; ++i) {
        if (!m_taaBs[i] && m_taaHistoryTex[i] && m_hdrColorTex && m_mainDepthTex) {
            m_taaBs[i] = m_device->createBindingSet(
                nvrhi::BindingSetDesc()
                    .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_taaUbo))
                    .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_hdrColorTex))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(3, m_taaHistoryTex[i]))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(4, m_mainDepthTex)),
                m_taaLayout
            );
        }
    }
    return m_taaPipeline && m_taaBs[0] && m_taaBs[1];
}

bool SceneRenderer::EnsureIndirectArgsBuffer(std::size_t ringSlot, std::size_t requiredDraws) {
    if (requiredDraws <= m_indirectArgsCapacity[ringSlot] && m_indirectArgsBuffer[ringSlot]) return true;
    std::size_t newCap = std::max<std::size_t>(256u, m_indirectArgsCapacity[ringSlot]);
    while (newCap < requiredDraws) newCap *= 2u;
    if (m_indirectArgsBuffer[ringSlot]) {
        const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
        m_retiredBuffers.push_back({retireAt, std::move(m_indirectArgsBuffer[ringSlot])});
    }
    nvrhi::BufferDesc bd;
    bd.byteSize = newCap * sizeof(nvrhi::DrawIndexedIndirectArguments);
    bd.isDrawIndirectArgs = true;
    bd.initialState = nvrhi::ResourceStates::IndirectArgument;
    bd.keepInitialState = true;
    bd.debugName = "SceneRenderer_IndirectArgs";
    m_indirectArgsBuffer[ringSlot] = m_device->createBuffer(bd);
    m_indirectArgsCapacity[ringSlot] = m_indirectArgsBuffer[ringSlot] ? newCap : 0;
    return m_indirectArgsBuffer[ringSlot] != nullptr;
}

bool SceneRenderer::EnsureObjectSsboCapacity(std::size_t ringSlot, std::size_t requiredCount) {
    if (requiredCount <= m_objectSsboCapacity[ringSlot] && m_objectSsbo[ringSlot]) return true;
    std::size_t newCap = std::max<std::size_t>(kInitialObjectSsboCap, m_objectSsboCapacity[ringSlot]);
    while (newCap < requiredCount) newCap *= 2u;

    if (m_objectSsbo[ringSlot]) {
        const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
        m_retiredBuffers.push_back({retireAt, std::move(m_objectSsbo[ringSlot])});
    }

    nvrhi::BufferDesc bd;
    bd.byteSize = newCap * sizeof(ObjectGpuData);
    bd.structStride = sizeof(ObjectGpuData);
    bd.initialState = nvrhi::ResourceStates::ShaderResource;
    bd.keepInitialState = true;
    bd.debugName = "SceneRenderer_ObjectSSBO";
    m_objectSsbo[ringSlot] = m_device->createBuffer(bd);
    m_objectSsboCapacity[ringSlot] = m_objectSsbo[ringSlot] ? newCap : 0;
    m_lastObjectSsboCount[ringSlot] = 0;
    m_lastObjectSsboHash[ringSlot] = 0;

    m_shadowBs[ringSlot] = nullptr;
    m_depthNormalBs[ringSlot] = nullptr;
    m_pbrSceneBs[ringSlot] = nullptr;
    return m_objectSsbo[ringSlot] != nullptr;
}

bool SceneRenderer::EnsureBoneSsboCapacity(std::size_t ringSlot, std::size_t requiredCount) {
    if (requiredCount <= m_boneSsboCapacity[ringSlot] && m_boneSsbo[ringSlot]) return true;
    std::size_t newCap = std::max<std::size_t>(kInitialBoneSsboCap, m_boneSsboCapacity[ringSlot]);
    while (newCap < requiredCount) newCap *= 2u;

    if (m_boneSsbo[ringSlot]) {
        const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
        m_retiredBuffers.push_back({retireAt, std::move(m_boneSsbo[ringSlot])});
    }

    nvrhi::BufferDesc bd;
    bd.byteSize = newCap * sizeof(Mat4);
    bd.structStride = sizeof(Mat4);
    bd.initialState = nvrhi::ResourceStates::ShaderResource;
    bd.keepInitialState = true;
    bd.debugName = "SceneRenderer_BoneSSBO";
    m_boneSsbo[ringSlot] = m_device->createBuffer(bd);
    m_boneSsboCapacity[ringSlot] = m_boneSsbo[ringSlot] ? newCap : 0;
    m_lastBoneSsboCount[ringSlot] = 0;
    m_lastBoneSsboHash[ringSlot] = 0;

    m_shadowBs[ringSlot] = nullptr;
    m_depthNormalBs[ringSlot] = nullptr;
    m_pbrSceneBs[ringSlot] = nullptr;
    return m_boneSsbo[ringSlot] != nullptr;
}

bool SceneRenderer::EnsureAutoInstanceBufferCapacity(std::size_t ringSlot, std::size_t requiredCount) {
    if (requiredCount <= m_autoInstanceCapacity[ringSlot] && m_autoInstanceBuffer[ringSlot]) return true;
    std::size_t newCap = std::max<std::size_t>(kInitialAutoInstCap, m_autoInstanceCapacity[ringSlot]);
    while (newCap < requiredCount) newCap *= 2u;

    if (m_autoInstanceBuffer[ringSlot]) {
        const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
        m_retiredBuffers.push_back({retireAt, std::move(m_autoInstanceBuffer[ringSlot])});
    }

    nvrhi::BufferDesc bd;
    bd.byteSize = newCap * sizeof(InstanceGpuData);
    bd.isVertexBuffer = true;
    bd.initialState = nvrhi::ResourceStates::VertexBuffer;
    bd.keepInitialState = true;
    bd.debugName = "SceneRenderer_AutoInstanceVB";
    m_autoInstanceBuffer[ringSlot] = m_device->createBuffer(bd);
    m_autoInstanceCapacity[ringSlot] = m_autoInstanceBuffer[ringSlot] ? newCap : 0;
    return m_autoInstanceBuffer[ringSlot] != nullptr;
}

bool SceneRenderer::CreateShadowTarget(std::uint32_t resolution) {
    InvalidatePassBindingSets();
    m_shadowResolution = std::clamp(resolution, 512u, 4096u);
    m_shadowLayerResolution = std::max(256u, m_shadowResolution / 2u);
    m_shadowCascadeValid.fill(false);

    // 4 层 Texture2DArray CSM（消除 2x2 图集接缝与象限 UV clamp）
    nvrhi::TextureDesc sd;
    sd.width = m_shadowLayerResolution;
    sd.height = m_shadowLayerResolution;
    sd.arraySize = 4;
    sd.dimension = nvrhi::TextureDimension::Texture2DArray;
    sd.format = nvrhi::Format::D32;
    sd.isRenderTarget = true;
    sd.isShaderResource = true;
    sd.useClearValue = true;
    sd.clearValue = nvrhi::Color(1.0f, 0.0f, 0.0f, 0.0f);
    sd.initialState = nvrhi::ResourceStates::ShaderResource;
    sd.keepInitialState = true;
    sd.debugName = "CSM_ShadowMapArray";
    m_shadowDepthTex = m_device->createTexture(sd);
    if (!m_shadowDepthTex) return false;

    for (std::uint32_t c = 0; c < 4; ++c) {
        m_shadowCascadeFbs[c] = m_device->createFramebuffer(
            nvrhi::FramebufferDesc().setDepthAttachment(m_shadowDepthTex, nvrhi::TextureSubresourceSet(0, 1, c, 1))
        );
        if (!m_shadowCascadeFbs[c]) return false;
    }
    return true;
}

bool SceneRenderer::CreateOutputTargets(std::uint32_t width, std::uint32_t height) {
    InvalidatePassBindingSets();
    m_outputWidth = std::max(1u, width);
    m_outputHeight = std::max(1u, height);

    nvrhi::TextureDesc ldrDesc;
    ldrDesc.width = m_outputWidth;
    ldrDesc.height = m_outputHeight;
    ldrDesc.format = nvrhi::Format::RGBA8_UNORM;
    ldrDesc.isRenderTarget = true;
    ldrDesc.isShaderResource = true;
    ldrDesc.useClearValue = true;
    ldrDesc.clearValue = nvrhi::Color(0.0f, 0.0f, 0.0f, 1.0f);
    ldrDesc.initialState = nvrhi::ResourceStates::ShaderResource;
    ldrDesc.keepInitialState = true;
    ldrDesc.debugName = "LDR_OutputColor";
    m_ldrColorTex = m_device->createTexture(ldrDesc);
    if (!m_ldrColorTex) return false;
    m_ldrFb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_ldrColorTex));
    return m_ldrFb != nullptr;
}

bool SceneRenderer::CreateSceneTargets(std::uint32_t width, std::uint32_t height) {
    InvalidatePassBindingSets();
    InvalidateShadowCascades();

    if (m_initialized) {
        const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
        auto retireTex = [&](nvrhi::TextureHandle& t) {
            if (t) m_retiredTextures.push_back({retireAt, std::move(t)});
        };
        retireTex(m_mainDepthTex);
        retireTex(m_viewNormalTex);
        retireTex(m_hdrColorTex);
        retireTex(m_ssaoRawTex);
        retireTex(m_ssaoBlurTex);
        retireTex(m_bloomTexA);
        retireTex(m_bloomTexB);
        retireTex(m_taaHistoryTex[0]);
        retireTex(m_taaHistoryTex[1]);
        m_depthNormalFb = nullptr;
        m_hdrFb = nullptr;
        m_ssaoRawFb = nullptr;
        m_ssaoBlurFb = nullptr;
        m_bloomFbA = nullptr;
        m_bloomFbB = nullptr;
        m_taaHistoryFb[0] = nullptr;
        m_taaHistoryFb[1] = nullptr;
        m_taaHistoryValid = false;
    }

    m_sceneWidth = std::max(2u, width);
    m_sceneHeight = std::max(2u, height);

    auto makeTex = [&](std::uint32_t w, std::uint32_t h, nvrhi::Format fmt, const nvrhi::Color& clearCol, const char* name) {
        nvrhi::TextureDesc td;
        td.width = w;
        td.height = h;
        td.format = fmt;
        td.isRenderTarget = true;
        td.isShaderResource = true;
        td.useClearValue = true;
        td.clearValue = clearCol;
        td.initialState = nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.debugName = name;
        return m_device->createTexture(td);
    };

    m_mainDepthTex = makeTex(m_sceneWidth, m_sceneHeight, nvrhi::Format::D32, nvrhi::Color(1.0f, 0.0f, 0.0f, 0.0f), "MainDepthD32");
    // 背景法线编码清屏为 (0.5, 0.5, 1.0) -> 解码后对应视图空间 (0, 0, +1)
    m_viewNormalTex = makeTex(m_sceneWidth, m_sceneHeight, m_normalFormat, nvrhi::Color(0.5f, 0.5f, 1.0f, 1.0f), "ViewNormal");
    m_depthNormalFb = m_device->createFramebuffer(
        nvrhi::FramebufferDesc().addColorAttachment(m_viewNormalTex).setDepthAttachment(m_mainDepthTex)
    );

    m_hdrColorTex = makeTex(m_sceneWidth, m_sceneHeight, m_hdrFormat, nvrhi::Color(0.0f, 0.0f, 0.0f, 1.0f), "HDR_Color");
    m_hdrFb = m_device->createFramebuffer(
        nvrhi::FramebufferDesc().addColorAttachment(m_hdrColorTex).setDepthAttachment(m_mainDepthTex)
    );

    // 尺寸变化后清空按需目标，待本帧真正启用 SSAO/Bloom 时再分配
    m_ssaoRawTex = nullptr;
    m_ssaoBlurTex = nullptr;
    m_ssaoRawFb = nullptr;
    m_ssaoBlurFb = nullptr;
    m_bloomTexA = nullptr;
    m_bloomTexB = nullptr;
    m_bloomFbA = nullptr;
    m_bloomFbB = nullptr;

    return m_mainDepthTex && m_viewNormalTex && m_depthNormalFb && m_hdrColorTex && m_hdrFb;
}

bool SceneRenderer::EnsureSsaoTargets() {
    if (m_ssaoRawTex && m_ssaoBlurTex && m_ssaoCachedHalfRes == m_settings.ssaoHalfResolution) {
        return true;
    }
    InvalidatePassBindingSets();
    m_ssaoCachedHalfRes = m_settings.ssaoHalfResolution;
    m_ssaoWidth = m_ssaoCachedHalfRes ? std::max(1u, m_sceneWidth / 2u) : m_sceneWidth;
    m_ssaoHeight = m_ssaoCachedHalfRes ? std::max(1u, m_sceneHeight / 2u) : m_sceneHeight;

    auto makeSsaoTex = [&](const char* name) {
        nvrhi::TextureDesc td;
        td.width = m_ssaoWidth;
        td.height = m_ssaoHeight;
        td.format = m_ssaoFormat;
        td.isRenderTarget = true;
        td.isShaderResource = true;
        td.useClearValue = true;
        td.clearValue = nvrhi::Color(1.0f, 1.0f, 1.0f, 1.0f);
        td.initialState = nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.debugName = name;
        return m_device->createTexture(td);
    };

    m_ssaoRawTex = makeSsaoTex("SSAO_Raw");
    m_ssaoBlurTex = makeSsaoTex("SSAO_Blur");
    m_ssaoRawFb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_ssaoRawTex));
    m_ssaoBlurFb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_ssaoBlurTex));
    return m_ssaoRawTex && m_ssaoBlurTex && m_ssaoRawFb && m_ssaoBlurFb;
}

bool SceneRenderer::EnsureBloomTargets() {
    const std::uint32_t bw = std::max(1u, m_sceneWidth / 2u);
    const std::uint32_t bh = std::max(1u, m_sceneHeight / 2u);
    if (m_bloomTexA && m_bloomTexB && m_bloomWidth == bw && m_bloomHeight == bh) {
        return true;
    }
    InvalidatePassBindingSets();
    m_bloomWidth = bw;
    m_bloomHeight = bh;

    auto makeBloomTex = [&](const char* name) {
        nvrhi::TextureDesc td;
        td.width = m_bloomWidth;
        td.height = m_bloomHeight;
        td.format = m_hdrFormat;
        td.isRenderTarget = true;
        td.isShaderResource = true;
        td.useClearValue = true;
        td.clearValue = nvrhi::Color(0.0f, 0.0f, 0.0f, 1.0f);
        td.initialState = nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.debugName = name;
        return m_device->createTexture(td);
    };

    m_bloomTexA = makeBloomTex("Bloom_PongA");
    m_bloomTexB = makeBloomTex("Bloom_PingB");
    m_bloomFbA = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_bloomTexA));
    m_bloomFbB = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_bloomTexB));
    return m_bloomTexA && m_bloomTexB && m_bloomFbA && m_bloomFbB;
}

bool SceneRenderer::Resize(std::uint32_t width, std::uint32_t height) {
    if (!m_initialized) return false;
    const std::uint32_t w = std::max(1u, width);
    const std::uint32_t h = std::max(1u, height);
    if (w == m_outputWidth && h == m_outputHeight) return true;

    if (!CreateOutputTargets(w, h)) return false;
    const float scale = m_settings.enableDynamicResolution
        ? std::clamp(m_effectiveRenderScale, 0.5f, std::clamp(m_settings.renderScale, 0.5f, 1.0f))
        : std::clamp(m_settings.renderScale, 0.5f, 1.0f);
    const std::uint32_t sw = std::max(2u, (static_cast<std::uint32_t>(std::lround(w * scale)) + 1u) & ~1u);
    const std::uint32_t sh = std::max(2u, (static_cast<std::uint32_t>(std::lround(h * scale)) + 1u) & ~1u);
    return CreateSceneTargets(sw, sh);
}

bool SceneRenderer::LoadHdriEnvironment(const std::string& hdriPath) {
    if (!m_initialized) return false;
    if (hdriPath.empty()) return m_ibl.valid;
    if (m_ibl.valid && m_ibl.sourceHdriPath == hdriPath) return true;

    const auto hdriImg = m_assets->GetHdri(hdriPath);
    if (!hdriImg || !hdriImg->IsValid()) {
        VIPTERRA_LOG_WARN("SceneRenderer", "Failed to load HDRI (", hdriPath, "), keeping fallback IBL");
        return false;
    }

    IblResources newIbl;
    if (!m_iblBaker.BakeFromHdri(*hdriImg, hdriPath, newIbl)) {
        return false;
    }
    m_ibl = std::move(newIbl);
    m_pbrSceneBs.fill(nullptr);
    m_skyboxBs = nullptr;
    // GPU 烘焙完成后立即释放庞大的 CPU RGBA32F HDRI 内存
    m_assets->ReleaseHdri(hdriPath);
    return true;
}

const SceneRenderer::GpuMesh* SceneRenderer::GetOrUploadMesh(const std::string& key, PrimitiveMeshType primitive) {
    const std::string resolvedKey = (!key.empty()) ? key : AssetManager::PrimitiveKey(primitive);
    if (resolvedKey.empty()) return nullptr;

    const auto cpuMesh = m_assets->GetMesh(resolvedKey, primitive);
    if (!cpuMesh || cpuMesh->vertices.empty() || cpuMesh->indices.empty()) return nullptr;

    auto it = m_meshCache.find(resolvedKey);
    if (it != m_meshCache.end() && it->second.cpuRevision == cpuMesh->revision) {
        it->second.lastUsedFrame = m_renderFrameIndex;
        return &it->second;
    }

    if (it != m_meshCache.end()) {
        RetireGpuMesh(it->second);
        m_meshCache.erase(it);
    }

    PackVerticesToGpu(cpuMesh->vertices, m_vertexPackScratch);

    GpuMesh gpu;
    gpu.indexCount = static_cast<std::uint32_t>(cpuMesh->indices.size());
    gpu.vertexCount = static_cast<std::uint32_t>(cpuMesh->vertices.size());
    gpu.cpuRevision = cpuMesh->revision;
    gpu.bounds = cpuMesh->bounds;
    gpu.boneLocalBounds = cpuMesh->boneLocalBounds;

    nvrhi::BufferDesc vbd;
    vbd.byteSize = m_vertexPackScratch.size() * sizeof(GpuVertex);
    vbd.isVertexBuffer = true;
    vbd.initialState = nvrhi::ResourceStates::VertexBuffer;
    vbd.keepInitialState = true;
    vbd.debugName = resolvedKey.c_str();
    gpu.vertexBuffer = m_device->createBuffer(vbd);

    nvrhi::BufferDesc ibd;
    ibd.byteSize = cpuMesh->indices.size() * sizeof(std::uint32_t);
    ibd.isIndexBuffer = true;
    ibd.initialState = nvrhi::ResourceStates::IndexBuffer;
    ibd.keepInitialState = true;
    ibd.debugName = resolvedKey.c_str();
    gpu.indexBuffer = m_device->createBuffer(ibd);

    if (!gpu.vertexBuffer || !gpu.indexBuffer) return nullptr;

    gpu.approxBytes = vbd.byteSize + ibd.byteSize;
    gpu.lastUsedFrame = m_renderFrameIndex;
    m_totalMeshBytes += gpu.approxBytes;

    EnsureUploadCmdOpen();
    m_uploadCmd->writeBuffer(gpu.vertexBuffer, m_vertexPackScratch.data(), vbd.byteSize);
    m_uploadCmd->writeBuffer(gpu.indexBuffer, cpuMesh->indices.data(), ibd.byteSize);
    ++m_stats.gpuUploadsThisFrame;

    auto [inserted, _] = m_meshCache.emplace(resolvedKey, std::move(gpu));
    return &inserted->second;
}

const SceneRenderer::GpuMesh* SceneRenderer::GetOrUploadMorphedMesh(
    const std::string& cacheKey,
    const MeshData& cpuMesh,
    const std::vector<float>& weights
) {
    auto it = m_morphMeshCache.find(cacheKey);
    if (it != m_morphMeshCache.end() &&
        it->second.sourceRevision == cpuMesh.revision &&
        it->second.lastWeights == weights) {
        it->second.lastUsedFrame = m_renderFrameIndex;
        it->second.mesh.lastUsedFrame = m_renderFrameIndex;
        return &it->second.mesh;
    }

    const MeshData morphed = cpuMesh.ApplyMorphWeights(weights);
    PackVerticesToGpu(morphed.vertices, m_vertexPackScratch);

    if (it != m_morphMeshCache.end() &&
        it->second.mesh.vertexCount == static_cast<std::uint32_t>(morphed.vertices.size()) &&
        it->second.mesh.indexCount == static_cast<std::uint32_t>(morphed.indices.size())) {
        // 拓扑相同：直接覆写既有顶点缓冲，零重建零 Retire 开销
        it->second.sourceRevision = cpuMesh.revision;
        it->second.lastWeights = weights;
        it->second.lastUsedFrame = m_renderFrameIndex;
        it->second.mesh.lastUsedFrame = m_renderFrameIndex;
        it->second.mesh.bounds = morphed.bounds;
        it->second.mesh.boneLocalBounds = morphed.boneLocalBounds;
        EnsureUploadCmdOpen();
        m_uploadCmd->writeBuffer(
            it->second.mesh.vertexBuffer,
            m_vertexPackScratch.data(),
            m_vertexPackScratch.size() * sizeof(GpuVertex)
        );
        ++m_stats.gpuUploadsThisFrame;
        return &it->second.mesh;
    }

    if (it != m_morphMeshCache.end()) {
        RetireGpuMesh(it->second.mesh);
        m_morphMeshCache.erase(it);
    }

    MorphMeshCacheEntry entry;
    entry.sourceRevision = cpuMesh.revision;
    entry.lastWeights = weights;
    entry.mesh.vertexCount = static_cast<std::uint32_t>(morphed.vertices.size());
    entry.mesh.indexCount = static_cast<std::uint32_t>(morphed.indices.size());
    entry.mesh.cpuRevision = cpuMesh.revision;
    entry.mesh.bounds = morphed.bounds;
    entry.mesh.boneLocalBounds = morphed.boneLocalBounds;

    nvrhi::BufferDesc vbd;
    vbd.byteSize = m_vertexPackScratch.size() * sizeof(GpuVertex);
    vbd.isVertexBuffer = true;
    vbd.initialState = nvrhi::ResourceStates::VertexBuffer;
    vbd.keepInitialState = true;
    vbd.debugName = cacheKey.c_str();
    entry.mesh.vertexBuffer = m_device->createBuffer(vbd);

    nvrhi::BufferDesc ibd;
    ibd.byteSize = morphed.indices.size() * sizeof(std::uint32_t);
    ibd.isIndexBuffer = true;
    ibd.initialState = nvrhi::ResourceStates::IndexBuffer;
    ibd.keepInitialState = true;
    ibd.debugName = cacheKey.c_str();
    entry.mesh.indexBuffer = m_device->createBuffer(ibd);

    if (!entry.mesh.vertexBuffer || !entry.mesh.indexBuffer) return nullptr;

    entry.approxBytes = vbd.byteSize + ibd.byteSize;
    entry.lastUsedFrame = m_renderFrameIndex;
    entry.mesh.approxBytes = entry.approxBytes;
    entry.mesh.lastUsedFrame = m_renderFrameIndex;
    m_totalMeshBytes += entry.approxBytes;

    EnsureUploadCmdOpen();
    m_uploadCmd->writeBuffer(entry.mesh.vertexBuffer, m_vertexPackScratch.data(), vbd.byteSize);
    m_uploadCmd->writeBuffer(entry.mesh.indexBuffer, morphed.indices.data(), ibd.byteSize);
    ++m_stats.gpuUploadsThisFrame;

    auto [inserted, _] = m_morphMeshCache.emplace(cacheKey, std::move(entry));
    return &inserted->second.mesh;
}

nvrhi::TextureHandle SceneRenderer::GetOrUploadTexture(
    const std::string& key,
    bool hwSrgb,
    bool isNormalMap,
    bool generateMips
) {
    return GetOrUploadTextureEx(key, hwSrgb, isNormalMap, generateMips, nullptr);
}

nvrhi::TextureHandle SceneRenderer::GetOrUploadTextureEx(
    const std::string& key,
    bool hwSrgb,
    bool isNormalMap,
    bool generateMips,
    std::uint64_t** outFrameStamp
) {
    if (outFrameStamp) *outFrameStamp = nullptr;
    if (key.empty()) return nullptr;
    const TextureCacheKey ck{key, hwSrgb, generateMips};
    if (auto it = m_textureCache.find(ck); it != m_textureCache.end()) {
        it->second.lastUsedFrame = m_renderFrameIndex;
        if (outFrameStamp) *outFrameStamp = &it->second.lastUsedFrame;
        return it->second.texture;
    }

    const auto img = m_assets->GetTexture(key, hwSrgb, isNormalMap);
    if (!img || !img->IsValid()) return nullptr;

    // UI、体素图集及显式关闭 Mip 的像素风纹理禁止生成 Mipmap，防止跨块边界渗色
    const bool skipMips = !generateMips || (key.rfind("ui://", 0) == 0) ||
                          (key.rfind("voxel://", 0) == 0) ||
                          img->width <= 1 || img->height <= 1;
    const std::uint32_t maxDim = static_cast<std::uint32_t>(std::max(img->width, img->height));
    const std::uint32_t mipLevels = skipMips ? 1u : (1u + static_cast<std::uint32_t>(std::floor(std::log2(static_cast<double>(maxDim)))));
    const nvrhi::Format gpuFmt = hwSrgb ? nvrhi::Format::SRGBA8_UNORM : nvrhi::Format::RGBA8_UNORM;

    nvrhi::TextureDesc td;
    td.width = static_cast<std::uint32_t>(img->width);
    td.height = static_cast<std::uint32_t>(img->height);
    td.mipLevels = mipLevels;
    td.format = gpuFmt;
    td.isShaderResource = true;
    td.initialState = nvrhi::ResourceStates::ShaderResource;
    td.keepInitialState = true;
    td.debugName = key.c_str();

    auto tex = m_device->createTexture(td);
    if (!tex) return nullptr;

    EnsureUploadCmdOpen();
    m_uploadCmd->writeTexture(tex, 0, 0, img->pixels.data(), static_cast<std::size_t>(img->width) * 4u);

    std::size_t totalBytes = static_cast<std::size_t>(img->width) * static_cast<std::size_t>(img->height) * 4u;
    if (mipLevels > 1u) {
        if (img->isNormalMap == isNormalMap && img->srgb == hwSrgb &&
            img->prebuiltMips.size() == static_cast<std::size_t>(mipLevels - 1u)) {
            for (std::uint32_t mip = 1; mip < mipLevels; ++mip) {
                const auto& m = img->prebuiltMips[mip - 1u];
                m_uploadCmd->writeTexture(tex, 0, mip, m.pixels.data(), static_cast<std::size_t>(m.width) * 4u);
                totalBytes += m.pixels.size();
            }
        } else {
            // 零 Mip0 拷贝：第 1 级直接从 img->pixels.data() 下采样，后续级联复用 prevLevel
            std::vector<std::uint8_t> prevLevel;
            std::vector<std::uint8_t> nextLevel;
            const std::uint8_t* srcPtr = img->pixels.data();
            int curW = img->width;
            int curH = img->height;
            for (std::uint32_t mip = 1; mip < mipLevels; ++mip) {
                const int nextW = std::max(1, curW / 2);
                const int nextH = std::max(1, curH / 2);
                ImageDataRGBA8::BuildMipLevel(srcPtr, curW, curH, nextLevel, nextW, nextH, hwSrgb, isNormalMap);
                m_uploadCmd->writeTexture(tex, 0, mip, nextLevel.data(), static_cast<std::size_t>(nextW) * 4u);
                totalBytes += nextLevel.size();
                prevLevel.swap(nextLevel);
                srcPtr = prevLevel.data();
                curW = nextW;
                curH = nextH;
            }
        }
    }
    ++m_stats.gpuUploadsThisFrame;

    m_totalTextureBytes += totalBytes;
    auto [insIt, _] = m_textureCache.emplace(ck, CachedTextureEntry{tex, gpuFmt, td.width, td.height, totalBytes, m_renderFrameIndex});
    if (outFrameStamp) *outFrameStamp = &insIt->second.lastUsedFrame;
    EvictTexturesIfNeeded();
    return tex;
}

void SceneRenderer::EvictTexturesIfNeeded() {
    if (m_textureCache.size() <= m_maxTextureCount && m_totalTextureBytes <= m_maxTextureBytes) return;

    struct Candidate {
        std::uint64_t lastUsedFrame = 0;
        TextureCacheKey key{};
    };
    std::vector<Candidate> candidates;
    candidates.reserve(m_textureCache.size());
    for (const auto& kv : m_textureCache) {
        const bool isUi = (kv.first.key.rfind("ui://", 0) == 0);
        if (!isUi && kv.second.lastUsedFrame < m_renderFrameIndex) {
            candidates.push_back({kv.second.lastUsedFrame, kv.first});
        }
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        return a.lastUsedFrame < b.lastUsedFrame;
    });

    const std::size_t targetCount = (m_maxTextureCount * 3u) / 4u;
    const std::size_t targetBytes = (m_maxTextureBytes * 3u) / 4u;
    const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;

    for (const auto& c : candidates) {
        if (m_textureCache.size() <= targetCount && m_totalTextureBytes <= targetBytes) {
            break;
        }
        auto it = m_textureCache.find(c.key);
        if (it == m_textureCache.end()) continue;
        // 若仍在硬上限以下且最近 2 帧内使用过则保留；一旦超过硬上限则严格按 LRU 逐出
        const bool overHardLimit = (m_textureCache.size() > m_maxTextureCount) || (m_totalTextureBytes > m_maxTextureBytes);
        if (!overHardLimit && (m_renderFrameIndex - it->second.lastUsedFrame) <= 2u) {
            break;
        }
        if (it->second.texture) {
            RetireBindingSetsUsingTexture(it->second.texture.Get());
            m_retiredTextures.push_back({retireAt, std::move(it->second.texture)});
        }
        m_totalTextureBytes = (m_totalTextureBytes >= it->second.approxBytes)
            ? (m_totalTextureBytes - it->second.approxBytes) : 0;
        m_textureCache.erase(it);
        ++m_resourceCacheEpoch;
    }
}

void SceneRenderer::EvictUnusedGpuResources(const World& world) {
    const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;

    // 1. 清理已销毁实体或久未使用的 Morph 网格缓存
    for (auto it = m_morphMeshCache.begin(); it != m_morphMeshCache.end();) {
        bool deadEntity = false;
        const std::size_t tagPos = it->first.rfind("#morph:");
        if (tagPos != std::string::npos) {
            try {
                const std::uint64_t packed = std::stoull(it->first.substr(tagPos + 7));
                if (!world.IsAlive(Entity::Unpack(packed))) {
                    deadEntity = true;
                }
            } catch (...) {
            }
        }
        if (deadEntity || (m_renderFrameIndex - it->second.lastUsedFrame) > 60u) {
            RetireGpuMesh(it->second.mesh);
            it = m_morphMeshCache.erase(it);
            ++m_resourceCacheEpoch;
        } else {
            ++it;
        }
    }

    // 2. 清理已销毁实体或久未使用的显式实例化缓冲
    for (auto it = m_instanceBufferCache.begin(); it != m_instanceBufferCache.end();) {
        const bool deadEntity = !world.IsAlive(Entity::Unpack(it->first));
        if (deadEntity || (m_renderFrameIndex - it->second.lastUsedFrame) > 120u) {
            if (it->second.buffer) {
                m_retiredBuffers.push_back({retireAt, std::move(it->second.buffer)});
            }
            it = m_instanceBufferCache.erase(it);
        } else {
            ++it;
        }
    }

    // 3. 若 GPU 网格显存超出预算，按 LRU 淘汰长期未用网格
    if (m_totalMeshBytes > m_maxMeshBytes) {
        struct MeshCand {
            std::uint64_t lastUsedFrame = 0;
            std::string key;
        };
        std::vector<MeshCand> cands;
        cands.reserve(m_meshCache.size());
        for (const auto& kv : m_meshCache) {
            if (kv.second.lastUsedFrame < m_renderFrameIndex) {
                cands.push_back({kv.second.lastUsedFrame, kv.first});
            }
        }
        std::sort(cands.begin(), cands.end(), [](const MeshCand& a, const MeshCand& b) {
            return a.lastUsedFrame < b.lastUsedFrame;
        });
        const std::size_t targetBytes = (m_maxMeshBytes * 3u) / 4u;
        for (const auto& c : cands) {
            if (m_totalMeshBytes <= targetBytes) break;
            auto it = m_meshCache.find(c.key);
            if (it == m_meshCache.end()) continue;
            if ((m_renderFrameIndex - it->second.lastUsedFrame) <= 60u && m_totalMeshBytes <= m_maxMeshBytes) {
                break;
            }
            RetireGpuMesh(it->second);
            m_meshCache.erase(it);
            ++m_resourceCacheEpoch;
        }
    }

    // 4. 清理过期或跨 Epoch 的持久静态合批实例缓冲
    for (auto it = m_persistentAutoBatches.begin(); it != m_persistentAutoBatches.end();) {
        if (it->second.resourceEpoch != m_resourceCacheEpoch ||
            (m_renderFrameIndex - it->second.lastUsedFrame) > 60u) {
            if (it->second.buffer) {
                m_retiredBuffers.push_back({retireAt, std::move(it->second.buffer)});
            }
            it = m_persistentAutoBatches.erase(it);
        } else {
            ++it;
        }
    }
}

nvrhi::BindingSetHandle SceneRenderer::GetOrCreateMaterialBindingSet(const MaterialTexKey& key) {
    if (auto it = m_objectBsCache.find(key); it != m_objectBsCache.end()) {
        return it->second;
    }
    auto bs = m_device->createBindingSet(
        nvrhi::BindingSetDesc()
            .addItem(nvrhi::BindingSetItem::Sampler(0, key.sampler ? key.sampler : m_linearRepeatSampler.Get()))
            .addItem(nvrhi::BindingSetItem::Texture_SRV(1, key.tex[0]))
            .addItem(nvrhi::BindingSetItem::Texture_SRV(2, key.tex[1]))
            .addItem(nvrhi::BindingSetItem::Texture_SRV(3, key.tex[2]))
            .addItem(nvrhi::BindingSetItem::Texture_SRV(4, key.tex[3]))
            .addItem(nvrhi::BindingSetItem::Texture_SRV(5, key.tex[4])),
        m_pbrObjectLayout
    );
    m_objectBsCache.emplace(key, bs);
    return bs;
}

nvrhi::BindingSetHandle SceneRenderer::GetOrCreateTerrainBindingSet(const MaterialTexKey& key) {
    if (auto it = m_terrainBsCache.find(key); it != m_terrainBsCache.end()) {
        return it->second;
    }
    auto bs = m_device->createBindingSet(
        nvrhi::BindingSetDesc()
            .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_terrainUbo))
            .addItem(nvrhi::BindingSetItem::Texture_SRV(1, key.tex[0]))
            .addItem(nvrhi::BindingSetItem::Texture_SRV(2, key.tex[1]))
            .addItem(nvrhi::BindingSetItem::Texture_SRV(3, key.tex[2]))
            .addItem(nvrhi::BindingSetItem::Texture_SRV(4, key.tex[3]))
            .addItem(nvrhi::BindingSetItem::Texture_SRV(5, key.tex[4])),
        m_terrainObjectLayout
    );
    m_terrainBsCache.emplace(key, bs);
    return bs;
}

void SceneRenderer::RenderScene(
    World& world,
    const CameraViewOverride* cameraOverride,
    DebugDraw* debugDraw,
    const ParticleSystem* particles,
    UiCanvas* uiCanvas,
    bool updateTransforms,
    nvrhi::ITexture* directBackBuffer
) {
    if (!m_initialized) return;

    VIPTERRA_PROFILE_SCOPE(ProfileBucket::RenderSubmit);
    const auto cpuStart = std::chrono::steady_clock::now();
    m_lastFrameUsedDirectBackBuffer = false;

    ++m_renderFrameIndex;
    if (m_context && m_context->IsHeadless() && (m_renderFrameIndex % 32u) == 0u) {
        m_context->WaitIdle();
        m_device->runGarbageCollection();
    }
    FlushRetiredResources(false);

    // 1. 回读 3 帧环之前的 GPU 计时查询
    const std::size_t ringSlot = static_cast<std::size_t>(m_renderFrameIndex % m_gpuTimerRing.size());
    GpuTimerFrame& tfSlot = m_gpuTimerRing[ringSlot];
    if (tfSlot.active && tfSlot.total && m_device->pollTimerQuery(tfSlot.total)) {
        auto toMs = [&](const nvrhi::TimerQueryHandle& q) -> float {
            if (!q || !m_device->pollTimerQuery(q)) return 0.0f;
            return m_device->getTimerQueryTime(q) * 1000.0f;
        };
        m_lastGpuTimings.total = toMs(tfSlot.total);
        m_lastGpuTimings.shadow = toMs(tfSlot.shadow);
        m_lastGpuTimings.depth = toMs(tfSlot.depth);
        m_lastGpuTimings.ssao = toMs(tfSlot.ssao);
        m_lastGpuTimings.mainPbr = toMs(tfSlot.mainPbr);
        m_lastGpuTimings.post = toMs(tfSlot.post);
        m_lastGpuTimings.ui = toMs(tfSlot.ui);
        tfSlot.active = false;
    }

    // 2. 动态分辨率缩放（基于完整墙钟帧耗时 + 非对称滞回 [0.85x, 1.12x] + 最小 8 帧驻留）
    const float maxUserScale = std::clamp(m_settings.renderScale, 0.5f, 1.0f);
    if (m_settings.enableDynamicResolution) {
        ++m_dynResDwellFrames;
        const float cpuOrWallMs = m_hasWallFrameSample ? m_smoothedWallFrameMs : m_smoothedFrameMs;
        const float sampleMs = std::max(cpuOrWallMs, m_lastGpuTimings.total);
        const float targetMs = std::max(4.0f, m_settings.targetFrameMs);
        if (m_dynResDwellFrames >= 8u) {
            if (sampleMs > targetMs * 1.12f && m_effectiveRenderScale > 0.5f) {
                m_effectiveRenderScale = std::max(0.5f, m_effectiveRenderScale - 0.05f);
                m_dynResDwellFrames = 0u;
            } else if (sampleMs < targetMs * 0.85f && m_effectiveRenderScale < maxUserScale) {
                m_effectiveRenderScale = std::min(maxUserScale, m_effectiveRenderScale + 0.025f);
                m_dynResDwellFrames = 0u;
            }
        }
        m_effectiveRenderScale = std::clamp(m_effectiveRenderScale, 0.5f, maxUserScale);
    } else {
        m_effectiveRenderScale = maxUserScale;
        m_dynResDwellFrames = 8u;
    }

    const std::uint32_t desiredSceneW = std::max(2u, (static_cast<std::uint32_t>(std::lround(m_outputWidth * m_effectiveRenderScale)) + 1u) & ~1u);
    const std::uint32_t desiredSceneH = std::max(2u, (static_cast<std::uint32_t>(std::lround(m_outputHeight * m_effectiveRenderScale)) + 1u) & ~1u);
    if (desiredSceneW != m_sceneWidth || desiredSceneH != m_sceneHeight) {
        if (!CreateSceneTargets(desiredSceneW, desiredSceneH)) return;
        ++m_totalDynamicResRebuilds;
    }

    m_stats = {};
    m_stats.gpuUploadsThisFrame = m_pendingExternalGpuUploads;
    m_pendingExternalGpuUploads = 0;
    m_stats.effectiveRenderScale = m_effectiveRenderScale;
    m_stats.dynamicResRebuildCount = m_totalDynamicResRebuilds;
    m_stats.viewportWidth = m_outputWidth;
    m_stats.viewportHeight = m_outputHeight;
    m_stats.pendingRetiredResources = static_cast<std::uint32_t>(
        m_retiredBuffers.size() + m_retiredTextures.size() + m_retiredBindingSets.size()
    );
    m_stats.gpuTotalMs = m_lastGpuTimings.total;
    m_stats.gpuShadowMs = m_lastGpuTimings.shadow;
    m_stats.gpuDepthNormalMs = m_lastGpuTimings.depth;
    m_stats.gpuSsaoMs = m_lastGpuTimings.ssao;
    m_stats.gpuMainPbrMs = m_lastGpuTimings.mainPbr;
    m_stats.gpuPostMs = m_lastGpuTimings.post;
    m_stats.gpuUiMs = m_lastGpuTimings.ui;

    if (m_settings.shadowMapResolution != m_shadowResolution) {
        CreateShadowTarget(m_settings.shadowMapResolution);
    }

    // 按需懒分配 SSAO 与 Bloom 中间渲染目标
    if (m_settings.enableSSAO) {
        if (!EnsureSsaoPipelines() || !EnsureSsaoTargets()) return;
    }
    if (m_settings.enableBloom) {
        if (!EnsureBloomPipeline() || !EnsureBloomTargets()) return;
    }

    if (updateTransforms) {
        TransformSystem::UpdateAll(world);
    }

    // 3. 确定相机矩阵（使用输出宽高比保证 3D/2D 比例一致）
    const float aspect = static_cast<float>(m_outputWidth) / static_cast<float>(std::max(1u, m_outputHeight));
    Vec3 camPos(0.0f, 3.0f, 8.0f);
    Mat4 view = glm::lookAtRH(camPos, Vec3(0.0f, 0.5f, 0.0f), Vec3(0.0f, 1.0f, 0.0f));
    float camNearPlane = 0.1f;
    float camFarPlane = 500.0f;
    Mat4 proj = BuildVulkanPerspective(60.0f, aspect, camNearPlane, camFarPlane);

    if (cameraOverride && cameraOverride->enabled) {
        camPos = cameraOverride->position;
        view = cameraOverride->view;
        proj = cameraOverride->proj;
        const Mat4 invOverrideProj = glm::inverse(proj);
        auto extractViewDist = [&](float ndcZ, float fallback) noexcept {
            const Vec4 p = invOverrideProj * Vec4(0.0f, 0.0f, ndcZ, 1.0f);
            return (std::abs(p.w) > 1e-6f) ? std::max(0.01f, -(p.z / p.w)) : fallback;
        };
        camNearPlane = extractViewDist(0.0f, 0.1f);
        camFarPlane = std::max(camNearPlane + 1.0f, extractViewDist(1.0f, 500.0f));
    } else {
        Entity primaryCam = Entity::Null();
        bool foundPrimary = false;
        world.ForEach<TransformComponent, CameraComponent>([&](Entity e, TransformComponent&, CameraComponent& cam) {
            if (foundPrimary) return;
            if (const auto* tag = world.GetComponent<TagComponent>(e); tag && !tag->active) return;
            if (cam.isPrimary || primaryCam.IsNull()) {
                primaryCam = e;
                if (cam.isPrimary) foundPrimary = true;
            }
        });
        if (!primaryCam.IsNull()) {
            const auto* tf = world.GetComponent<TransformComponent>(primaryCam);
            const auto* cam = world.GetComponent<CameraComponent>(primaryCam);
            camPos = tf->GetWorldPosition();
            view = glm::inverse(tf->worldMatrix);
            camNearPlane = std::max(0.01f, cam->nearPlane);
            camFarPlane = std::max(camNearPlane + 1.0f, cam->farPlane);
            if (cam->projectionType == ProjectionType::Perspective) {
                proj = BuildVulkanPerspective(cam->fovDegrees, aspect, camNearPlane, camFarPlane);
            } else {
                const float h = cam->orthoSize;
                const float w = h * aspect;
                proj = BuildVulkanOrtho(-w, w, -h, h, camNearPlane, camFarPlane);
            }
        }
    }
    const Mat4 unjitteredProj = proj;
    const Mat4 unjitteredViewProj = unjitteredProj * view;
    if (m_settings.enableTAA) {
        static constexpr float kHalton2[8] = {0.5f, 0.25f, 0.75f, 0.125f, 0.625f, 0.375f, 0.875f, 0.0625f};
        static constexpr float kHalton3[8] = {1.0f / 3.0f, 2.0f / 3.0f, 1.0f / 9.0f, 4.0f / 9.0f, 7.0f / 9.0f, 2.0f / 9.0f, 5.0f / 9.0f, 8.0f / 9.0f};
        const std::size_t jIdx = static_cast<std::size_t>(m_renderFrameIndex % 8u);
        const float jx = (kHalton2[jIdx] - 0.5f) * 2.0f / static_cast<float>(m_sceneWidth);
        const float jy = (kHalton3[jIdx] - 0.5f) * 2.0f / static_cast<float>(m_sceneHeight);
        proj[2][0] += jx;
        proj[2][1] += jy;
    }
    const Mat4 viewProj = proj * view;
    const Mat4 invView = glm::inverse(view);
    const Vec3 camRight = glm::normalize(Vec3(invView[0]));
    const Vec3 camUp = glm::normalize(Vec3(invView[1]));
    const Vec3 camForward = glm::normalize(-Vec3(invView[2]));

    if (m_taaHistoryValid &&
        (m_taaWorldPtr != &world ||
         glm::distance(camPos, m_taaPrevCamPos) > 5.0f ||
         glm::dot(camForward, m_taaPrevCamFwd) < 0.8f)) {
        m_taaHistoryValid = false;
    }

    // 4. 环境与 IBL 延迟初始化（先查 EnvironmentComponent，无有效贴图时才生成 Fallback）
    float iblIntensity = m_settings.enableIBL ? m_settings.iblIntensity : 0.0f;
    float envRotRad = 0.0f;
    bool drawSkybox = m_settings.drawSkybox;
    float skyExposure = m_settings.exposure;
    bool appliedEnv = false;
    world.ForEach<EnvironmentComponent>([&](Entity e, EnvironmentComponent& env) {
        if (appliedEnv) return;
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) return;
        if (!env.hdriPath.empty() && env.hdriPath != m_ibl.sourceHdriPath) {
            LoadHdriEnvironment(env.hdriPath);
        }
        iblIntensity = m_settings.enableIBL ? env.intensity : 0.0f;
        envRotRad = glm::radians(env.rotationYawDeg);
        drawSkybox = env.drawSkybox && m_settings.drawSkybox;
        skyExposure = env.skyboxExposure;
        appliedEnv = true;
    });
    if (!m_ibl.valid) {
        if (!m_iblBaker.BakeFallback(m_ibl)) {
            VIPTERRA_LOG_ERROR("SceneRenderer", "Failed to bake fallback IBL");
            return;
        }
        m_pbrSceneBs.fill(nullptr);
        m_skyboxBs = nullptr;
    }

    const Frustum6 viewFrustum = ExtractFrustum(viewProj);

    // 5. 收集、视锥裁剪并优先级排序最多 16 盏光源
    struct CollectedLight {
        LightGpu gpu{};
        float score = 0.0f;
        bool isDir = false;
        bool castShadow = false;
    };
    std::vector<CollectedLight> candidateLights;
    candidateLights.reserve(24);
    std::vector<CollectedLight> clusterCandidates;
    std::vector<LightGpu> clusterLights;
    if (m_settings.enableClusteredLighting) {
        clusterCandidates.reserve(kMaxClusterLights);
        clusterLights.reserve(kMaxClusterLights);
    }
    Vec3 shadowLightDir(0.35f, -0.85f, 0.25f);
    bool hasShadowLight = false;
    float shadowBias = m_settings.shadowBias;
    float shadowNormalBias = 0.02f;

    world.ForEach<TransformComponent, LightComponent>([&](Entity e, TransformComponent& tfComp, LightComponent& lcComp) {
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) return;
        const auto* lc = &lcComp;
        const auto* tf = &tfComp;
        const Vec3 worldPos = tf->GetWorldPosition();
        const Vec3 worldDir = glm::normalize(Mat3(tf->worldMatrix) * Vec3(0.0f, 0.0f, -1.0f));

        const bool isDir = (lc->type == LightType::Directional);
        if (!isDir && !SphereInFrustum(viewFrustum, worldPos, std::max(lc->range, 0.1f))) {
            return;
        }

        CollectedLight cl;
        cl.isDir = isDir;
        cl.gpu.positionType = Vec4(worldPos, static_cast<float>(lc->type));
        cl.gpu.directionRange = Vec4(worldDir, lc->range);
        cl.gpu.colorIntensity = Vec4(lc->color, lc->intensity);
        cl.gpu.spotParams = Vec4(
            std::cos(glm::radians(lc->spotInnerAngleDeg)),
            std::cos(glm::radians(lc->spotOuterAngleDeg)),
            0.0f,
            0.0f
        );

        if (isDir) {
            // 仅允许单盏主投影方向光驱动 CSM（修复多方向光同时开启时的采样越界）
            if (lc->castShadows && !hasShadowLight) {
                hasShadowLight = true;
                shadowLightDir = worldDir;
                shadowBias = std::max(m_settings.shadowBias, lc->shadowBias);
                shadowNormalBias = lc->shadowNormalBias;
                cl.gpu.spotParams.z = 1.0f;
                cl.castShadow = true;
            }
            cl.score = 1e6f + lc->intensity + (cl.castShadow ? 1e6f : 0.0f);
            candidateLights.push_back(cl);
        } else {
            const float d2 = glm::length2(worldPos - camPos);
            cl.score = lc->intensity / (1.0f + d2 * 0.01f);
            if (m_settings.enableClusteredLighting) {
                clusterCandidates.push_back(cl);
            } else {
                candidateLights.push_back(cl);
            }
        }
    });

    if (m_settings.enableClusteredLighting && !clusterCandidates.empty()) {
        if (clusterCandidates.size() > kMaxClusterLights) {
            std::partial_sort(clusterCandidates.begin(), clusterCandidates.begin() + kMaxClusterLights, clusterCandidates.end(),
                              [](const CollectedLight& a, const CollectedLight& b) { return a.score > b.score; });
            clusterCandidates.resize(kMaxClusterLights);
        }
        for (const auto& cl : clusterCandidates) clusterLights.push_back(cl.gpu);
    }

    if (candidateLights.size() > 16u) {
        std::partial_sort(candidateLights.begin(), candidateLights.begin() + 16u, candidateLights.end(),
                          [](const CollectedLight& a, const CollectedLight& b) { return a.score > b.score; });
        candidateLights.resize(16u);
    }

    // 6. 4 级级联阴影矩阵计算与缓存键校验（投射者变化将在收集完成后校验）
    const float sp1 = std::max(1.0f, m_settings.csmSplitDistances.x);
    const float sp2 = std::max(sp1 + 0.5f, m_settings.csmSplitDistances.y);
    const float sp3 = std::max(sp2 + 0.5f, m_settings.csmSplitDistances.z);
    const float sp4 = std::max(sp3 + 0.5f, m_settings.csmSplitDistances.w);
    const Vec4 clampedCsmSplits(sp1, sp2, sp3, sp4);

    const int activeCascadeCount = (m_settings.enableShadows && hasShadowLight)
        ? std::clamp(m_settings.csmCascadeCount, 1, 4)
        : 0;
    std::array<bool, 4> renderCascade{false, false, false, false};
    std::array<Mat4, 4> candidateCascadeViewProj = m_cachedCascadeViewProj;

    if (activeCascadeCount > 0) {
        const Vec3 normLightDir = glm::normalize(shadowLightDir);
        const float dirDot = glm::dot(normLightDir, glm::normalize(m_cachedShadowLightDir));
        const bool nearGlobalChanged =
            (dirDot < 0.99995f) ||
            (m_cachedShadowWorldPtr != &world) ||
            (m_cachedCsmCascadeCount != activeCascadeCount) ||
            (m_cachedCsmSplits != clampedCsmSplits) ||
            (m_cachedShadowBias != m_settings.shadowBias) ||
            (m_cachedShadowOrthoSize != m_settings.shadowOrthoSize) ||
            (std::memcmp(&m_cachedShadowProj, &unjitteredProj, sizeof(Mat4)) != 0);
        // 远景级联 2/3 允许昼夜太阳微弱连续旋转与 FOV 平滑过渡，避免每帧无意义重绘
        const bool farGlobalChanged =
            (dirDot < 0.99985f) ||
            (m_cachedShadowWorldPtr != &world) ||
            (m_cachedCsmCascadeCount != activeCascadeCount) ||
            (m_cachedCsmSplits != clampedCsmSplits) ||
            (m_cachedShadowBias != m_settings.shadowBias) ||
            (m_cachedShadowOrthoSize != m_settings.shadowOrthoSize) ||
            (std::abs(unjitteredProj[1][1] - m_cachedShadowProj[1][1]) > 0.05f);

        if (nearGlobalChanged) {
            for (int c = 0; c < 2; ++c) m_shadowCascadeValid[c] = false;
        }
        if (farGlobalChanged) {
            InvalidateShadowCascades();
            m_cachedShadowLightDir = normLightDir;
            m_cachedShadowWorldPtr = &world;
            m_cachedCsmCascadeCount = activeCascadeCount;
            m_cachedCsmSplits = clampedCsmSplits;
            m_cachedShadowBias = m_settings.shadowBias;
            m_cachedShadowOrthoSize = m_settings.shadowOrthoSize;
            m_cachedShadowProj = unjitteredProj;
        }

        const Mat4 invVp = glm::inverse(unjitteredViewProj);
        Vec3 nearWorld[4]{};
        Vec3 farWorld[4]{};
        const Vec2 ndcCorners[4] = {{-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f}};
        float zNearView = 0.1f;
        float zFarView = 500.0f;
        for (int k = 0; k < 4; ++k) {
            Vec4 nw = invVp * Vec4(ndcCorners[k], 0.0f, 1.0f);
            Vec4 fw = invVp * Vec4(ndcCorners[k], 1.0f, 1.0f);
            nw /= nw.w;
            fw /= fw.w;
            nearWorld[k] = Vec3(nw);
            farWorld[k] = Vec3(fw);
            if (k == 0) {
                zNearView = -(view * nw).z;
                zFarView = -(view * fw).z;
            }
        }

        float splits[5] = {
            std::max(0.05f, zNearView),
            clampedCsmSplits.x,
            clampedCsmSplits.y,
            clampedCsmSplits.z,
            clampedCsmSplits.w
        };
        for (int s = 1; s < 5; ++s) {
            splits[s] = std::max(splits[s], splits[s - 1] + 0.5f);
        }
        const float denom = std::max(zFarView - zNearView, 1e-3f);
        const Vec3 safeUp = (std::abs(glm::dot(normLightDir, Vec3(0.0f, 1.0f, 0.0f))) > 0.98f)
            ? Vec3(0.0f, 0.0f, 1.0f)
            : Vec3(0.0f, 1.0f, 0.0f);
        const float layerRes = static_cast<float>(m_shadowLayerResolution);

        for (int c = 0; c < activeCascadeCount; ++c) {
            const std::uint64_t cadence = (c == 2)
                ? std::max<std::uint64_t>(1u, m_settings.csmFarCascade2Cadence)
                : ((c == 3) ? std::max<std::uint64_t>(1u, m_settings.csmFarCascade3Cadence) : 1u);
            const bool canReuseCam = (c >= 2) && m_shadowCascadeValid[c] &&
                                     (((m_renderFrameIndex + static_cast<std::uint64_t>(c)) % cadence) != 0u) &&
                                     glm::length2(camPos - m_cachedShadowCamPos[c]) < 4.0f &&
                                     glm::dot(camForward, m_cachedShadowCamFwd[c]) > 0.999f &&
                                     glm::dot(camUp, m_cachedShadowCamUp[c]) > 0.999f;
            if (canReuseCam) continue;

            renderCascade[c] = true;
            const float t0 = std::clamp((splits[c] - zNearView) / denom, 0.0f, 1.0f);
            const float t1 = std::clamp((splits[c + 1] - zNearView) / denom, 0.0f, 1.0f);
            Vec3 corners[8]{};
            Vec3 center(0.0f);
            for (int k = 0; k < 4; ++k) {
                corners[k] = glm::mix(nearWorld[k], farWorld[k], t0);
                corners[k + 4] = glm::mix(nearWorld[k], farWorld[k], t1);
                center += corners[k] + corners[k + 4];
            }
            center /= 8.0f;

            float radius = 1.0f;
            for (int k = 0; k < 8; ++k) {
                radius = std::max(radius, glm::length(corners[k] - center));
            }
            radius = std::ceil(radius * 16.0f) / 16.0f;

            const Mat4 lightView = glm::lookAtRH(center - normLightDir * (radius + 60.0f), center, safeUp);
            const Mat4 lightProj = BuildVulkanOrtho(-radius, radius, -radius, radius, 0.5f, radius * 2.0f + 120.0f);
            Mat4 lvProj = lightProj * lightView;
            Vec4 shadowOrigin = lvProj * Vec4(0.0f, 0.0f, 0.0f, 1.0f);
            shadowOrigin *= (layerRes * 0.5f);
            const Vec4 rounded = glm::round(shadowOrigin);
            const Vec4 offset = (rounded - shadowOrigin) * (2.0f / layerRes);
            lvProj[3][0] += offset.x;
            lvProj[3][1] += offset.y;

            candidateCascadeViewProj[c] = lvProj;
        }
    } else {
        InvalidateShadowCascades();
    }

    // 7. 重置可复用帧收集容器（稳态零堆分配）
    m_frameObjects.clear();
    m_frameBones.clear();
    m_frameAnimBoneBase.clear();
    m_frameAutoInstances.clear();
    m_opaqueDraws.clear();
    m_blendDraws.clear();
    m_autoInstCandidates.clear();
    m_instancedDraws.clear();
    m_terrainDraws.clear();

    // 始终保留至少 1 个单位骨骼矩阵，防止 BoneSSBO 空写入
    m_frameBones.push_back(Mat4(1.0f));

    auto hashString64 = [](const std::string& s) noexcept -> std::uint64_t {
        std::uint64_t h = 14695981039346656037ull;
        for (unsigned char c : s) {
            h ^= c;
            h *= 1099511628211ull;
        }
        return h;
    };
    auto hashPbrMaterial = [&](const PbrMaterialData& mat) noexcept -> std::uint64_t {
        std::uint64_t h = 14695981039346656037ull;
        auto mix = [&](const void* ptr, std::size_t sz) noexcept {
            const auto* bytes = static_cast<const std::uint8_t*>(ptr);
            for (std::size_t i = 0; i < sz; ++i) {
                h ^= bytes[i];
                h *= 1099511628211ull;
            }
        };
        auto mixStr = [&](const std::string& s) noexcept {
            const std::uint64_t sh = hashString64(s);
            mix(&sh, sizeof(sh));
        };
        mix(&mat.baseColorFactor, sizeof(mat.baseColorFactor));
        mix(&mat.metallicFactor, sizeof(mat.metallicFactor));
        mix(&mat.roughnessFactor, sizeof(mat.roughnessFactor));
        mix(&mat.normalScale, sizeof(mat.normalScale));
        mix(&mat.occlusionStrength, sizeof(mat.occlusionStrength));
        mix(&mat.emissiveFactor, sizeof(mat.emissiveFactor));
        mix(&mat.alphaCutoff, sizeof(mat.alphaCutoff));
        mix(&mat.alphaMode, sizeof(mat.alphaMode));
        mix(&mat.nearestFilter, sizeof(mat.nearestFilter));
        mix(&mat.voxelDynamicLighting, sizeof(mat.voxelDynamicLighting));
        mix(&mat.uvScale, sizeof(mat.uvScale));
        mix(&mat.uvOffset, sizeof(mat.uvOffset));
        mix(&mat.shadingModel, sizeof(mat.shadingModel));
        mix(&mat.toonShadowThreshold, sizeof(mat.toonShadowThreshold));
        mix(&mat.toonShadowSmoothness, sizeof(mat.toonShadowSmoothness));
        mix(&mat.windStrength, sizeof(mat.windStrength));
        mix(&mat.toonShadowColor, sizeof(mat.toonShadowColor));
        mix(&mat.windFrequency, sizeof(mat.windFrequency));
        mix(&mat.rimColor, sizeof(mat.rimColor));
        mix(&mat.rimPower, sizeof(mat.rimPower));
        mix(&mat.rimIntensity, sizeof(mat.rimIntensity));
        mix(&mat.waterWaveScale, sizeof(mat.waterWaveScale));
        mix(&mat.waterWaveSpeed, sizeof(mat.waterWaveSpeed));
        mix(&mat.outlineWidth, sizeof(mat.outlineWidth));
        mix(&mat.outlineColor, sizeof(mat.outlineColor));
        mixStr(mat.baseColorTexture);
        mixStr(mat.normalTexture);
        mixStr(mat.metallicRoughnessTexture);
        mixStr(mat.occlusionTexture);
        mixStr(mat.emissiveTexture);
        return h;
    };

    auto populateObjectMaterial = [&](ObjectGpuData& dst, const PbrMaterialData& mat, const Mat4& worldMat,
                                      bool receiveShadows, MaterialTexKey& outMatKey,
                                      std::array<std::uint64_t*, 5>* outTexStamps = nullptr) {
        dst.model = worldMat;
        dst.baseColorFactor = mat.baseColorFactor;
        dst.materialParams = Vec4(mat.metallicFactor, mat.roughnessFactor, mat.normalScale, mat.occlusionStrength);
        dst.emissiveAlpha = Vec4(mat.emissiveFactor, mat.alphaCutoff);

        const bool genMips = !mat.nearestFilter && !mat.voxelDynamicLighting;
        std::uint64_t* s0 = nullptr, *s1 = nullptr, *s2 = nullptr, *s3 = nullptr, *s4 = nullptr;
        nvrhi::TextureHandle baseTex = GetOrUploadTextureEx(mat.baseColorTexture, true, false, genMips, &s0);
        nvrhi::TextureHandle normalTex = GetOrUploadTextureEx(mat.normalTexture, false, true, genMips, &s1);
        nvrhi::TextureHandle mrTex = GetOrUploadTextureEx(mat.metallicRoughnessTexture, false, false, genMips, &s2);
        nvrhi::TextureHandle aoTex = GetOrUploadTextureEx(mat.occlusionTexture, false, false, genMips, &s3);
        nvrhi::TextureHandle emTex = GetOrUploadTextureEx(mat.emissiveTexture, true, false, genMips, &s4);
        if (outTexStamps) {
            *outTexStamps = {s0, s1, s2, s3, s4};
        }

        dst.texFlags = Vec4(baseTex ? 1.0f : 0.0f, normalTex ? 1.0f : 0.0f, mrTex ? 1.0f : 0.0f, aoTex ? 1.0f : 0.0f);
        dst.extraFlags = Vec4(emTex ? 1.0f : 0.0f, static_cast<float>(mat.alphaMode),
                              receiveShadows ? 1.0f : 0.0f, mat.nearestFilter ? 1.0f : 0.0f);
        dst.uvTransform = Vec4(mat.uvScale, mat.uvOffset);
        dst.styleParams = Vec4(static_cast<float>(mat.shadingModel), mat.toonShadowThreshold, mat.toonShadowSmoothness, mat.windStrength);
        dst.toonShadowParams = Vec4(mat.toonShadowColor, mat.windFrequency);
        dst.rimParams = Vec4(mat.rimColor, mat.rimPower);
        dst.waterRimExtra = Vec4(mat.rimIntensity, mat.waterWaveScale, mat.waterWaveSpeed, mat.outlineWidth);
        dst.outlineColor = mat.outlineColor;
        dst.voxelFlags = Vec4(mat.voxelDynamicLighting ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f);

        outMatKey.sampler = mat.nearestFilter ? m_nearestRepeatSampler.Get() : m_linearRepeatSampler.Get();
        outMatKey.tex = {
            baseTex ? baseTex.Get() : m_whiteTex.Get(),
            normalTex ? normalTex.Get() : m_flatNormalTex.Get(),
            mrTex ? mrTex.Get() : m_whiteTex.Get(),
            aoTex ? aoTex.Get() : m_whiteTex.Get(),
            emTex ? emTex.Get() : m_blackTex.Get()
        };
    };

    // 7A. 收集 MeshRendererComponent（零堆分配 ForEach + 实体句柄缓存 + 紧致 ObjectSSBO）
    const auto* terrainPool = world.GetPool<TerrainComponent>();
    const auto* tagPool = world.GetPool<TagComponent>();
    const auto* lodPool = world.GetPool<LodGroupComponent>();
    const auto* animPool = world.GetPool<AnimatorComponent>();
    const auto* skelPool = world.GetPool<SkeletonLinkComponent>();
    const bool hasAnyTerrain = terrainPool && terrainPool->Size() > 0;
    const bool hasAnyLod = lodPool && lodPool->Size() > 0;
    const bool hasAnyAnim = animPool && animPool->Size() > 0;
    const bool hasAnySkel = skelPool && skelPool->Size() > 0;
    const std::uint64_t currentAssetGen = m_assets->GetGeneration();

    world.ForEach<TransformComponent, MeshRendererComponent>([&](Entity e, TransformComponent& tf, MeshRendererComponent& mr) {
        if (hasAnyTerrain && terrainPool->Get(e) != nullptr) return;
        if (tagPool) {
            if (const auto* tag = tagPool->Get(e); tag && !tag->active) return;
        }
        if (!mr.visible) return;

        const float distSq = glm::length2(tf.GetWorldPosition() - camPos);
        const LodGroupComponent* lod = hasAnyLod ? lodPool->Get(e) : nullptr;
        const std::string* activeMeshPath = &mr.meshPath;
        if (lod) {
            const float dist = std::sqrt(distSq);
            if (lod->cullDistance > 0.0f && dist > lod->cullDistance) return;
            for (const auto& lvl : lod->levels) {
                if (dist <= lvl.maxDistance && !lvl.meshPath.empty()) {
                    activeMeshPath = &lvl.meshPath;
                    break;
                }
            }
        }

        const AnimatorComponent* anim = nullptr;
        Entity animEnt = Entity::Null();
        if (hasAnyAnim) {
            if (const auto* directAnim = animPool->Get(e)) {
                animEnt = e;
                anim = directAnim;
            } else if (hasAnySkel) {
                animEnt = AnimationSystem::ResolveAnimatorEntity(world, e, false);
                anim = animEnt.IsNull() ? nullptr : animPool->Get(animEnt);
            }
        }

        const GpuMesh* gpuMesh = nullptr;
        bool isMorph = false;
        const bool hasMorph = anim && !anim->morphWeights.empty();
        if (hasMorph) {
            const std::string resolvedKey = (!activeMeshPath->empty()) ? *activeMeshPath : AssetManager::PrimitiveKey(mr.primitive);
            const auto cpuMesh = m_assets->GetMesh(resolvedKey, mr.primitive);
            if (cpuMesh && !cpuMesh->morphTargets.empty() && !cpuMesh->vertices.empty() && !cpuMesh->indices.empty()) {
                isMorph = true;
                const std::string morphKey = resolvedKey + "#morph:" + std::to_string(e.Pack());
                gpuMesh = GetOrUploadMorphedMesh(morphKey, *cpuMesh, anim->morphWeights);
            }
        }

        const std::uint32_t eIdx = e.index;
        if (eIdx >= m_entityRenderCache.size()) {
            m_entityRenderCache.resize(static_cast<std::size_t>(eIdx) + 1u);
        }
        EntityRenderCacheEntry& cache = m_entityRenderCache[eIdx];
        const std::uint64_t meshPathHash = hashString64(*activeMeshPath);
        const std::uint64_t matHash = hashPbrMaterial(mr.material);
        const bool canUseCache = !isMorph &&
            cache.worldPtr == &world &&
            cache.entityGen == e.generation &&
            cache.assetGen == currentAssetGen &&
            cache.resourceEpoch == m_resourceCacheEpoch &&
            cache.meshPathHash == meshPathHash &&
            cache.primitive == mr.primitive &&
            cache.matHash == matHash &&
            cache.receiveShadows == mr.receiveShadows &&
            cache.mesh != nullptr;

        if (canUseCache) {
            gpuMesh = cache.mesh;
            const_cast<GpuMesh*>(gpuMesh)->lastUsedFrame = m_renderFrameIndex;
            for (std::uint64_t* stamp : cache.texFrameStamps) {
                if (stamp) *stamp = m_renderFrameIndex;
            }
        } else {
            if (!gpuMesh) {
                gpuMesh = GetOrUploadMesh(*activeMeshPath, mr.primitive);
            }
            if (!gpuMesh || gpuMesh->indexCount == 0) return;
            cache.worldPtr = &world;
            cache.entityGen = e.generation;
            cache.assetGen = currentAssetGen;
            cache.resourceEpoch = m_resourceCacheEpoch;
            cache.meshPathHash = meshPathHash;
            cache.primitive = mr.primitive;
            cache.matHash = matHash;
            cache.receiveShadows = mr.receiveShadows;
            // 形变网格生命周期由 m_morphMeshCache 单独管理，禁止缓存裸指针导致驱逐悬空解引用
            cache.mesh = isMorph ? nullptr : gpuMesh;
            populateObjectMaterial(cache.matTemplate, mr.material, Mat4(1.0f), mr.receiveShadows, cache.matKey, &cache.texFrameStamps);
        }

        if (!gpuMesh || gpuMesh->indexCount == 0) return;

        // 按骨骼矩阵求保守蒙皮包围盒
        AABB localBounds = gpuMesh->bounds;
        if (anim && !anim->boneMatrices.empty()) {
            AABB skinnedLocal;
            const std::size_t boneCount = std::min<std::size_t>(anim->boneMatrices.size(), 128u);
            if (!gpuMesh->boneLocalBounds.empty()) {
                const std::size_t n = std::min(boneCount, gpuMesh->boneLocalBounds.size());
                for (std::size_t b = 0; b < n; ++b) {
                    if (gpuMesh->boneLocalBounds[b].valid) {
                        skinnedLocal.Expand(TransformAabb(gpuMesh->boneLocalBounds[b], anim->boneMatrices[b]));
                    }
                }
            } else if (localBounds.valid) {
                for (std::size_t b = 0; b < boneCount; ++b) {
                    skinnedLocal.Expand(TransformAabb(localBounds, anim->boneMatrices[b]));
                }
            }
            if (skinnedLocal.valid) {
                localBounds = skinnedLocal;
            }
        }

        AABB worldBounds = TransformAabb(localBounds, tf.worldMatrix);
        if (mr.material.windStrength > 0.0001f && worldBounds.valid) {
            const float pad = mr.material.windStrength * 4.0f;
            worldBounds.min.x -= pad; worldBounds.min.z -= pad;
            worldBounds.max.x += pad; worldBounds.max.z += pad;
        }
        const bool inMainView = AabbInFrustum(viewFrustum, worldBounds);
        if (!inMainView && !mr.castShadows) return;

        if (inMainView) ++m_stats.visibleMeshCount;

        std::uint32_t boneBase = kNoSkinBoneBase;
        std::uint32_t boneCount = 0u;
        if (anim && !anim->boneMatrices.empty()) {
            const std::uint32_t clampedCount = static_cast<std::uint32_t>(std::min<std::size_t>(anim->boneMatrices.size(), 128u));
            boneCount = clampedCount;
            const std::uint64_t animKey = animEnt.Pack();
            auto bIt = m_frameAnimBoneBase.find(animKey);
            if (bIt != m_frameAnimBoneBase.end()) {
                boneBase = bIt->second;
            } else {
                boneBase = static_cast<std::uint32_t>(m_frameBones.size());
                m_frameBones.insert(m_frameBones.end(), anim->boneMatrices.begin(), anim->boneMatrices.begin() + clampedCount);
                m_frameAnimBoneBase.emplace(animKey, boneBase);
            }
            ++m_stats.skinnedMeshCount;
            if (inMainView) ++m_stats.skinnedVisibleCount;
        }

        const bool isBlend = (mr.material.alphaMode == AlphaMode::Blend) ||
                             (mr.material.shadingModel == ShadingModel::Water);
        const std::uint8_t bucket = isBlend ? 2u : (mr.material.doubleSided ? 1u : 0u);
        const std::uint8_t shadingModel = static_cast<std::uint8_t>(mr.material.shadingModel);
        const bool hasOutline = (mr.material.shadingModel == ShadingModel::Toon && mr.material.outlineWidth > 0.0005f);
        const bool canAutoInst = !isBlend && (boneBase == kNoSkinBoneBase) && !isMorph && !hasOutline && !mr.material.voxelDynamicLighting;

        // 仅允许未旋转/轴对齐正交旋转的实心立方体作为软件 Hi-Z 保守遮挡体，防止斜放物体包围盒虚胖误剔除
        auto isAxisAlignedMatrix = [](const Mat4& m) noexcept {
            for (int c = 0; c < 3; ++c) {
                const Vec3 col(std::abs(m[c][0]), std::abs(m[c][1]), std::abs(m[c][2]));
                const float maxVal = std::max(col.x, std::max(col.y, col.z));
                if (maxVal <= 1e-6f) return false;
                const float tol = 1e-3f * maxVal;
                int nonZero = 0;
                if (col.x > tol) ++nonZero;
                if (col.y > tol) ++nonZero;
                if (col.z > tol) ++nonZero;
                if (nonZero != 1) return false;
            }
            return true;
        };
        const bool conservativeOccluder = !isBlend && (mr.primitive == PrimitiveMeshType::Cube) && isAxisAlignedMatrix(tf.worldMatrix);

        if (canAutoInst && inMainView) {
            AutoInstCandidate cand;
            cand.mesh = gpuMesh;
            cand.matKey = cache.matKey;
            cand.matHash = matHash;
            cand.shadingModel = shadingModel;
            cand.bucket = bucket;
            cand.castShadows = mr.castShadows;
            cand.isAlphaMask = (mr.material.alphaMode == AlphaMode::Mask);
            cand.conservativeOccluder = conservativeOccluder;
            cand.camDistSq = distSq;
            cand.entityPacked = e.Pack();
            cand.worldMatrix = tf.worldMatrix;
            cand.worldBounds = worldBounds;
            cand.matTemplate = cache.matTemplate;
            m_autoInstCandidates.push_back(cand);
            return;
        }

        const std::uint32_t objIdx = static_cast<std::uint32_t>(m_frameObjects.size());
        m_frameObjects.push_back(cache.matTemplate);
        m_frameObjects.back().model = tf.worldMatrix;

        DrawItem item;
        item.mesh = gpuMesh;
        item.matKey = cache.matKey;
        item.objectIdx = objIdx;
        item.boneBase = boneBase;
        item.boneCount = boneCount;
        item.shadingModel = shadingModel;
        item.bucket = bucket;
        item.castShadows = mr.castShadows;
        item.hasOutline = hasOutline;
        item.voxelDynamic = mr.material.voxelDynamicLighting;
        item.isMorph = isMorph;
        item.isAlphaMask = (mr.material.alphaMode == AlphaMode::Mask);
        item.conservativeOccluder = conservativeOccluder;
        item.inMainView = inMainView;
        item.camDistSq = distSq;
        item.worldCenter = worldBounds.valid ? worldBounds.Center() : tf.GetWorldPosition();
        item.worldRadius = worldBounds.valid ? glm::length(worldBounds.Extents()) : 1.0f;
        item.worldBounds = worldBounds;

        if (isBlend) {
            if (inMainView) m_blendDraws.push_back(item);
        } else {
            m_opaqueDraws.push_back(item);
        }
    });

    // 7B. 持久静态自动合批实例化（>= 4 个相同 mesh + shadingModel + bucket + 材质；稳态零 SSBO 重传）
    auto emitSingleFromCand = [&](const AutoInstCandidate& c) {
        const std::uint32_t objIdx = static_cast<std::uint32_t>(m_frameObjects.size());
        m_frameObjects.push_back(c.matTemplate);
        m_frameObjects.back().model = c.worldMatrix;
        DrawItem item;
        item.mesh = c.mesh;
        item.matKey = c.matKey;
        item.objectIdx = objIdx;
        item.boneBase = kNoSkinBoneBase;
        item.boneCount = 0u;
        item.shadingModel = c.shadingModel;
        item.bucket = c.bucket;
        item.castShadows = c.castShadows;
        item.isAlphaMask = c.isAlphaMask;
        item.conservativeOccluder = c.conservativeOccluder;
        item.inMainView = true;
        item.camDistSq = c.camDistSq;
        item.worldCenter = c.worldBounds.valid ? c.worldBounds.Center() : Vec3(c.worldMatrix[3]);
        item.worldRadius = c.worldBounds.valid ? glm::length(c.worldBounds.Extents()) : 1.0f;
        item.worldBounds = c.worldBounds;
        m_opaqueDraws.push_back(item);
    };

    if (m_autoInstCandidates.size() >= 4u) {
        std::vector<std::size_t> order(m_autoInstCandidates.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;

        const auto& cFirst = m_autoInstCandidates[0];
        bool allSameKey = true;
        for (std::size_t i = 1; i < m_autoInstCandidates.size(); ++i) {
            const auto& ci = m_autoInstCandidates[i];
            if (ci.mesh != cFirst.mesh || ci.shadingModel != cFirst.shadingModel || ci.bucket != cFirst.bucket ||
                ci.castShadows != cFirst.castShadows ||
                ci.matHash != cFirst.matHash || ci.matKey.sampler != cFirst.matKey.sampler || ci.matKey.tex != cFirst.matKey.tex) {
                allSameKey = false;
                break;
            }
        }
        if (!allSameKey) {
            std::sort(order.begin(), order.end(), [&](std::size_t ia, std::size_t ib) {
                const auto& a = m_autoInstCandidates[ia];
                const auto& b = m_autoInstCandidates[ib];
                if (a.mesh != b.mesh) return a.mesh < b.mesh;
                if (a.shadingModel != b.shadingModel) return a.shadingModel < b.shadingModel;
                if (a.bucket != b.bucket) return a.bucket < b.bucket;
                if (a.castShadows != b.castShadows) return a.castShadows < b.castShadows;
                if (a.matKey.sampler != b.matKey.sampler) return a.matKey.sampler < b.matKey.sampler;
                if (a.matKey.tex != b.matKey.tex) return a.matKey.tex < b.matKey.tex;
                return a.matHash < b.matHash;
            });
        }

        std::size_t runBegin = 0;
        while (runBegin < order.size()) {
            const auto& k0 = m_autoInstCandidates[order[runBegin]];
            std::size_t runEnd = runBegin + 1u;
            while (runEnd < order.size()) {
                const auto& kr = m_autoInstCandidates[order[runEnd]];
                if (kr.mesh != k0.mesh || kr.shadingModel != k0.shadingModel || kr.bucket != k0.bucket ||
                    kr.castShadows != k0.castShadows ||
                    kr.matKey.sampler != k0.matKey.sampler || kr.matKey.tex != k0.matKey.tex || kr.matHash != k0.matHash) {
                    break;
                }
                ++runEnd;
            }

            const std::size_t runLen = runEnd - runBegin;
            if (runLen >= 4u) {
                const std::uint32_t sharedObjIdx = static_cast<std::uint32_t>(m_frameObjects.size());
                m_frameObjects.push_back(k0.matTemplate);
                m_frameObjects.back().model = Mat4(1.0f);

                bool anyCastShadow = false;
                AABB mergedBounds;
                std::uint64_t contentHash = 14695981039346656037ull;
                auto mixHash = [&](const void* ptr, std::size_t sz) noexcept {
                    const auto* bytes = static_cast<const std::uint8_t*>(ptr);
                    for (std::size_t i = 0; i < sz; ++i) {
                        contentHash ^= bytes[i];
                        contentHash *= 1099511628211ull;
                    }
                };
                for (std::size_t r = runBegin; r < runEnd; ++r) {
                    const auto& c = m_autoInstCandidates[order[r]];
                    anyCastShadow = anyCastShadow || c.castShadows;
                    mergedBounds.Expand(c.worldBounds);
                    mixHash(&c.entityPacked, sizeof(c.entityPacked));
                    mixHash(&c.worldMatrix, sizeof(c.worldMatrix));
                }

                const PersistentAutoBatchKey bKey{k0.mesh, k0.shadingModel, k0.bucket, k0.castShadows, k0.matKey, k0.matHash};
                auto& batch = m_persistentAutoBatches[bKey];
                batch.lastUsedFrame = m_renderFrameIndex;
                const bool cacheHit = batch.buffer &&
                                      batch.resourceEpoch == m_resourceCacheEpoch &&
                                      batch.uploadedCount == static_cast<std::uint32_t>(runLen) &&
                                      batch.uploadedHash == contentHash;
                if (!cacheHit) {
                    if (!batch.buffer || runLen > batch.capacity) {
                        if (batch.buffer) {
                            const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
                            m_retiredBuffers.push_back({retireAt, std::move(batch.buffer)});
                        }
                        batch.capacity = std::max<std::size_t>(runLen, 64u);
                        nvrhi::BufferDesc bd;
                        bd.byteSize = batch.capacity * sizeof(InstanceGpuData);
                        bd.isVertexBuffer = true;
                        bd.initialState = nvrhi::ResourceStates::VertexBuffer;
                        bd.keepInitialState = true;
                        bd.debugName = "SceneRenderer_PersistentAutoBatchVB";
                        batch.buffer = m_device->createBuffer(bd);
                    }
                    if (batch.buffer) {
                        m_frameAutoInstances.clear();
                        m_frameAutoInstances.reserve(runLen);
                        for (std::size_t r = runBegin; r < runEnd; ++r) {
                            m_frameAutoInstances.push_back({m_autoInstCandidates[order[r]].worldMatrix, Vec4(1.0f)});
                        }
                        const std::size_t bytes = m_frameAutoInstances.size() * sizeof(InstanceGpuData);
                        EnsureUploadCmdOpen();
                        m_uploadCmd->writeBuffer(batch.buffer, m_frameAutoInstances.data(), bytes);
                        ++m_stats.gpuUploadsThisFrame;
                        m_stats.ssboUploadBytesThisFrame += bytes;
                        batch.uploadedCount = static_cast<std::uint32_t>(runLen);
                        batch.uploadedHash = contentHash;
                        batch.resourceEpoch = m_resourceCacheEpoch;
                    }
                }

                InstancedDrawItem idi;
                idi.mesh = k0.mesh;
                idi.instanceBuffer = batch.buffer.Get();
                idi.firstInstance = 0;
                idi.instanceCount = static_cast<std::uint32_t>(runLen);
                idi.matKey = k0.matKey;
                idi.objectIdx = sharedObjIdx;
                idi.shadingModel = k0.shadingModel;
                idi.bucket = k0.bucket;
                idi.castShadows = anyCastShadow;
                idi.isAlphaMask = k0.isAlphaMask;
                idi.isAutoInstanced = true;
                idi.worldBounds = mergedBounds;
                m_stats.autoInstancedInstances += static_cast<std::uint32_t>(runLen);
                m_instancedDraws.push_back(idi);
            } else {
                for (std::size_t r = runBegin; r < runEnd; ++r) {
                    emitSingleFromCand(m_autoInstCandidates[order[r]]);
                }
            }
            runBegin = runEnd;
        }
    } else {
        for (const auto& c : m_autoInstCandidates) {
            emitSingleFromCand(c);
        }
    }

    // 7C. 收集显式 InstancedMeshComponent
    world.ForEach<TransformComponent, InstancedMeshComponent>([&](Entity e, TransformComponent& tfComp, InstancedMeshComponent& icComp) {
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) return;
        auto* ic = &icComp;
        if (!ic->visible || ic->transforms.empty()) return;

        const GpuMesh* gpuMesh = GetOrUploadMesh(ic->meshPath, ic->primitive);
        if (!gpuMesh || gpuMesh->indexCount == 0) return;

        auto& ib = m_instanceBufferCache[e.Pack()];
        ib.lastUsedFrame = m_renderFrameIndex;
        const std::uint32_t instCount = static_cast<std::uint32_t>(ic->transforms.size());
        if (ic->dirty || !ib.buffer || instCount != ib.instanceCount) {
            std::vector<InstanceGpuData> gpuInst(instCount);
            AABB localInstBounds;
            for (std::uint32_t i = 0; i < instCount; ++i) {
                gpuInst[i].model = ic->transforms[i];
                gpuInst[i].color = (i < ic->colors.size()) ? ic->colors[i] : Vec4(1.0f);
                localInstBounds.Expand(TransformAabb(gpuMesh->bounds, ic->transforms[i]));
            }
            if (!ib.buffer || instCount > ib.capacity) {
                if (ib.buffer) {
                    const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
                    m_retiredBuffers.push_back({retireAt, std::move(ib.buffer)});
                }
                ib.capacity = std::max<std::size_t>(instCount, 64u);
                nvrhi::BufferDesc bd;
                bd.byteSize = ib.capacity * sizeof(InstanceGpuData);
                bd.isVertexBuffer = true;
                bd.initialState = nvrhi::ResourceStates::VertexBuffer;
                bd.keepInitialState = true;
                bd.debugName = "ExplicitInstancedVB";
                ib.buffer = m_device->createBuffer(bd);
            }
            if (ib.buffer) {
                EnsureUploadCmdOpen();
                m_uploadCmd->writeBuffer(ib.buffer, gpuInst.data(), gpuInst.size() * sizeof(InstanceGpuData));
                ++m_stats.gpuUploadsThisFrame;
            }
            ib.instanceCount = instCount;
            ib.localBounds = localInstBounds;
            ic->dirty = false;
        }
        if (!ib.buffer) return;

        const auto* tf = &tfComp;
        const AABB worldBounds = TransformAabb(ib.localBounds, tf->worldMatrix);
        if (!AabbInFrustum(viewFrustum, worldBounds) && !ic->castShadows) return;

        const std::uint32_t objIdx = static_cast<std::uint32_t>(m_frameObjects.size());
        m_frameObjects.emplace_back();
        MaterialTexKey matKey;
        populateObjectMaterial(m_frameObjects.back(), ic->material, tf->worldMatrix, ic->receiveShadows, matKey);

        const bool isBlend = (ic->material.alphaMode == AlphaMode::Blend) ||
                             (ic->material.shadingModel == ShadingModel::Water);
        InstancedDrawItem idi;
        idi.mesh = gpuMesh;
        idi.instanceBuffer = ib.buffer.Get();
        idi.firstInstance = 0;
        idi.instanceCount = ib.instanceCount;
        idi.matKey = matKey;
        idi.objectIdx = objIdx;
        idi.shadingModel = static_cast<std::uint8_t>(ic->material.shadingModel);
        idi.bucket = isBlend ? 2u : (ic->material.doubleSided ? 1u : 0u);
        idi.castShadows = ic->castShadows;
        idi.isAlphaMask = (ic->material.alphaMode == AlphaMode::Mask);
        idi.worldBounds = worldBounds;
        m_instancedDraws.push_back(idi);
    });

    // 7D. 收集 TerrainComponent（同步压入 ObjectSSBO 以支持阴影与 DepthNormal + 块级视锥裁剪）
    world.ForEach<TransformComponent, TerrainComponent>([&](Entity e, TransformComponent& tfComp, TerrainComponent& tcComp) {
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) return;
        const auto* tc = &tcComp;
        if (tc->meshKey.empty()) return;

        const GpuMesh* tMesh = GetOrUploadMesh(tc->meshKey, PrimitiveMeshType::None);
        if (!tMesh || tMesh->indexCount == 0) return;

        const auto* tf = &tfComp;
        const AABB worldBounds = TransformAabb(tMesh->bounds, tf->worldMatrix);
        if (!AabbInFrustum(viewFrustum, worldBounds) && !tc->castShadows) return;

        const std::uint32_t objIdx = static_cast<std::uint32_t>(m_frameObjects.size());
        m_frameObjects.emplace_back();
        m_frameObjects.back().model = tf->worldMatrix;

        nvrhi::TextureHandle splatTex = GetOrUploadTexture(tc->splatmapPath, false, false, false);
        nvrhi::TextureHandle l0 = GetOrUploadTexture(tc->layerAlbedoPaths[0], true, false, true);
        nvrhi::TextureHandle l1 = GetOrUploadTexture(tc->layerAlbedoPaths[1], true, false, true);
        nvrhi::TextureHandle l2 = GetOrUploadTexture(tc->layerAlbedoPaths[2], true, false, true);
        nvrhi::TextureHandle l3 = GetOrUploadTexture(tc->layerAlbedoPaths[3], true, false, true);

        TerrainDrawItem tdi;
        tdi.mesh = tMesh;
        tdi.component = tc;
        tdi.objectIdx = objIdx;
        tdi.worldMatrix = tf->worldMatrix;
        tdi.uboData.model = tf->worldMatrix;
        tdi.uboData.normalMat = Mat4(glm::transpose(glm::inverse(Mat3(tf->worldMatrix))));
        tdi.uboData.layerUvScales = tc->layerUvScales;
        tdi.uboData.layerRoughness = tc->layerRoughness;
        tdi.uboData.flags = Vec4(splatTex ? 1.0f : 0.0f, tc->receiveShadows ? 1.0f : 0.0f, 0.0f, 0.0f);
        tdi.matKey.sampler = m_linearRepeatSampler.Get();
        tdi.matKey.tex = {
            splatTex ? splatTex.Get() : m_blackTex.Get(),
            l0 ? l0.Get() : m_whiteTex.Get(),
            l1 ? l1.Get() : m_whiteTex.Get(),
            l2 ? l2.Get() : m_whiteTex.Get(),
            l3 ? l3.Get() : m_whiteTex.Get()
        };
        tdi.castShadows = tc->castShadows;
        tdi.worldBounds = worldBounds;
        m_terrainDraws.push_back(std::move(tdi));
    });

    // 7b. CPU 256x144 Hi-Z 保守遮挡剔除（选取最大/最近不透明静态遮挡体光栅化）
    if (m_settings.enableOcclusionCulling && m_opaqueDraws.size() > 2u) {
        CpuHiZCuller culler;
        culler.BeginFrame(viewProj, camPos, camNearPlane);
        struct OccluderCand {
            std::size_t idx = 0;
            float score = 0.0f;
        };
        std::vector<OccluderCand> occluders;
        occluders.reserve(m_opaqueDraws.size());
        for (std::size_t i = 0; i < m_opaqueDraws.size(); ++i) {
            const auto& item = m_opaqueDraws[i];
            if (!item.inMainView || item.isAlphaMask || item.boneBase != kNoSkinBoneBase || !item.conservativeOccluder) continue;
            const Vec3 ext = item.worldBounds.max - item.worldBounds.min;
            const float area = ext.x * ext.y + ext.y * ext.z + ext.x * ext.z;
            const float score = area / std::max(1.0f, item.camDistSq);
            occluders.push_back({i, score});
        }
        const std::size_t occluderCount = std::min<std::size_t>(4u, occluders.size());
        if (occluderCount > 0u) {
            std::partial_sort(occluders.begin(), occluders.begin() + occluderCount, occluders.end(),
                              [](const OccluderCand& a, const OccluderCand& b) { return a.score > b.score; });
            std::vector<std::uint8_t> isOccluder(m_opaqueDraws.size(), 0u);
            for (std::size_t i = 0; i < occluderCount; ++i) {
                isOccluder[occluders[i].idx] = 1u;
                culler.RasterizeOccluderAabb(m_opaqueDraws[occluders[i].idx].worldBounds);
            }
            culler.BuildPyramid();
            for (std::size_t i = 0; i < m_opaqueDraws.size(); ++i) {
                if (isOccluder[i] || !m_opaqueDraws[i].inMainView) continue;
                if (culler.IsOccluded(m_opaqueDraws[i].worldBounds)) {
                    m_opaqueDraws[i].inMainView = false;
                    ++m_stats.occludedMeshCount;
                    if (m_stats.visibleMeshCount > 0u) --m_stats.visibleMeshCount;
                }
            }
        }
    }

    // 排序不透明绘制（按材质合批同时由近到远排序，提升 GPU Early-Z 剔除效率），透明按距相机由远到近排序
    std::sort(m_opaqueDraws.begin(), m_opaqueDraws.end(), [](const DrawItem& a, const DrawItem& b) {
        if (a.shadingModel != b.shadingModel) return a.shadingModel < b.shadingModel;
        if (a.bucket != b.bucket) return a.bucket < b.bucket;
        if (a.matKey.sampler != b.matKey.sampler) return a.matKey.sampler < b.matKey.sampler;
        if (a.matKey.tex != b.matKey.tex) return a.matKey.tex < b.matKey.tex;
        if (a.camDistSq != b.camDistSq) return a.camDistSq < b.camDistSq;
        return a.mesh < b.mesh;
    });
    std::sort(m_blendDraws.begin(), m_blendDraws.end(), [](const DrawItem& a, const DrawItem& b) {
        return a.camDistSq > b.camDistSq;
    });

    // 8. 收集粒子/UI/调试几何体 & 上传前容量校验
    m_frameParticleVerts.clear();
    m_frameParticleRanges.clear();
    if (particles) {
        particles->BuildFlatRenderData(world, camRight, camUp, m_frameParticleVerts, m_frameParticleRanges, camPos);
        for (const auto& r : m_frameParticleRanges) {
            if (!r.texturePath.empty()) {
                (void)GetOrUploadTexture(r.texturePath, false, false, false);
            }
        }
    }

    if (uiCanvas) {
        uiCanvas->EnsureBuiltinFontRegistered(*m_assets);
        uiCanvas->SyncDynamicFonts(*m_assets, this);
        for (const auto& r : uiCanvas->GetDrawRanges()) {
            if (!r.textureKey.empty()) {
                // UI 保持线性原始 RGBA/R8（不启用硬件 SRGBA 自动伽马变换）且禁用 Mipmap
                (void)GetOrUploadTexture(r.textureKey, false, false, false);
            }
        }
    }

    const std::size_t debugDepthVerts = debugDraw ? debugDraw->GetDepthLines().size() : 0u;
    const std::size_t debugOverlayVerts = debugDraw ? debugDraw->GetOverlayLines().size() : 0u;
    const std::size_t totalDebugVerts = debugDepthVerts + debugOverlayVerts;

    if (!EnsureObjectSsboCapacity(ringSlot, std::max<std::size_t>(1u, m_frameObjects.size()))) return;
    if (!EnsureBoneSsboCapacity(ringSlot, std::max<std::size_t>(1u, m_frameBones.size()))) return;
    if (!m_frameAutoInstances.empty()) {
        if (!EnsureAutoInstanceBufferCapacity(ringSlot, m_frameAutoInstances.size())) return;
        for (auto& idi : m_instancedDraws) {
            if (!idi.instanceBuffer) idi.instanceBuffer = m_autoInstanceBuffer[ringSlot].Get();
        }
    }
    if (m_settings.enableIndirectDraw && !m_instancedDraws.empty()) {
        if (!EnsureIndirectArgsBuffer(ringSlot, m_instancedDraws.size())) return;
    }
    if (m_settings.enableClusteredLighting) {
        EnsureClusterCullPipeline(ringSlot);
    }
    if (m_settings.enableTAA) {
        EnsureTaaPipeline();
    }

    auto ensureTransientVb = [&](nvrhi::BufferHandle& buf, std::size_t& cap, std::size_t needBytes, const char* name) {
        if (needBytes == 0 || (needBytes <= cap && buf)) return;
        if (buf) {
            const std::uint64_t retireAt = m_renderFrameIndex + VulkanContext::kMaxFramesInFlight + 1u;
            m_retiredBuffers.push_back({retireAt, std::move(buf)});
        }
        cap = std::max<std::size_t>(needBytes * 2u, 65536u);
        nvrhi::BufferDesc bd;
        bd.byteSize = cap;
        bd.isVertexBuffer = true;
        bd.initialState = nvrhi::ResourceStates::VertexBuffer;
        bd.keepInitialState = true;
        bd.debugName = name;
        buf = m_device->createBuffer(bd);
    };
    ensureTransientVb(m_debugVertexBuffer[ringSlot], m_debugVertexCapacity[ringSlot], totalDebugVerts * sizeof(DebugVertex), "DebugDrawVB");
    ensureTransientVb(m_particleVertexBuffer[ringSlot], m_particleVertexCapacity[ringSlot], m_frameParticleVerts.size() * sizeof(ParticleVertex), "ParticleVB");
    if (uiCanvas) {
        ensureTransientVb(m_uiVertexBuffer[ringSlot], m_uiVertexCapacity[ringSlot], uiCanvas->GetFlatVertices().size() * sizeof(UiVertex), "UiCanvasVB");
    }

    // 所有上传必须在 m_renderCmd->open() 前合批提交，避免命令列表并发与屏障竞态
    FlushUploadCmd();

    // 9. 按需构建当前帧环槽位的全局 Pass 描述符集（与当前 SSBO / 渲染目标严格匹配）
    if (!m_shadowBs[ringSlot]) {
        m_shadowBs[ringSlot] = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_shadowUbo))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, m_objectSsbo[ringSlot]))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, m_boneSsbo[ringSlot]))
                .addItem(nvrhi::BindingSetItem::PushConstants(15, sizeof(DrawPushConstants))),
            m_shadowLayout
        );
    }
    if (!m_depthNormalBs[ringSlot]) {
        m_depthNormalBs[ringSlot] = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_depthNormalUbo))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(1, m_objectSsbo[ringSlot]))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(2, m_boneSsbo[ringSlot]))
                .addItem(nvrhi::BindingSetItem::PushConstants(15, sizeof(DrawPushConstants))),
            m_depthNormalLayout
        );
    }
    if (m_settings.enableSSAO && !m_ssaoBs) {
        m_ssaoBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_ssaoUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_nearestClampSampler))
                .addItem(nvrhi::BindingSetItem::Sampler(2, m_nearestRepeatSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(3, m_viewNormalTex))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(4, m_mainDepthTex))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(5, m_ssaoNoiseTex)),
            m_ssaoLayout
        );
    }
    if (m_settings.enableSSAO && !m_blurBs) {
        m_blurBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_blurUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_ssaoRawTex))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(3, m_viewNormalTex)),
            m_ssaoBlurLayout
        );
    }
    if (!m_pbrSceneBs[ringSlot]) {
        m_pbrSceneBs[ringSlot] = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_sceneUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Sampler(2, m_linearRepeatSampler))
                .addItem(nvrhi::BindingSetItem::Sampler(3, m_shadowSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(4, m_ibl.irradianceMap))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(5, m_ibl.prefilterMap))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(6, m_ibl.brdfLut))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(7, m_shadowDepthTex, nvrhi::Format::UNKNOWN,
                                                           nvrhi::AllSubresources, nvrhi::TextureDimension::Texture2DArray))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(8, (m_settings.enableSSAO && m_ssaoBlurTex) ? m_ssaoBlurTex : m_whiteTex))
                .addItem(nvrhi::BindingSetItem::Sampler(9, m_nearestRepeatSampler))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(10, m_objectSsbo[ringSlot]))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(11, m_boneSsbo[ringSlot]))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(12, m_clusterGridBuffer))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(13, m_clusterIndexBuffer))
                .addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(14, m_clusterLightBuffer[ringSlot]))
                .addItem(nvrhi::BindingSetItem::PushConstants(15, sizeof(DrawPushConstants))),
            m_pbrSceneLayout
        );
    }
    if (!m_skyboxBs) {
        m_skyboxBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_skyboxUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_ibl.envCubemap)),
            m_skyboxLayout
        );
    }
    if (m_settings.enableBloom && !m_bloomExtractBs) {
        m_bloomExtractBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_bloomUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_hdrColorTex)),
            m_bloomLayout
        );
        m_bloomBlurHBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_bloomUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_bloomTexA)),
            m_bloomLayout
        );
        m_bloomBlurVBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_bloomUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_bloomTexB)),
            m_bloomLayout
        );
    }
    if (!m_tonemapBs) {
        m_tonemapBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_tonemapUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_hdrColorTex))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(3, (m_settings.enableBloom && m_bloomTexA) ? m_bloomTexA : m_blackTex)),
            m_tonemapLayout
        );
    }
    if (!m_debugBs) {
        m_debugBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_debugUbo)),
            m_debugLayout
        );
    }

    // 初始化/重置本帧 GPU 计时器
    auto ensureQuery = [&](nvrhi::TimerQueryHandle& q) {
        if (!q) q = m_device->createTimerQuery();
        if (q) m_device->resetTimerQuery(q);
    };
    ensureQuery(tfSlot.total);
    ensureQuery(tfSlot.shadow);
    ensureQuery(tfSlot.depth);
    ensureQuery(tfSlot.ssao);
    ensureQuery(tfSlot.mainPbr);
    ensureQuery(tfSlot.post);
    ensureQuery(tfSlot.ui);

    if (!m_renderCmd) m_renderCmd = m_device->createCommandList();
    m_renderCmd->open();
    m_recordingMainCmd = true;
    m_renderCmd->beginTimerQuery(tfSlot.total);

    // 10. Pass 1 前集中上传当前帧环槽位的发生变化的帧缓冲（ObjectSSBO / BoneSSBO / DebugVB / ParticleVB / UiVB）
    if (!m_frameObjects.empty()) {
        const std::size_t bytes = m_frameObjects.size() * sizeof(ObjectGpuData);
        const std::uint64_t objHash = HashMaterialUniformTail(m_frameObjects.data(), bytes);
        if (m_frameObjects.size() != m_lastObjectSsboCount[ringSlot] || objHash != m_lastObjectSsboHash[ringSlot]) {
            m_renderCmd->writeBuffer(m_objectSsbo[ringSlot], m_frameObjects.data(), bytes);
            m_lastObjectSsboCount[ringSlot] = m_frameObjects.size();
            m_lastObjectSsboHash[ringSlot] = objHash;
            ++m_stats.gpuUploadsThisFrame;
            m_stats.ssboUploadBytesThisFrame += bytes;
        }
    }
    if (!m_frameBones.empty()) {
        const std::size_t bytes = m_frameBones.size() * sizeof(Mat4);
        const std::uint64_t boneHash = HashMaterialUniformTail(m_frameBones.data(), bytes);
        if (m_frameBones.size() != m_lastBoneSsboCount[ringSlot] || boneHash != m_lastBoneSsboHash[ringSlot]) {
            m_renderCmd->writeBuffer(m_boneSsbo[ringSlot], m_frameBones.data(), bytes);
            m_lastBoneSsboCount[ringSlot] = m_frameBones.size();
            m_lastBoneSsboHash[ringSlot] = boneHash;
            ++m_stats.gpuUploadsThisFrame;
            m_stats.ssboUploadBytesThisFrame += bytes;
        }
    }
    if (totalDebugVerts > 0 && m_debugVertexBuffer[ringSlot]) {
        if (debugDepthVerts > 0) {
            const std::size_t bytes = debugDepthVerts * sizeof(DebugVertex);
            m_renderCmd->writeBuffer(m_debugVertexBuffer[ringSlot], debugDraw->GetDepthLines().data(), bytes, 0);
            ++m_stats.gpuUploadsThisFrame;
            m_stats.ssboUploadBytesThisFrame += bytes;
        }
        if (debugOverlayVerts > 0) {
            const std::size_t bytes = debugOverlayVerts * sizeof(DebugVertex);
            m_renderCmd->writeBuffer(m_debugVertexBuffer[ringSlot], debugDraw->GetOverlayLines().data(),
                                     bytes, debugDepthVerts * sizeof(DebugVertex));
            ++m_stats.gpuUploadsThisFrame;
            m_stats.ssboUploadBytesThisFrame += bytes;
        }
    }
    if (!m_frameParticleVerts.empty() && m_particleVertexBuffer[ringSlot]) {
        const std::size_t bytes = m_frameParticleVerts.size() * sizeof(ParticleVertex);
        m_renderCmd->writeBuffer(m_particleVertexBuffer[ringSlot], m_frameParticleVerts.data(), bytes);
        ++m_stats.gpuUploadsThisFrame;
        m_stats.ssboUploadBytesThisFrame += bytes;
    }
    if (uiCanvas && !uiCanvas->GetFlatVertices().empty() && m_uiVertexBuffer[ringSlot]) {
        const std::size_t bytes = uiCanvas->GetFlatVertices().size() * sizeof(UiVertex);
        m_renderCmd->writeBuffer(m_uiVertexBuffer[ringSlot], uiCanvas->GetFlatVertices().data(), bytes);
        ++m_stats.gpuUploadsThisFrame;
        m_stats.ssboUploadBytesThisFrame += bytes;
    }

    auto recordDraw = [&](const nvrhi::DrawArguments& args, bool isShadow, bool isDepth,
                          bool isSkinned = false, bool isAutoInstanced = false) {
        ++m_stats.drawCalls;
        if (isShadow) ++m_stats.shadowDrawCalls;
        else if (isDepth) ++m_stats.depthDrawCalls;
        else ++m_stats.mainDrawCalls;
        if (isSkinned) {
            ++m_stats.skinnedDrawCalls;
            if (isShadow) ++m_stats.skinnedShadowDrawCalls;
            else if (!isDepth) ++m_stats.skinnedMainDrawCalls;
        }
        if (isAutoInstanced && !isShadow && !isDepth) {
            ++m_stats.autoInstancedDrawCalls;
        }
        m_stats.triangleCount += (args.vertexCount / 3u) * std::max(1u, args.instanceCount);
    };

    // ==================== Pass 1: 4 层 CSM Texture2DArray 阴影深度 ====================
    m_renderCmd->beginTimerQuery(tfSlot.shadow);
    if (activeCascadeCount > 0) {
        auto hashBytes = [](std::uint64_t h, const void* ptr, std::size_t len) noexcept {
            const auto* p = static_cast<const std::uint8_t*>(ptr);
            for (std::size_t i = 0; i < len; ++i) {
                h ^= static_cast<std::uint64_t>(p[i]);
                h *= 1099511628211ULL;
            }
            return h;
        };

        for (int c = 0; c < activeCascadeCount; ++c) {
            // 近景级联 0/1 每帧必重绘，仅对远景级联 2/3 执行投射体哈希失效检测
            if (c < 2) {
                m_cachedCascadeViewProj[c] = candidateCascadeViewProj[c];
                m_shadowCascadeValid[c] = true;
                m_shadowCascadeLastRenderFrame[c] = m_renderFrameIndex;
                continue;
            }
            const Mat4& testVp = renderCascade[c] ? candidateCascadeViewProj[c] : m_cachedCascadeViewProj[c];
            const Frustum6 testFrustum = ExtractFrustum(testVp);
            std::uint64_t casterHash = 14695981039346656037ULL;
            for (const auto& item : m_opaqueDraws) {
                if (!item.castShadows) continue;
                if (!AabbInFrustum(testFrustum, item.worldBounds)) continue;
                casterHash = hashBytes(casterHash, &item.mesh, sizeof(item.mesh));
                casterHash = hashBytes(casterHash, &item.worldBounds.min, sizeof(Vec3) * 2);
                if (item.objectIdx < m_frameObjects.size()) {
                    casterHash = hashBytes(casterHash, &m_frameObjects[item.objectIdx].model, sizeof(Mat4));
                }
                if (item.boneBase != kNoSkinBoneBase && item.boneCount > 0u &&
                    static_cast<std::size_t>(item.boneBase) + item.boneCount <= m_frameBones.size()) {
                    casterHash = hashBytes(casterHash, &m_frameBones[item.boneBase], item.boneCount * sizeof(Mat4));
                }
            }
            for (const auto& idi : m_instancedDraws) {
                if (!idi.castShadows || idi.instanceCount == 0) continue;
                if (!AabbInFrustum(testFrustum, idi.worldBounds)) continue;
                casterHash = hashBytes(casterHash, &idi.mesh, sizeof(idi.mesh));
                casterHash = hashBytes(casterHash, &idi.instanceCount, sizeof(idi.instanceCount));
                casterHash = hashBytes(casterHash, &idi.worldBounds.min, sizeof(Vec3) * 2);
            }
            for (const auto& td : m_terrainDraws) {
                if (!td.castShadows) continue;
                if (!AabbInFrustum(testFrustum, td.worldBounds)) continue;
                casterHash = hashBytes(casterHash, &td.mesh, sizeof(td.mesh));
                casterHash = hashBytes(casterHash, &td.worldMatrix, sizeof(Mat4));
            }

            if (!renderCascade[c] && m_settings.csmInvalidateOnDynamicCasters && casterHash != m_cachedCascadeCasterHash[c]) {
                renderCascade[c] = true;
                // 此时 candidateCascadeViewProj[c] 仍是 m_cachedCascadeViewProj[c]（因相机未变），直接重绘
            }
            if (renderCascade[c]) {
                m_cachedCascadeViewProj[c] = candidateCascadeViewProj[c];
                m_shadowCascadeValid[c] = true;
                m_shadowCascadeLastRenderFrame[c] = m_renderFrameIndex;
                m_cachedShadowCamPos[c] = camPos;
                m_cachedShadowCamFwd[c] = camForward;
                m_cachedShadowCamUp[c] = camUp;
                m_cachedCascadeCasterHash[c] = casterHash;
            }
        }

        ShadowSceneUboData sUbo;
        for (int c = 0; c < 4; ++c) sUbo.cascadeViewProj[c] = m_cachedCascadeViewProj[c];
        sUbo.timeParams = Vec4(m_elapsedTime, m_settings.skyLightMultiplier, m_settings.windDirection.x, m_settings.windDirection.y);
        m_renderCmd->writeBuffer(m_shadowUbo, &sUbo, sizeof(sUbo));

        const float layerResF = static_cast<float>(m_shadowLayerResolution);
        for (int c = 0; c < activeCascadeCount; ++c) {
            if (!renderCascade[c]) continue;
            m_renderCmd->clearDepthStencilTexture(m_shadowDepthTex, nvrhi::TextureSubresourceSet(0, 1, c, 1), true, 1.0f, false, 0);
            const Frustum6 cascadeFrustum = ExtractFrustum(m_cachedCascadeViewProj[c]);

            for (const auto& item : m_opaqueDraws) {
                if (!item.castShadows) continue;
                if (!AabbInFrustum(cascadeFrustum, item.worldBounds)) continue;

                nvrhi::GraphicsState state;
                state.pipeline = (item.bucket == 1u && m_shadowDoubleSidedPipeline) ? m_shadowDoubleSidedPipeline : m_shadowPipeline;
                state.framebuffer = m_shadowCascadeFbs[c];
                state.bindings = {m_shadowBs[ringSlot]};
                state.vertexBuffers = {{item.mesh->vertexBuffer, 0, 0}};
                state.indexBuffer = {item.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
                state.viewport.addViewportAndScissorRect(nvrhi::Viewport(layerResF, layerResF));
                m_renderCmd->setGraphicsState(state);

                const DrawPushConstants pc{item.objectIdx, item.boneBase, static_cast<std::uint32_t>(c), item.boneCount};
                m_renderCmd->setPushConstants(&pc, sizeof(pc));

                nvrhi::DrawArguments args;
                args.vertexCount = item.mesh->indexCount;
                m_renderCmd->drawIndexed(args);
                recordDraw(args, true, false, item.boneBase != kNoSkinBoneBase, false);
            }

            if (!m_instancedDraws.empty()) {
                if (!m_instancedShadowVS) {
                    m_instancedShadowVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/instanced_shadow.vert", ShaderStage::Vertex);
                    if (m_instancedShadowVS) {
                        nvrhi::FramebufferInfo fbInfo;
                        fbInfo.depthFormat = nvrhi::Format::D32;
                        nvrhi::GraphicsPipelineDesc pso;
                        pso.VS = m_instancedShadowVS;
                        pso.PS = m_shadowPS;
                        pso.inputLayout = m_instancedInputLayout;
                        pso.bindingLayouts = {m_shadowLayout};
                        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Front;
                        pso.renderState.rasterState.frontCounterClockwise = true;
                        pso.renderState.rasterState.depthBias = 1200;
                        pso.renderState.rasterState.slopeScaledDepthBias = 2.0f;
                        pso.renderState.depthStencilState.depthTestEnable = true;
                        pso.renderState.depthStencilState.depthWriteEnable = true;
                        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
                        m_instancedShadowPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
                        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
                        m_instancedShadowDoubleSidedPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
                    }
                }
                if (m_instancedShadowPipeline) {
                    for (const auto& idi : m_instancedDraws) {
                        if (!idi.castShadows || idi.instanceCount == 0) continue;
                        if (!AabbInFrustum(cascadeFrustum, idi.worldBounds)) continue;

                        nvrhi::GraphicsState state;
                        state.pipeline = (idi.bucket == 1u && m_instancedShadowDoubleSidedPipeline)
                            ? m_instancedShadowDoubleSidedPipeline : m_instancedShadowPipeline;
                        state.framebuffer = m_shadowCascadeFbs[c];
                        state.bindings = {m_shadowBs[ringSlot]};
                        state.vertexBuffers = {{idi.mesh->vertexBuffer, 0, 0}, {idi.instanceBuffer, 1, 0}};
                        state.indexBuffer = {idi.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
                        state.viewport.addViewportAndScissorRect(nvrhi::Viewport(layerResF, layerResF));
                        m_renderCmd->setGraphicsState(state);

                        const DrawPushConstants pc{idi.objectIdx, kNoSkinBoneBase, static_cast<std::uint32_t>(c), 0u};
                        m_renderCmd->setPushConstants(&pc, sizeof(pc));

                        nvrhi::DrawArguments args;
                        args.vertexCount = idi.mesh->indexCount;
                        args.instanceCount = idi.instanceCount;
                        args.startInstanceLocation = idi.firstInstance;
                        m_renderCmd->drawIndexed(args);
                        recordDraw(args, true, false, false, idi.isAutoInstanced);
                    }
                }
            }

            for (const auto& td : m_terrainDraws) {
                if (!td.castShadows) continue;
                if (!AabbInFrustum(cascadeFrustum, td.worldBounds)) continue;

                nvrhi::GraphicsState state;
                state.pipeline = m_shadowPipeline;
                state.framebuffer = m_shadowCascadeFbs[c];
                state.bindings = {m_shadowBs[ringSlot]};
                state.vertexBuffers = {{td.mesh->vertexBuffer, 0, 0}};
                state.indexBuffer = {td.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
                state.viewport.addViewportAndScissorRect(nvrhi::Viewport(layerResF, layerResF));
                m_renderCmd->setGraphicsState(state);

                const DrawPushConstants pc{td.objectIdx, kNoSkinBoneBase, static_cast<std::uint32_t>(c), 0u};
                m_renderCmd->setPushConstants(&pc, sizeof(pc));

                if (td.component && td.component->currentLod == 0 && !td.component->patches.empty()) {
                    for (const auto& patch : td.component->patches) {
                        if (patch.indexOffset + patch.indexCount > td.mesh->indexCount) continue;
                        if (!AabbInFrustum(cascadeFrustum, TransformAabb(patch.localBounds, td.worldMatrix))) continue;
                        nvrhi::DrawArguments args;
                        args.vertexCount = patch.indexCount;
                        args.startIndexLocation = patch.indexOffset;
                        m_renderCmd->drawIndexed(args);
                        recordDraw(args, true, false);
                    }
                } else {
                    nvrhi::DrawArguments args;
                    args.vertexCount = td.mesh->indexCount;
                    m_renderCmd->drawIndexed(args);
                    recordDraw(args, true, false);
                }
            }
        }
    }
    m_renderCmd->endTimerQuery(tfSlot.shadow);

    // ==================== Pass 2: Depth-Normal Prepass（仅 SSAO 开启时执行，关闭时省去双倍几何绘制） ====================
    m_renderCmd->beginTimerQuery(tfSlot.depth);
    if (m_settings.enableSSAO) {
        m_renderCmd->clearTextureFloat(m_viewNormalTex, nvrhi::AllSubresources, nvrhi::Color(0.5f, 0.5f, 1.0f, 1.0f));
        m_renderCmd->clearDepthStencilTexture(m_mainDepthTex, nvrhi::AllSubresources, true, 1.0f, false, 0);
        DepthNormalSceneUboData dnUbo{view, proj, viewProj,
                                      Vec4(m_elapsedTime, m_settings.skyLightMultiplier, m_settings.windDirection.x, m_settings.windDirection.y)};
        m_renderCmd->writeBuffer(m_depthNormalUbo, &dnUbo, sizeof(dnUbo));

        const float sw = static_cast<float>(m_sceneWidth);
        const float sh = static_cast<float>(m_sceneHeight);

        for (const auto& item : m_opaqueDraws) {
            if (item.isAlphaMask || !item.inMainView) continue;
            nvrhi::GraphicsState state;
            state.pipeline = (item.bucket == 1u && m_depthNormalDoubleSidedPipeline)
                ? m_depthNormalDoubleSidedPipeline : m_depthNormalPipeline;
            state.framebuffer = m_depthNormalFb;
            state.bindings = {m_depthNormalBs[ringSlot]};
            state.vertexBuffers = {{item.mesh->vertexBuffer, 0, 0}};
            state.indexBuffer = {item.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
            m_renderCmd->setGraphicsState(state);

            const DrawPushConstants pc{item.objectIdx, item.boneBase, 0u, item.boneCount};
            m_renderCmd->setPushConstants(&pc, sizeof(pc));

            nvrhi::DrawArguments args;
            args.vertexCount = item.mesh->indexCount;
            m_renderCmd->drawIndexed(args);
            recordDraw(args, false, true, item.boneBase != kNoSkinBoneBase, false);
        }

        if (!m_instancedDraws.empty()) {
            if (!m_instancedDepthNormalVS) {
                m_instancedDepthNormalVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/instanced_depth_normal.vert", ShaderStage::Vertex);
                if (m_instancedDepthNormalVS) {
                    nvrhi::FramebufferInfo fbInfo;
                    fbInfo.addColorFormat(m_normalFormat);
                    fbInfo.depthFormat = nvrhi::Format::D32;
                    nvrhi::GraphicsPipelineDesc pso;
                    pso.VS = m_instancedDepthNormalVS;
                    pso.PS = m_depthNormalPS;
                    pso.inputLayout = m_instancedInputLayout;
                    pso.bindingLayouts = {m_depthNormalLayout};
                    pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Back;
                    pso.renderState.rasterState.frontCounterClockwise = true;
                    pso.renderState.depthStencilState.depthTestEnable = true;
                    pso.renderState.depthStencilState.depthWriteEnable = true;
                    pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
                    m_instancedDepthNormalPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
                    pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
                    m_instancedDepthNormalDoubleSidedPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
                }
            }
            if (m_instancedDepthNormalPipeline) {
                for (const auto& idi : m_instancedDraws) {
                    if (idi.bucket == 2u || idi.isAlphaMask || idi.instanceCount == 0) continue;
                    if (!AabbInFrustum(viewFrustum, idi.worldBounds)) continue;
                    nvrhi::GraphicsState state;
                    state.pipeline = (idi.bucket == 1u && m_instancedDepthNormalDoubleSidedPipeline)
                        ? m_instancedDepthNormalDoubleSidedPipeline : m_instancedDepthNormalPipeline;
                    state.framebuffer = m_depthNormalFb;
                    state.bindings = {m_depthNormalBs[ringSlot]};
                    state.vertexBuffers = {{idi.mesh->vertexBuffer, 0, 0}, {idi.instanceBuffer, 1, 0}};
                    state.indexBuffer = {idi.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
                    state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
                    m_renderCmd->setGraphicsState(state);

                    const DrawPushConstants pc{idi.objectIdx, kNoSkinBoneBase, 0u, 0u};
                    m_renderCmd->setPushConstants(&pc, sizeof(pc));

                    nvrhi::DrawArguments args;
                    args.vertexCount = idi.mesh->indexCount;
                    args.instanceCount = idi.instanceCount;
                    args.startInstanceLocation = idi.firstInstance;
                    m_renderCmd->drawIndexed(args);
                    recordDraw(args, false, true, false, idi.isAutoInstanced);
                }
            }
        }

        for (const auto& td : m_terrainDraws) {
            if (!AabbInFrustum(viewFrustum, td.worldBounds)) continue;
            nvrhi::GraphicsState state;
            state.pipeline = m_depthNormalPipeline;
            state.framebuffer = m_depthNormalFb;
            state.bindings = {m_depthNormalBs[ringSlot]};
            state.vertexBuffers = {{td.mesh->vertexBuffer, 0, 0}};
            state.indexBuffer = {td.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
            m_renderCmd->setGraphicsState(state);

            const DrawPushConstants pc{td.objectIdx, kNoSkinBoneBase, 0u, 0u};
            m_renderCmd->setPushConstants(&pc, sizeof(pc));

            if (td.component && td.component->currentLod == 0 && !td.component->patches.empty()) {
                for (const auto& patch : td.component->patches) {
                    if (patch.indexOffset + patch.indexCount > td.mesh->indexCount) continue;
                    if (!AabbInFrustum(viewFrustum, TransformAabb(patch.localBounds, td.worldMatrix))) continue;
                    nvrhi::DrawArguments args;
                    args.vertexCount = patch.indexCount;
                    args.startIndexLocation = patch.indexOffset;
                    m_renderCmd->drawIndexed(args);
                    recordDraw(args, false, true);
                }
            } else {
                nvrhi::DrawArguments args;
                args.vertexCount = td.mesh->indexCount;
                m_renderCmd->drawIndexed(args);
                recordDraw(args, false, true);
            }
        }
    }
    m_renderCmd->endTimerQuery(tfSlot.depth);

    // ==================== Pass 3: SSAO + 双边滤波 ====================
    m_renderCmd->beginTimerQuery(tfSlot.ssao);
    if (m_settings.enableSSAO && m_ssaoPipeline && m_ssaoBlurPipeline) {
        SsaoUboData ssaoData;
        ssaoData.proj = proj;
        ssaoData.invProj = glm::inverse(proj);
        std::memcpy(ssaoData.samples, m_ssaoKernel, sizeof(m_ssaoKernel));
        ssaoData.params = Vec4(
            m_settings.ssaoRadius,
            m_settings.ssaoBias,
            m_settings.ssaoPower,
            static_cast<float>(std::clamp(m_settings.ssaoSampleCount, 4, 32))
        );
        ssaoData.noiseScale = Vec4(
            static_cast<float>(m_ssaoWidth) * 0.25f,
            static_cast<float>(m_ssaoHeight) * 0.25f,
            static_cast<float>(m_ssaoWidth),
            static_cast<float>(m_ssaoHeight)
        );
        // 标准对称透视投影走线性 Z 解析重建；正交或偏斜投影安全回退 invProj
        const bool isFastPerspective =
            std::abs(proj[2][3] + 1.0f) < 1e-4f &&
            std::abs(proj[2][0]) < 1e-4f && std::abs(proj[2][1]) < 1e-4f &&
            std::abs(proj[3][0]) < 1e-4f && std::abs(proj[3][1]) < 1e-4f &&
            (-proj[3][2] > 0.0f);
        ssaoData.projParams = isFastPerspective
            ? Vec4(1.0f, -proj[3][2], proj[2][2], 0.0f)
            : Vec4(0.0f);
        m_renderCmd->writeBuffer(m_ssaoUbo, &ssaoData, sizeof(ssaoData));

        nvrhi::GraphicsState ssaoState;
        ssaoState.pipeline = m_ssaoPipeline;
        ssaoState.framebuffer = m_ssaoRawFb;
        ssaoState.bindings = {m_ssaoBs};
        ssaoState.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_ssaoWidth), static_cast<float>(m_ssaoHeight)));
        m_renderCmd->setGraphicsState(ssaoState);
        m_renderCmd->draw(nvrhi::DrawArguments().setVertexCount(3));
        ++m_stats.drawCalls;
        ++m_stats.ssaoDrawCalls;

        BlurUboData blurData;
        blurData.texelSize = Vec4(1.0f / static_cast<float>(m_ssaoWidth), 1.0f / static_cast<float>(m_ssaoHeight), 0.0f, 0.0f);
        m_renderCmd->writeBuffer(m_blurUbo, &blurData, sizeof(blurData));

        nvrhi::GraphicsState blurState;
        blurState.pipeline = m_ssaoBlurPipeline;
        blurState.framebuffer = m_ssaoBlurFb;
        blurState.bindings = {m_blurBs};
        blurState.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_ssaoWidth), static_cast<float>(m_ssaoHeight)));
        m_renderCmd->setGraphicsState(blurState);
        m_renderCmd->draw(nvrhi::DrawArguments().setVertexCount(3));
        ++m_stats.drawCalls;
        ++m_stats.ssaoDrawCalls;
    }
    m_renderCmd->endTimerQuery(tfSlot.ssao);

    // ==================== Pass 4: HDR 前向 PBR / 地形 / 天空 / 透明 / 粒子 / Debug ====================
    if (m_settings.enableClusteredLighting && m_clusterCullPipeline && m_clusterCullBs[ringSlot]) {
        if (!clusterLights.empty()) {
            const std::size_t lBytes = clusterLights.size() * sizeof(LightGpu);
            m_renderCmd->writeBuffer(m_clusterLightBuffer[ringSlot], clusterLights.data(), lBytes);
            ++m_stats.gpuUploadsThisFrame;
            m_stats.ssboUploadBytesThisFrame += lBytes;
        }
        ClusterCullUboData cUbo;
        cUbo.invProj = glm::inverse(proj);
        cUbo.view = view;
        cUbo.screenParams = Vec4(
            1.0f / static_cast<float>(m_sceneWidth),
            1.0f / static_cast<float>(m_sceneHeight),
            static_cast<float>(m_sceneWidth),
            static_cast<float>(m_sceneHeight)
        );
        cUbo.zParams = Vec4(camNearPlane, camFarPlane, static_cast<float>(clusterLights.size()), static_cast<float>(kMaxLightsPerCluster));
        m_renderCmd->writeBuffer(m_clusterCullUbo, &cUbo, sizeof(cUbo));

        nvrhi::ComputeState cs;
        cs.pipeline = m_clusterCullPipeline;
        cs.bindings = {m_clusterCullBs[ringSlot]};
        m_renderCmd->setComputeState(cs);
        m_renderCmd->dispatch(1u, 1u, kClusterGridZ);
    }

    m_renderCmd->beginTimerQuery(tfSlot.mainPbr);
    if (!m_settings.enableSSAO) {
        m_renderCmd->clearDepthStencilTexture(m_mainDepthTex, nvrhi::AllSubresources, true, 1.0f, false, 0);
    }
    m_renderCmd->clearTextureFloat(m_hdrColorTex, nvrhi::AllSubresources, nvrhi::Color(0.04f, 0.05f, 0.08f, 1.0f));
    {
        SceneUboData sceneUbo;
        sceneUbo.viewProj = viewProj;
        sceneUbo.view = view;
        sceneUbo.proj = proj;
        for (int c = 0; c < 4; ++c) sceneUbo.cascadeViewProj[c] = m_cachedCascadeViewProj[c];
        sceneUbo.cascadeSplits = clampedCsmSplits;
        sceneUbo.cameraPos = Vec4(camPos, iblIntensity);
        sceneUbo.renderFlags = Vec4(
            (activeCascadeCount > 0) ? 1.0f : 0.0f,
            m_settings.enableSSAO ? 1.0f : 0.0f,
            static_cast<float>(candidateLights.size()),
            m_settings.ssaoStrength
        );
        sceneUbo.shadowParams = Vec4(shadowBias, shadowNormalBias, 1.0f / static_cast<float>(m_shadowLayerResolution), envRotRad);
        // screenParams 与 gl_FragCoord 对齐，必须使用场景内部目标尺寸
        sceneUbo.screenParams = Vec4(
            1.0f / static_cast<float>(m_sceneWidth),
            1.0f / static_cast<float>(m_sceneHeight),
            static_cast<float>(m_sceneWidth),
            static_cast<float>(m_sceneHeight)
        );
        sceneUbo.fogParams1 = Vec4(m_settings.fogColor, m_settings.enableFog ? 1.0f : 0.0f);
        sceneUbo.fogParams2 = Vec4(m_settings.fogDensity, m_settings.fogStart, m_settings.fogHeightFalloff, m_settings.csmBiasScale);
        sceneUbo.timeParams = Vec4(m_elapsedTime, m_settings.skyLightMultiplier, m_settings.windDirection.x, m_settings.windDirection.y);
        sceneUbo.voxelGrassTint = Vec4(m_settings.voxelGrassTint, static_cast<float>(std::max(1, activeCascadeCount)));
        sceneUbo.voxelLeavesTint = Vec4(m_settings.voxelLeavesTint, 1.0f);
        sceneUbo.clusterParams = Vec4(
            (m_settings.enableClusteredLighting && m_clusterCullPipeline) ? 1.0f : 0.0f,
            camNearPlane,
            camFarPlane,
            static_cast<float>(clusterLights.size())
        );
        m_stats.lightCount = static_cast<std::uint32_t>(
            candidateLights.size() + (m_settings.enableClusteredLighting ? clusterLights.size() : 0u)
        );
        for (std::size_t i = 0; i < candidateLights.size(); ++i) {
            sceneUbo.lights[i] = candidateLights[i].gpu;
        }
        m_renderCmd->writeBuffer(m_sceneUbo, &sceneUbo, sizeof(sceneUbo));

        const float sw = static_cast<float>(m_sceneWidth);
        const float sh = static_cast<float>(m_sceneHeight);

        // 4A. 多层 Splat 地形渲染
        if (!m_terrainDraws.empty() && EnsureTerrainPipeline()) {
            const DrawPushConstants zeroPc{};
            for (const auto& td : m_terrainDraws) {
                if (!AabbInFrustum(viewFrustum, td.worldBounds)) continue;
                m_renderCmd->writeBuffer(m_terrainUbo, &td.uboData, sizeof(td.uboData));
                auto tbs = GetOrCreateTerrainBindingSet(td.matKey);

                nvrhi::GraphicsState state;
                state.pipeline = m_terrainPipeline;
                state.framebuffer = m_hdrFb;
                state.bindings = {m_pbrSceneBs[ringSlot], tbs};
                state.vertexBuffers = {{td.mesh->vertexBuffer, 0, 0}};
                state.indexBuffer = {td.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
                state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
                m_renderCmd->setGraphicsState(state);
                m_renderCmd->setPushConstants(&zeroPc, sizeof(zeroPc));

                if (td.component && td.component->currentLod == 0 && !td.component->patches.empty()) {
                    for (const auto& patch : td.component->patches) {
                        if (patch.indexOffset + patch.indexCount > td.mesh->indexCount) continue;
                        if (!AabbInFrustum(viewFrustum, TransformAabb(patch.localBounds, td.worldMatrix))) continue;
                        nvrhi::DrawArguments args;
                        args.vertexCount = patch.indexCount;
                        args.startIndexLocation = patch.indexOffset;
                        m_renderCmd->drawIndexed(args);
                        recordDraw(args, false, false);
                    }
                } else {
                    nvrhi::DrawArguments args;
                    args.vertexCount = td.mesh->indexCount;
                    m_renderCmd->drawIndexed(args);
                    recordDraw(args, false, false);
                }
            }
        }

        // 4B. 不透明与双面网格（按着色模型特化管线）
        for (const auto& item : m_opaqueDraws) {
            if (!item.inMainView) continue;

            if (item.hasOutline && EnsureOutlinePipeline()) {
                nvrhi::GraphicsState oState;
                oState.pipeline = m_outlinePipeline;
                oState.framebuffer = m_hdrFb;
                oState.bindings = {m_pbrSceneBs[ringSlot]};
                oState.vertexBuffers = {{item.mesh->vertexBuffer, 0, 0}};
                oState.indexBuffer = {item.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
                oState.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
                m_renderCmd->setGraphicsState(oState);

                const DrawPushConstants opc{item.objectIdx, item.boneBase, 0u, item.boneCount};
                m_renderCmd->setPushConstants(&opc, sizeof(opc));

                nvrhi::DrawArguments oArgs;
                oArgs.vertexCount = item.mesh->indexCount;
                m_renderCmd->drawIndexed(oArgs);
                recordDraw(oArgs, false, false, item.boneBase != kNoSkinBoneBase, false);
            }

            auto pso = GetOrCreatePbrPipeline(item.shadingModel, item.bucket, false);
            if (!pso) continue;
            auto obs = GetOrCreateMaterialBindingSet(item.matKey);

            nvrhi::GraphicsState state;
            state.pipeline = pso;
            state.framebuffer = m_hdrFb;
            state.bindings = {m_pbrSceneBs[ringSlot], obs};
            state.vertexBuffers = {{item.mesh->vertexBuffer, 0, 0}};
            state.indexBuffer = {item.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
            m_renderCmd->setGraphicsState(state);

            const DrawPushConstants pc{item.objectIdx, item.boneBase, 0u, item.boneCount};
            m_renderCmd->setPushConstants(&pc, sizeof(pc));

            nvrhi::DrawArguments args;
            args.vertexCount = item.mesh->indexCount;
            m_renderCmd->drawIndexed(args);
            recordDraw(args, false, false, item.boneBase != kNoSkinBoneBase, false);
        }

        // 4C. 硬件实例化网格（自动静态合批 + 显式 InstancedMeshComponent + 可选 Indirect Draw；透明桶延至 4E 绘制）
        if (m_settings.enableIndirectDraw && !m_instancedDraws.empty() && m_indirectArgsBuffer[ringSlot]) {
            std::vector<nvrhi::DrawIndexedIndirectArguments> indirectArgs;
            indirectArgs.reserve(m_instancedDraws.size());
            for (const auto& idi : m_instancedDraws) {
                nvrhi::DrawIndexedIndirectArguments a{};
                a.indexCount = idi.mesh->indexCount;
                a.instanceCount = idi.instanceCount;
                a.startIndexLocation = 0u;
                a.baseVertexLocation = 0;
                a.startInstanceLocation = idi.firstInstance;
                indirectArgs.push_back(a);
            }
            const std::size_t argBytes = indirectArgs.size() * sizeof(nvrhi::DrawIndexedIndirectArguments);
            m_renderCmd->writeBuffer(m_indirectArgsBuffer[ringSlot], indirectArgs.data(), argBytes);
            ++m_stats.gpuUploadsThisFrame;
            m_stats.ssboUploadBytesThisFrame += argBytes;
        }

        std::uint32_t indirectDrawCursor = 0u;
        for (const auto& idi : m_instancedDraws) {
            const std::uint32_t curIndirectIdx = indirectDrawCursor++;
            if (idi.bucket == 2u || idi.instanceCount == 0 || !idi.instanceBuffer) continue;
            if (!AabbInFrustum(viewFrustum, idi.worldBounds)) continue;
            auto pso = GetOrCreatePbrPipeline(idi.shadingModel, idi.bucket, true);
            if (!pso) continue;
            auto obs = GetOrCreateMaterialBindingSet(idi.matKey);

            nvrhi::GraphicsState state;
            state.pipeline = pso;
            state.framebuffer = m_hdrFb;
            state.bindings = {m_pbrSceneBs[ringSlot], obs};
            state.vertexBuffers = {{idi.mesh->vertexBuffer, 0, 0}, {idi.instanceBuffer, 1, 0}};
            state.indexBuffer = {idi.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));

            const DrawPushConstants pc{idi.objectIdx, kNoSkinBoneBase, 0u, 0u};
            if (m_settings.enableIndirectDraw && m_indirectArgsBuffer[ringSlot]) {
                state.indirectParams = m_indirectArgsBuffer[ringSlot];
                m_renderCmd->setGraphicsState(state);
                m_renderCmd->setPushConstants(&pc, sizeof(pc));
                m_renderCmd->drawIndexedIndirect(
                    static_cast<std::uint64_t>(curIndirectIdx) * sizeof(nvrhi::DrawIndexedIndirectArguments), 1u
                );
                nvrhi::DrawArguments args;
                args.vertexCount = idi.mesh->indexCount;
                args.instanceCount = idi.instanceCount;
                recordDraw(args, false, false, false, idi.isAutoInstanced);
            } else {
                m_renderCmd->setGraphicsState(state);
                m_renderCmd->setPushConstants(&pc, sizeof(pc));

                nvrhi::DrawArguments args;
                args.vertexCount = idi.mesh->indexCount;
                args.instanceCount = idi.instanceCount;
                args.startInstanceLocation = idi.firstInstance;
                m_renderCmd->drawIndexed(args);
                recordDraw(args, false, false, false, idi.isAutoInstanced);
            }
        }

        // 4D. 天空盒
        if (drawSkybox && m_skyboxCube.vertexBuffer && m_skyboxCube.indexBuffer) {
            SkyboxUboData skyData;
            skyData.viewNoTranslation = Mat4(Mat3(view));
            skyData.proj = proj;
            skyData.params = Vec4(
                skyExposure, envRotRad,
                (m_settings.skyMode == SkyMode::ProceduralAtmosphere) ? 1.0f : 0.0f,
                m_settings.skyTimeOfDay
            );
            skyData.sunDir = Vec4(glm::normalize(m_settings.sunDirection), m_elapsedTime);
            skyData.zenithColor = Vec4(m_settings.skyZenithColor, m_settings.cloudCoverage);
            skyData.horizonColor = Vec4(m_settings.skyHorizonColor, m_settings.cloudSpeed);
            skyData.groundColor = Vec4(m_settings.skyGroundColor, m_settings.starIntensity);
            skyData.sunColor = Vec4(m_settings.sunColor, 1.0f);
            m_renderCmd->writeBuffer(m_skyboxUbo, &skyData, sizeof(skyData));

            nvrhi::GraphicsState state;
            state.pipeline = m_skyboxPipeline;
            state.framebuffer = m_hdrFb;
            state.bindings = {m_skyboxBs};
            state.vertexBuffers = {{m_skyboxCube.vertexBuffer, 0, 0}};
            state.indexBuffer = {m_skyboxCube.indexBuffer, nvrhi::Format::R32_UINT, 0};
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
            m_renderCmd->setGraphicsState(state);

            nvrhi::DrawArguments args;
            args.vertexCount = m_skyboxCube.indexCount;
            m_renderCmd->drawIndexed(args);
            recordDraw(args, false, false);
        }

        // 4E. 透明与水面网格（按距相机由远及近绘制）
        for (const auto& item : m_blendDraws) {
            if (!item.inMainView) continue;
            auto pso = GetOrCreatePbrPipeline(item.shadingModel, 2, false);
            if (!pso) continue;
            auto obs = GetOrCreateMaterialBindingSet(item.matKey);

            nvrhi::GraphicsState state;
            state.pipeline = pso;
            state.framebuffer = m_hdrFb;
            state.bindings = {m_pbrSceneBs[ringSlot], obs};
            state.vertexBuffers = {{item.mesh->vertexBuffer, 0, 0}};
            state.indexBuffer = {item.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
            m_renderCmd->setGraphicsState(state);

            const DrawPushConstants pc{item.objectIdx, item.boneBase, 0u, item.boneCount};
            m_renderCmd->setPushConstants(&pc, sizeof(pc));

            nvrhi::DrawArguments args;
            args.vertexCount = item.mesh->indexCount;
            m_renderCmd->drawIndexed(args);
            recordDraw(args, false, false, item.boneBase != kNoSkinBoneBase, false);
        }

        // 4E-inst. 半透明/水面硬件实例化网格（与 m_blendDraws 同处于天空盒之后绘制）
        std::uint32_t blendIndirectCursor = 0u;
        for (const auto& idi : m_instancedDraws) {
            const std::uint32_t curIndirectIdx = blendIndirectCursor++;
            if (idi.bucket != 2u || idi.instanceCount == 0 || !idi.instanceBuffer) continue;
            if (!AabbInFrustum(viewFrustum, idi.worldBounds)) continue;
            auto pso = GetOrCreatePbrPipeline(idi.shadingModel, idi.bucket, true);
            if (!pso) continue;
            auto obs = GetOrCreateMaterialBindingSet(idi.matKey);

            nvrhi::GraphicsState state;
            state.pipeline = pso;
            state.framebuffer = m_hdrFb;
            state.bindings = {m_pbrSceneBs[ringSlot], obs};
            state.vertexBuffers = {{idi.mesh->vertexBuffer, 0, 0}, {idi.instanceBuffer, 1, 0}};
            state.indexBuffer = {idi.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0};
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));

            const DrawPushConstants pc{idi.objectIdx, kNoSkinBoneBase, 0u, 0u};
            if (m_settings.enableIndirectDraw && m_indirectArgsBuffer[ringSlot]) {
                state.indirectParams = m_indirectArgsBuffer[ringSlot];
                m_renderCmd->setGraphicsState(state);
                m_renderCmd->setPushConstants(&pc, sizeof(pc));
                m_renderCmd->drawIndexedIndirect(
                    static_cast<std::uint64_t>(curIndirectIdx) * sizeof(nvrhi::DrawIndexedIndirectArguments), 1u
                );
                nvrhi::DrawArguments args;
                args.vertexCount = idi.mesh->indexCount;
                args.instanceCount = idi.instanceCount;
                recordDraw(args, false, false, false, idi.isAutoInstanced);
            } else {
                m_renderCmd->setGraphicsState(state);
                m_renderCmd->setPushConstants(&pc, sizeof(pc));

                nvrhi::DrawArguments args;
                args.vertexCount = idi.mesh->indexCount;
                args.instanceCount = idi.instanceCount;
                args.startInstanceLocation = idi.firstInstance;
                m_renderCmd->drawIndexed(args);
                recordDraw(args, false, false, false, idi.isAutoInstanced);
            }
        }

        // 4F. 公告牌粒子与刀光拖尾（复用单帧 ParticleVB）
        if (!m_frameParticleRanges.empty() && m_particleVertexBuffer[ringSlot]) {
            for (const auto& range : m_frameParticleRanges) {
                if (range.vertexCount == 0) continue;
                nvrhi::TextureHandle pTex = !range.texturePath.empty()
                    ? GetOrUploadTexture(range.texturePath, false, false, false)
                    : nullptr;
                const bool hasTex = (pTex != nullptr);
                nvrhi::ITexture* boundTex = hasTex ? pTex.Get() : m_whiteTex.Get();

                ParticleUboData pUbo{viewProj, Vec4(hasTex ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f)};
                m_renderCmd->writeBuffer(m_particleUbo, &pUbo, sizeof(pUbo));

                auto& pbs = m_particleBsCache[boundTex];
                if (!pbs) {
                    pbs = m_device->createBindingSet(
                        nvrhi::BindingSetDesc()
                            .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_particleUbo))
                            .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                            .addItem(nvrhi::BindingSetItem::Texture_SRV(2, boundTex)),
                        m_particleLayout
                    );
                }

                nvrhi::GraphicsState state;
                state.pipeline = range.additive ? m_particleAddPipeline : m_particleAlphaPipeline;
                state.framebuffer = m_hdrFb;
                state.bindings = {pbs};
                state.vertexBuffers = {{m_particleVertexBuffer[ringSlot], 0, 0}};
                state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
                m_renderCmd->setGraphicsState(state);

                nvrhi::DrawArguments args;
                args.vertexCount = range.vertexCount;
                args.startVertexLocation = range.firstVertex;
                m_renderCmd->draw(args);
                ++m_stats.drawCalls;
                ++m_stats.mainDrawCalls;
            }
        }

        // 4G. DebugDraw 3D 线框与穿透 Gizmo（复用单帧合并 DebugVB）
        if (totalDebugVerts > 0 && m_debugVertexBuffer[ringSlot]) {
            DebugUboData dUbo{viewProj};
            m_renderCmd->writeBuffer(m_debugUbo, &dUbo, sizeof(dUbo));

            if (debugDepthVerts > 0) {
                nvrhi::GraphicsState state;
                state.pipeline = m_debugDepthPipeline;
                state.framebuffer = m_hdrFb;
                state.bindings = {m_debugBs};
                state.vertexBuffers = {{m_debugVertexBuffer[ringSlot], 0, 0}};
                state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
                m_renderCmd->setGraphicsState(state);
                m_renderCmd->draw(nvrhi::DrawArguments().setVertexCount(static_cast<std::uint32_t>(debugDepthVerts)));
                ++m_stats.drawCalls;
                ++m_stats.mainDrawCalls;
            }
            if (debugOverlayVerts > 0) {
                nvrhi::GraphicsState state;
                state.pipeline = m_debugOverlayPipeline;
                state.framebuffer = m_hdrFb;
                state.bindings = {m_debugBs};
                state.vertexBuffers = {{m_debugVertexBuffer[ringSlot], 0, 0}};
                state.viewport.addViewportAndScissorRect(nvrhi::Viewport(sw, sh));
                m_renderCmd->setGraphicsState(state);
                m_renderCmd->draw(
                    nvrhi::DrawArguments()
                        .setVertexCount(static_cast<std::uint32_t>(debugOverlayVerts))
                        .setStartVertexLocation(static_cast<std::uint32_t>(debugDepthVerts))
                );
                ++m_stats.drawCalls;
                ++m_stats.mainDrawCalls;
            }
        }
    }
    m_renderCmd->endTimerQuery(tfSlot.mainPbr);

    // ==================== Pass 4.5: TAA 时域抗锯齿解析与历史更新 ====================
    if (m_settings.enableTAA && m_taaPipeline && m_taaBs[m_taaReadIdx]) {
        const int writeIdx = 1 - m_taaReadIdx;
        TaaUboData taaUbo;
        taaUbo.invViewProj = glm::inverse(unjitteredViewProj);
        taaUbo.prevViewProj = m_taaHistoryValid ? m_taaPrevViewProj : unjitteredViewProj;
        taaUbo.params = Vec4(
            m_settings.taaBlendFactor,
            m_taaHistoryValid ? 1.0f : 0.0f,
            1.0f / static_cast<float>(m_sceneWidth),
            1.0f / static_cast<float>(m_sceneHeight)
        );
        m_renderCmd->writeBuffer(m_taaUbo, &taaUbo, sizeof(taaUbo));

        nvrhi::GraphicsState tState;
        tState.pipeline = m_taaPipeline;
        tState.framebuffer = m_taaHistoryFb[writeIdx];
        tState.bindings = {m_taaBs[m_taaReadIdx]};
        tState.viewport.addViewportAndScissorRect(
            nvrhi::Viewport(static_cast<float>(m_sceneWidth), static_cast<float>(m_sceneHeight))
        );
        m_renderCmd->setGraphicsState(tState);
        m_renderCmd->draw(nvrhi::DrawArguments().setVertexCount(3));
        ++m_stats.drawCalls;
        ++m_stats.postUiDrawCalls;

        m_renderCmd->copyTexture(
            m_hdrColorTex, nvrhi::TextureSlice{},
            m_taaHistoryTex[writeIdx], nvrhi::TextureSlice{}
        );
        m_taaReadIdx = writeIdx;
        m_taaHistoryValid = true;
        m_taaWorldPtr = &world;
    } else {
        m_taaHistoryValid = false;
        m_taaWorldPtr = nullptr;
    }
    m_taaPrevViewProj = unjitteredViewProj;
    m_taaPrevCamPos = camPos;
    m_taaPrevCamFwd = camForward;

    // ==================== Pass 5: Bloom + Tonemap (HDR scene -> LDR output) ====================
    m_renderCmd->beginTimerQuery(tfSlot.post);
    if (m_settings.enableBloom && m_bloomPipeline && m_bloomExtractBs) {
        const float bw = static_cast<float>(m_bloomWidth);
        const float bh = static_cast<float>(m_bloomHeight);

        BloomUboData b0{Vec4(1.0f / static_cast<float>(m_sceneWidth), 1.0f / static_cast<float>(m_sceneHeight), m_settings.bloomThreshold, 0.0f)};
        m_renderCmd->writeBuffer(m_bloomUbo, &b0, sizeof(b0));
        nvrhi::GraphicsState s0;
        s0.pipeline = m_bloomPipeline;
        s0.framebuffer = m_bloomFbA;
        s0.bindings = {m_bloomExtractBs};
        s0.viewport.addViewportAndScissorRect(nvrhi::Viewport(bw, bh));
        m_renderCmd->setGraphicsState(s0);
        m_renderCmd->draw(nvrhi::DrawArguments().setVertexCount(3));
        ++m_stats.drawCalls;
        ++m_stats.postUiDrawCalls;

        BloomUboData b1{Vec4(1.0f / bw, 1.0f / bh, m_settings.bloomThreshold, 1.0f)};
        m_renderCmd->writeBuffer(m_bloomUbo, &b1, sizeof(b1));
        nvrhi::GraphicsState s1;
        s1.pipeline = m_bloomPipeline;
        s1.framebuffer = m_bloomFbB;
        s1.bindings = {m_bloomBlurHBs};
        s1.viewport.addViewportAndScissorRect(nvrhi::Viewport(bw, bh));
        m_renderCmd->setGraphicsState(s1);
        m_renderCmd->draw(nvrhi::DrawArguments().setVertexCount(3));
        ++m_stats.drawCalls;
        ++m_stats.postUiDrawCalls;

        BloomUboData b2{Vec4(1.0f / bw, 1.0f / bh, m_settings.bloomThreshold, 2.0f)};
        m_renderCmd->writeBuffer(m_bloomUbo, &b2, sizeof(b2));
        nvrhi::GraphicsState s2;
        s2.pipeline = m_bloomPipeline;
        s2.framebuffer = m_bloomFbA;
        s2.bindings = {m_bloomBlurVBs};
        s2.viewport.addViewportAndScissorRect(nvrhi::Viewport(bw, bh));
        m_renderCmd->setGraphicsState(s2);
        m_renderCmd->draw(nvrhi::DrawArguments().setVertexCount(3));
        ++m_stats.drawCalls;
        ++m_stats.postUiDrawCalls;
    }

    nvrhi::FramebufferHandle finalOutFb = m_ldrFb;
    nvrhi::GraphicsPipelineHandle activeTonemapPipe = m_tonemapPipeline;
    nvrhi::GraphicsPipelineHandle activeUiPipe = m_uiPipeline;
    bool usingDirectBackBuffer = false;
    if (directBackBuffer) {
        const auto& bbDesc = directBackBuffer->getDesc();
        if (bbDesc.width == m_outputWidth && bbDesc.height == m_outputHeight) {
            if (m_directTargetFormat != bbDesc.format || !m_directTonemapPipeline || !m_directUiPipeline) {
                nvrhi::FramebufferInfo fbInfo;
                fbInfo.addColorFormat(bbDesc.format);

                nvrhi::GraphicsPipelineDesc tPso;
                tPso.VS = m_fullscreenVS;
                tPso.PS = m_tonemapPS;
                tPso.bindingLayouts = {m_tonemapLayout};
                tPso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
                tPso.renderState.depthStencilState.depthTestEnable = false;
                tPso.renderState.depthStencilState.depthWriteEnable = false;
                m_directTonemapPipeline = m_device->createGraphicsPipeline(tPso, fbInfo);

                nvrhi::GraphicsPipelineDesc uPso;
                uPso.VS = m_uiVS;
                uPso.PS = m_uiPS;
                uPso.inputLayout = m_uiInputLayout;
                uPso.bindingLayouts = {m_uiLayout};
                uPso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
                uPso.renderState.depthStencilState.depthTestEnable = false;
                uPso.renderState.depthStencilState.depthWriteEnable = false;
                uPso.renderState.blendState.targets[0]
                    .setBlendEnable(true)
                    .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
                    .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha)
                    .setSrcBlendAlpha(nvrhi::BlendFactor::One)
                    .setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);
                m_directUiPipeline = m_device->createGraphicsPipeline(uPso, fbInfo);
                m_directTargetFormat = bbDesc.format;
            }
            auto& bbFb = m_backBufferFbs[directBackBuffer];
            if (!bbFb) {
                bbFb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(directBackBuffer));
            }
            if (bbFb && m_directTonemapPipeline && m_directUiPipeline) {
                finalOutFb = bbFb;
                activeTonemapPipe = m_directTonemapPipeline;
                activeUiPipe = m_directUiPipeline;
                usingDirectBackBuffer = true;
            }
        }
    }

    {
        const bool targetIsHardwareSrgb = usingDirectBackBuffer &&
            (m_directTargetFormat == nvrhi::Format::SRGBA8_UNORM ||
             m_directTargetFormat == nvrhi::Format::SBGRA8_UNORM);
        TonemapUboData tUbo;
        tUbo.params = Vec4(
            m_settings.exposure,
            static_cast<float>(m_settings.tonemapMode),
            m_settings.gamma,
            m_settings.enableBloom ? m_settings.bloomIntensity : 0.0f
        );
        tUbo.screenTint = Vec4(m_settings.screenTint, m_settings.vignetteIntensity);
        tUbo.colorGrade = Vec4(
            m_settings.saturation,
            m_settings.contrast,
            m_settings.sharpenStrength,
            targetIsHardwareSrgb ? 1.0f : 0.0f
        );
        m_renderCmd->writeBuffer(m_tonemapUbo, &tUbo, sizeof(tUbo));

        nvrhi::GraphicsState state;
        state.pipeline = activeTonemapPipe;
        state.framebuffer = finalOutFb;
        state.bindings = {m_tonemapBs};
        state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_outputWidth), static_cast<float>(m_outputHeight)));
        m_renderCmd->setGraphicsState(state);
        m_renderCmd->draw(nvrhi::DrawArguments().setVertexCount(3));
        ++m_stats.drawCalls;
        ++m_stats.postUiDrawCalls;
    }
    m_renderCmd->endTimerQuery(tfSlot.post);

    // ==================== Pass 6: 运行期 2D UiCanvas（原生输出分辨率，零缩放锯齿） ====================
    m_renderCmd->beginTimerQuery(tfSlot.ui);
    if (uiCanvas && !uiCanvas->GetDrawRanges().empty() && m_uiVertexBuffer[ringSlot]) {
        const float ow = static_cast<float>(m_outputWidth);
        const float oh = static_cast<float>(m_outputHeight);
        for (const auto& range : uiCanvas->GetDrawRanges()) {
            if (range.vertexCount == 0) continue;

            nvrhi::TextureHandle uTex = !range.textureKey.empty()
                ? GetOrUploadTexture(range.textureKey, false, false, false)
                : nullptr;
            const bool hasTex = (uTex != nullptr);
            nvrhi::ITexture* boundTex = hasTex ? uTex.Get() : m_whiteTex.Get();

            const bool texIsR8 = hasTex && (uTex->getDesc().format == nvrhi::Format::R8_UNORM);
            const float texMode = !hasTex ? 0.0f : (texIsR8 ? 2.0f : 1.0f);
            UiCanvasUboData uUbo{Vec4(uiCanvas->GetScreenWidth(), uiCanvas->GetScreenHeight(),
                                      texMode, range.nearestFilter ? 1.0f : 0.0f)};
            m_renderCmd->writeBuffer(m_uiUbo, &uUbo, sizeof(uUbo));

            auto& ubs = m_uiBsCache[boundTex];
            if (!ubs) {
                ubs = m_device->createBindingSet(
                    nvrhi::BindingSetDesc()
                        .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_uiUbo))
                        .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                        .addItem(nvrhi::BindingSetItem::Sampler(2, m_nearestClampSampler))
                        .addItem(nvrhi::BindingSetItem::Texture_SRV(3, boundTex)),
                    m_uiLayout
                );
            }

            const float sx = ow / std::max(1.0f, uiCanvas->GetScreenWidth());
            const float sy = oh / std::max(1.0f, uiCanvas->GetScreenHeight());
            const int scX0 = std::clamp(static_cast<int>(std::floor(range.clipRect.x * sx)), 0, static_cast<int>(m_outputWidth));
            const int scY0 = std::clamp(static_cast<int>(std::floor(range.clipRect.y * sy)), 0, static_cast<int>(m_outputHeight));
            const int scX1 = std::clamp(static_cast<int>(std::ceil((range.clipRect.x + range.clipRect.z) * sx)), scX0, static_cast<int>(m_outputWidth));
            const int scY1 = std::clamp(static_cast<int>(std::ceil((range.clipRect.y + range.clipRect.w) * sy)), scY0, static_cast<int>(m_outputHeight));
            if (scX1 <= scX0 || scY1 <= scY0) continue;

            nvrhi::GraphicsState state;
            state.pipeline = activeUiPipe;
            state.framebuffer = finalOutFb;
            state.bindings = {ubs};
            state.vertexBuffers = {{m_uiVertexBuffer[ringSlot], 0, 0}};
            state.viewport.viewports.push_back(nvrhi::Viewport(ow, oh));
            state.viewport.scissorRects.push_back(nvrhi::Rect(scX0, scX1, scY0, scY1));
            m_renderCmd->setGraphicsState(state);

            nvrhi::DrawArguments args;
            args.vertexCount = range.vertexCount;
            args.startVertexLocation = range.firstVertex;
            m_renderCmd->draw(args);
            ++m_stats.drawCalls;
            ++m_stats.postUiDrawCalls;
        }
    }
    m_renderCmd->endTimerQuery(tfSlot.ui);

    m_renderCmd->endTimerQuery(tfSlot.total);
    tfSlot.active = true;
    m_renderCmd->close();
    m_recordingMainCmd = false;
    m_lastFrameUsedDirectBackBuffer = usingDirectBackBuffer;
    if (usingDirectBackBuffer && m_context) {
        m_context->QueueSignalPresentSemaphore();
    }
    m_device->executeCommandList(m_renderCmd);

    const auto cpuEnd = std::chrono::steady_clock::now();
    m_stats.cpuRenderMs = std::chrono::duration<float, std::milli>(cpuEnd - cpuStart).count();
    m_smoothedFrameMs = m_smoothedFrameMs * 0.85f + std::max(0.1f, m_stats.cpuRenderMs) * 0.15f;
    if ((m_renderFrameIndex % 30u) == 0u ||
        !m_morphMeshCache.empty() || !m_instanceBufferCache.empty() ||
        m_totalMeshBytes > m_maxMeshBytes || m_totalTextureBytes > m_maxTextureBytes) {
        EvictUnusedGpuResources(world);
    }
}

void SceneRenderer::CopyToBackBuffer(nvrhi::ITexture* backBuffer) {
    if (!m_initialized || !m_ldrColorTex || !backBuffer) return;

    const auto& bbDesc = backBuffer->getDesc();
    if (!m_blitPipeline || m_blitCachedFormat != bbDesc.format) {
        nvrhi::FramebufferInfo fbInfo;
        fbInfo.addColorFormat(bbDesc.format);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = m_fullscreenVS;
        pso.PS = m_blitPS;
        pso.bindingLayouts = {m_blitLayout};
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = false;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        m_blitPipeline = m_device->createGraphicsPipeline(pso, fbInfo);
        m_blitCachedFormat = bbDesc.format;
    }

    if (!m_blitBs) {
        m_blitBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::Sampler(0, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(1, m_ldrColorTex))
                .addItem(nvrhi::BindingSetItem::PushConstants(0, 16)),
            m_blitLayout
        );
    }

    auto& fb = m_backBufferFbs[backBuffer];
    if (!fb) {
        fb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(backBuffer));
    }

    if (!m_blitCmd) m_blitCmd = m_device->createCommandList();
    m_blitCmd->open();
    nvrhi::GraphicsState state;
    state.pipeline = m_blitPipeline;
    state.framebuffer = fb;
    state.bindings = {m_blitBs};
    state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(bbDesc.width), static_cast<float>(bbDesc.height)));
    m_blitCmd->setGraphicsState(state);
    const bool targetIsHardwareSrgb =
        (bbDesc.format == nvrhi::Format::SRGBA8_UNORM || bbDesc.format == nvrhi::Format::SBGRA8_UNORM);
    const Vec4 blitPc(targetIsHardwareSrgb ? 1.0f : 0.0f, m_settings.gamma, 0.0f, 0.0f);
    m_blitCmd->setPushConstants(&blitPc, sizeof(blitPc));
    m_blitCmd->draw(nvrhi::DrawArguments().setVertexCount(3));
    m_blitCmd->close();
    m_device->executeCommandList(m_blitCmd);
}

bool SceneRenderer::ReadbackOutputRGBA8(ImageDataRGBA8& outImage) {
    if (!m_initialized || !m_context || !m_ldrColorTex) return false;
    return m_context->ReadbackTextureRGBA8(m_ldrColorTex, outImage);
}

bool SceneRenderer::CaptureViewportToPng(const std::string& path) {
    if (!m_initialized || !m_context || !m_ldrColorTex) return false;
    return m_context->SaveTextureToPng(m_ldrColorTex, path);
}

void SceneRenderer::Shutdown() {
    if (!m_initialized && !m_device) return;
    if (m_context) m_context->WaitIdle();
    FlushRetiredResources(true);

    InvalidateShadowCascades();
    m_renderFrameIndex = 0;
    m_cachedShadowWorldPtr = nullptr;
    m_cachedCsmCascadeCount = 0;
    m_cachedShadowBias = -1.0f;
    m_cachedShadowOrthoSize = -1.0f;
    m_iblBaker.Shutdown();
    m_ibl = {};

    m_backBufferFbs.clear();
    m_uiBsCache.clear();
    m_particleBsCache.clear();
    m_terrainBsCache.clear();
    m_objectBsCache.clear();
    m_textureCache.clear();
    m_totalTextureBytes = 0;
    m_totalMeshBytes = 0;
    m_resourceCacheEpoch = 1;
    m_dynResDwellFrames = 8u;
    m_totalDynamicResRebuilds = 0u;
    m_hasWallFrameSample = false;
    m_smoothedWallFrameMs = 16.67f;
    m_lastWallFrameMs = 16.67f;
    m_effectiveRenderScale = 1.0f;
    m_lastObjectSsboCount.fill(0);
    m_lastObjectSsboHash.fill(0);
    m_lastBoneSsboCount.fill(0);
    m_lastBoneSsboHash.fill(0);
    m_entityRenderCache.clear();
    m_persistentAutoBatches.clear();
    m_instanceBufferCache.clear();
    m_morphMeshCache.clear();
    m_meshCache.clear();
    m_skyboxCube = {};

    m_shadowBs.fill(nullptr);
    m_depthNormalBs.fill(nullptr);
    m_ssaoBs = nullptr;
    m_blurBs = nullptr;
    m_pbrSceneBs.fill(nullptr);
    m_skyboxBs = nullptr;
    m_bloomExtractBs = nullptr;
    m_bloomBlurHBs = nullptr;
    m_bloomBlurVBs = nullptr;
    m_tonemapBs = nullptr;
    m_blitBs = nullptr;
    m_debugBs = nullptr;

    m_uploadCmd = nullptr;
    m_renderCmd = nullptr;
    m_blitCmd = nullptr;
    for (auto& tf : m_gpuTimerRing) tf = {};

    m_uiVertexBuffer.fill(nullptr);
    m_uiVertexCapacity.fill(0);
    m_indirectArgsBuffer.fill(nullptr);
    m_indirectArgsCapacity.fill(0);
    m_clusterCullBs.fill(nullptr);
    m_clusterCullPipeline = nullptr;
    m_clusterCullLayout = nullptr;
    m_clusterIndexBuffer = nullptr;
    m_clusterGridBuffer = nullptr;
    m_clusterLightBuffer.fill(nullptr);
    m_clusterCullUbo = nullptr;
    m_taaBs[0] = nullptr;
    m_taaBs[1] = nullptr;
    m_taaHistoryFb[0] = nullptr;
    m_taaHistoryFb[1] = nullptr;
    m_taaHistoryTex[0] = nullptr;
    m_taaHistoryTex[1] = nullptr;
    m_taaPipeline = nullptr;
    m_taaLayout = nullptr;
    m_taaUbo = nullptr;
    m_taaHistoryValid = false;
    m_taaWorldPtr = nullptr;
    m_particleVertexBuffer.fill(nullptr);
    m_particleVertexCapacity.fill(0);
    m_debugVertexBuffer.fill(nullptr);
    m_debugVertexCapacity.fill(0);
    m_autoInstanceBuffer.fill(nullptr);
    m_autoInstanceCapacity.fill(0);
    m_boneSsbo.fill(nullptr);
    m_boneSsboCapacity.fill(0);
    m_objectSsbo.fill(nullptr);
    m_objectSsboCapacity.fill(0);

    m_debugUbo = nullptr;
    m_uiUbo = nullptr;
    m_particleUbo = nullptr;
    m_tonemapUbo = nullptr;
    m_bloomUbo = nullptr;
    m_skyboxUbo = nullptr;
    m_blurUbo = nullptr;
    m_ssaoUbo = nullptr;
    m_sceneUbo = nullptr;
    m_terrainUbo = nullptr;
    m_depthNormalUbo = nullptr;
    m_shadowUbo = nullptr;

    m_debugOverlayPipeline = nullptr;
    m_debugDepthPipeline = nullptr;
    m_debugLayout = nullptr;
    m_directUiPipeline = nullptr;
    m_uiPipeline = nullptr;
    m_uiVS = nullptr;
    m_uiPS = nullptr;
    m_uiLayout = nullptr;
    m_particleAddPipeline = nullptr;
    m_particleAlphaPipeline = nullptr;
    m_particleLayout = nullptr;
    m_blitPipeline = nullptr;
    m_blitLayout = nullptr;
    m_blitCachedFormat = nvrhi::Format::UNKNOWN;
    m_directTargetFormat = nvrhi::Format::UNKNOWN;
    m_blitPS = nullptr;
    m_fullscreenVS = nullptr;
    m_directTonemapPipeline = nullptr;
    m_tonemapPipeline = nullptr;
    m_tonemapPS = nullptr;
    m_tonemapLayout = nullptr;
    m_bloomPipeline = nullptr;
    m_bloomLayout = nullptr;
    m_skyboxPipeline = nullptr;
    m_skyboxLayout = nullptr;

    m_terrainPipeline = nullptr;
    m_outlinePipeline = nullptr;
    for (auto& arr : m_instancedPbrPipelines) {
        for (auto& p : arr) p = nullptr;
    }
    for (auto& arr : m_pbrPipelines) {
        for (auto& p : arr) p = nullptr;
    }
    for (auto& fs : m_pbrFragShaders) fs = nullptr;
    m_instancedPbrVS = nullptr;
    m_pbrVS = nullptr;
    m_terrainObjectLayout = nullptr;
    m_pbrObjectLayout = nullptr;
    m_pbrSceneLayout = nullptr;

    m_ssaoBlurPipeline = nullptr;
    m_ssaoPipeline = nullptr;
    m_ssaoBlurLayout = nullptr;
    m_ssaoLayout = nullptr;

    m_instancedDepthNormalDoubleSidedPipeline = nullptr;
    m_instancedDepthNormalPipeline = nullptr;
    m_depthNormalDoubleSidedPipeline = nullptr;
    m_depthNormalPipeline = nullptr;
    m_instancedDepthNormalVS = nullptr;
    m_depthNormalPS = nullptr;
    m_depthNormalVS = nullptr;
    m_depthNormalLayout = nullptr;

    m_instancedShadowDoubleSidedPipeline = nullptr;
    m_instancedShadowPipeline = nullptr;
    m_shadowDoubleSidedPipeline = nullptr;
    m_shadowPipeline = nullptr;
    m_instancedShadowVS = nullptr;
    m_shadowPS = nullptr;
    m_shadowVS = nullptr;
    m_shadowLayout = nullptr;

    m_uiInputLayout = nullptr;
    m_particleInputLayout = nullptr;
    m_debugInputLayout = nullptr;
    m_posOnlyInputLayout = nullptr;
    m_instancedInputLayout = nullptr;
    m_meshInputLayout = nullptr;

    m_ldrFb = nullptr;
    m_bloomFbB = nullptr;
    m_bloomFbA = nullptr;
    m_hdrFb = nullptr;
    m_ssaoBlurFb = nullptr;
    m_ssaoRawFb = nullptr;
    m_depthNormalFb = nullptr;
    for (auto& fb : m_shadowCascadeFbs) fb = nullptr;

    m_ldrColorTex = nullptr;
    m_bloomTexB = nullptr;
    m_bloomTexA = nullptr;
    m_hdrColorTex = nullptr;
    m_ssaoBlurTex = nullptr;
    m_ssaoRawTex = nullptr;
    m_mainDepthTex = nullptr;
    m_viewNormalTex = nullptr;
    m_shadowDepthTex = nullptr;

    m_ssaoNoiseTex = nullptr;
    m_blackTex = nullptr;
    m_flatNormalTex = nullptr;
    m_whiteTex = nullptr;
    m_shadowSampler = nullptr;
    m_nearestRepeatSampler = nullptr;
    m_nearestClampSampler = nullptr;
    m_linearRepeatSampler = nullptr;
    m_linearClampSampler = nullptr;

    m_device = nullptr;
    m_context = nullptr;
    m_assets = nullptr;
    m_initialized = false;
}

} // namespace vipterra
