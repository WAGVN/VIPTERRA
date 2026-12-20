/**
 * @file MonumentMeshGen.cpp
 * @brief 《镜塔回响》16 套纪念碑谷美学 PBR .glb 3D 模型与 256x256 纹理生成器
 * @details
 *  设计理念：
 *   - 遵循纪念碑谷标志性的极简古典建筑雕塑感：高雅象牙白大理石、青碧凿石、
 *     暖珊瑚陶土、拉丝古铜黄金与翡翠发光符文；
 *   - 每个模型由多组精确拼接的子几何体（Primitives）组成，各自绑定独立材质与
 *     256x256 程序化 BaseColor / Normal / MetallicRoughness / Emissive 贴图；
 *   - 所有几何体保证右手系外朝向 CCW 绕序与自动正交切线，渲染质感细腻无穿帮。
 */

#include "MonumentAssetGen.h"
#include "vipterra/asset/AssetTypes.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include <tiny_gltf.h>
#include <stb_image_write.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <glm/gtc/constants.hpp>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace vipterra::monument {

namespace {

// ============================================================================
// 基础多材质网格拼接构建器
// ============================================================================

struct SubMeshPart {
    MeshData mesh;
    int materialIndex = 0;
};

struct TextureBundle {
    std::string name;
    std::vector<std::uint8_t> baseColor;
    std::vector<std::uint8_t> normal;
    std::vector<std::uint8_t> mr;
    std::vector<std::uint8_t> emissive;
};

struct MatDef {
    std::string name;
    Vec4 baseColorFactor{1.0f};
    float metallic = 0.0f;
    float roughness = 0.5f;
    Vec3 emissiveFactor{0.0f};
    bool alphaBlend = false;
    bool doubleSided = false;
    int texBundleIndex = -1; // -1 表示纯因子材质，>=0 引用程序化 PBR 纹理组
};

/// 将源网格经过平移/旋转/缩放变换后合并进目标网格
void AppendTransformedMesh(MeshData& dst, const MeshData& src, const Mat4& xform) {
    const std::uint32_t baseVertex = static_cast<std::uint32_t>(dst.vertices.size());
    const Mat3 normalMat = glm::transpose(glm::inverse(Mat3(xform)));
    for (const auto& v : src.vertices) {
        Vertex tv;
        tv.position = Vec3(xform * Vec4(v.position, 1.0f));
        tv.normal = glm::normalize(normalMat * v.normal);
        tv.texCoord = v.texCoord;
        tv.tangent = Vec4(glm::normalize(Mat3(xform) * Vec3(v.tangent)), v.tangent.w);
        dst.vertices.push_back(tv);
    }
    for (std::uint32_t idx : src.indices) {
        dst.indices.push_back(baseVertex + idx);
    }
    dst.RecomputeBounds();
}

/// 生成长方体（可独立指定宽高深与 UV 缩放）
MeshData MakeBox(float sx, float sy, float sz, float uvScale = 1.0f) {
    MeshData m = ProceduralMesh::CreateCube(1.0f);
    for (auto& v : m.vertices) {
        v.position *= Vec3(sx, sy, sz);
        v.texCoord *= uvScale;
    }
    m.RecomputeBounds();
    return m;
}

/// 生成倒角棱台（八顶点上下底面独立尺寸，用于精致建筑台阶、底座、柱头）
MeshData MakeFrustumBox(float bx, float bz, float tx, float tz, float h) {
    MeshData m;
    const float hy = h * 0.5f;
    const float hbx = bx * 0.5f, hbz = bz * 0.5f;
    const float htx = tx * 0.5f, htz = tz * 0.5f;

    auto addQuad = [&](const Vec3& p0, const Vec3& p1, const Vec3& p2, const Vec3& p3) {
        const Vec3 n = glm::normalize(glm::cross(p1 - p0, p2 - p0));
        const Vec3 t = glm::normalize(p1 - p0);
        const std::uint32_t base = static_cast<std::uint32_t>(m.vertices.size());
        m.vertices.push_back({ p0, n, {0.0f, 1.0f}, Vec4(t, 1.0f) });
        m.vertices.push_back({ p1, n, {1.0f, 1.0f}, Vec4(t, 1.0f) });
        m.vertices.push_back({ p2, n, {1.0f, 0.0f}, Vec4(t, 1.0f) });
        m.vertices.push_back({ p3, n, {0.0f, 0.0f}, Vec4(t, 1.0f) });
        m.indices.push_back(base + 0); m.indices.push_back(base + 1); m.indices.push_back(base + 2);
        m.indices.push_back(base + 0); m.indices.push_back(base + 2); m.indices.push_back(base + 3);
    };

    const Vec3 b0(-hbx, -hy,  hbz), b1( hbx, -hy,  hbz), b2( hbx, -hy, -hbz), b3(-hbx, -hy, -hbz);
    const Vec3 t0(-htx,  hy,  htz), t1( htx,  hy,  htz), t2( htx,  hy, -htz), t3(-htx,  hy, -htz);

    addQuad(t0, t1, t2, t3); // 顶
    addQuad(b3, b2, b1, b0); // 底
    addQuad(b0, b1, t1, t0); // 前 +Z
    addQuad(b1, b2, t2, t1); // 右 +X
    addQuad(b2, b3, t3, t2); // 后 -Z
    addQuad(b3, b0, t0, t3); // 左 -X

    m.RecomputeBounds();
    return m;
}

/// 生成圆锥（用于艾拉礼服裙摆、尖塔屋顶、羽翼锥体）
MeshData MakeCone(float radiusBottom, float radiusTop, float height, int segments = 24) {
    MeshData m;
    const float hh = height * 0.5f;
    for (int i = 0; i <= segments; ++i) {
        const float u = static_cast<float>(i) / segments;
        const float a = u * glm::two_pi<float>();
        const float c = std::cos(a), s = std::sin(a);
        const Vec3 slopeN = glm::normalize(Vec3(c * height, radiusBottom - radiusTop, s * height));
        const Vec4 tan(-s, 0.0f, c, 1.0f);
        m.vertices.push_back({ {c * radiusBottom, -hh, s * radiusBottom}, slopeN, {u, 1.0f}, tan });
        m.vertices.push_back({ {c * radiusTop,     hh, s * radiusTop},    slopeN, {u, 0.0f}, tan });
    }
    for (int i = 0; i < segments; ++i) {
        const std::uint32_t i0 = static_cast<std::uint32_t>(i * 2);
        m.indices.push_back(i0 + 0); m.indices.push_back(i0 + 1); m.indices.push_back(i0 + 2);
        m.indices.push_back(i0 + 1); m.indices.push_back(i0 + 3); m.indices.push_back(i0 + 2);
    }
    // 底盖
    if (radiusBottom > 1e-4f) {
        const std::uint32_t bc = static_cast<std::uint32_t>(m.vertices.size());
        m.vertices.push_back({ {0, -hh, 0}, {0, -1, 0}, {0.5f, 0.5f}, {1, 0, 0, 1} });
        for (int i = 0; i <= segments; ++i) {
            const float a = (static_cast<float>(i) / segments) * glm::two_pi<float>();
            m.vertices.push_back({ {std::cos(a) * radiusBottom, -hh, std::sin(a) * radiusBottom}, {0, -1, 0}, {0.5f, 0.5f}, {1, 0, 0, 1} });
        }
        for (int i = 0; i < segments; ++i) {
            m.indices.push_back(bc); m.indices.push_back(bc + i + 1); m.indices.push_back(bc + i + 2);
        }
    }
    // 顶盖
    if (radiusTop > 1e-4f) {
        const std::uint32_t tc = static_cast<std::uint32_t>(m.vertices.size());
        m.vertices.push_back({ {0, hh, 0}, {0, 1, 0}, {0.5f, 0.5f}, {1, 0, 0, 1} });
        for (int i = 0; i <= segments; ++i) {
            const float a = (static_cast<float>(i) / segments) * glm::two_pi<float>();
            m.vertices.push_back({ {std::cos(a) * radiusTop, hh, std::sin(a) * radiusTop}, {0, 1, 0}, {0.5f, 0.5f}, {1, 0, 0, 1} });
        }
        for (int i = 0; i < segments; ++i) {
            m.indices.push_back(tc); m.indices.push_back(tc + i + 2); m.indices.push_back(tc + i + 1);
        }
    }
    m.RecomputeBounds();
    return m;
}

/// 生成精细圆环（用于点击光圈、星盘外环）
MeshData MakeTorus(float majorR, float minorR, int majorSeg = 36, int minorSeg = 12) {
    MeshData m;
    for (int i = 0; i <= majorSeg; ++i) {
        const float u = static_cast<float>(i) / majorSeg;
        const float phi = u * glm::two_pi<float>();
        const float cp = std::cos(phi), sp = std::sin(phi);
        for (int j = 0; j <= minorSeg; ++j) {
            const float v = static_cast<float>(j) / minorSeg;
            const float theta = v * glm::two_pi<float>();
            const float ct = std::cos(theta), st = std::sin(theta);
            const float r = majorR + minorR * ct;
            const Vec3 pos(r * cp, minorR * st, r * sp);
            const Vec3 n = glm::normalize(Vec3(ct * cp, st, ct * sp));
            const Vec4 tan(-sp, 0.0f, cp, 1.0f);
            m.vertices.push_back({ pos, n, {u, v}, tan });
        }
    }
    const int stride = minorSeg + 1;
    for (int i = 0; i < majorSeg; ++i) {
        for (int j = 0; j < minorSeg; ++j) {
            const std::uint32_t i0 = static_cast<std::uint32_t>(i * stride + j);
            const std::uint32_t i1 = i0 + 1;
            const std::uint32_t i2 = i0 + stride;
            const std::uint32_t i3 = i2 + 1;
            m.indices.push_back(i0); m.indices.push_back(i1); m.indices.push_back(i2);
            m.indices.push_back(i1); m.indices.push_back(i3); m.indices.push_back(i2);
        }
    }
    m.RecomputeBounds();
    return m;
}

/// 生成锐利几何八面体宝石（用于悬浮圣坛星晶与漂浮星尘）
MeshData MakeOctahedron(float rx, float ry, float rz) {
    MeshData m;
    const Vec3 top(0, ry, 0), bot(0, -ry, 0);
    const Vec3 ring[4] = { {rx, 0, 0}, {0, 0, -rz}, {-rx, 0, 0}, {0, 0, rz} };
    auto addTri = [&](const Vec3& a, const Vec3& b, const Vec3& c) {
        const Vec3 n = glm::normalize(glm::cross(b - a, c - a));
        const Vec3 t = glm::normalize(b - a);
        const std::uint32_t idx = static_cast<std::uint32_t>(m.vertices.size());
        m.vertices.push_back({ a, n, {0.5f, 0.0f}, Vec4(t, 1.0f) });
        m.vertices.push_back({ b, n, {0.0f, 1.0f}, Vec4(t, 1.0f) });
        m.vertices.push_back({ c, n, {1.0f, 1.0f}, Vec4(t, 1.0f) });
        m.indices.push_back(idx); m.indices.push_back(idx + 1); m.indices.push_back(idx + 2);
    };
    for (int i = 0; i < 4; ++i) {
        const int next = (i + 1) % 4;
        addTri(top, ring[i], ring[next]);
        addTri(bot, ring[next], ring[i]);
    }
    m.RecomputeBounds();
    return m;
}

// ============================================================================
// 6 套程序化 256x256 PBR 纹理组生成（BaseColor / Normal / MR / Emissive）
// ============================================================================

TextureBundle MakeMarbleTexture(const std::string& name, Vec3 colA, Vec3 colB, float roughnessBase, bool addGoldBorder = false) {
    constexpr int S = 256;
    TextureBundle tb;
    tb.name = name;
    tb.baseColor.resize(S * S * 4);
    tb.normal.resize(S * S * 4);
    tb.mr.resize(S * S * 4);
    tb.emissive.resize(S * S * 4, 0);

    for (int y = 0; y < S; ++y) {
        for (int x = 0; x < S; ++x) {
            const float u = static_cast<float>(x) / S;
            const float v = static_cast<float>(y) / S;
            const std::size_t idx = (static_cast<std::size_t>(y) * S + x) * 4;

            // 大理石细腻脉络纹理 + 微斜角石砖边缘凹槽
            const float vein = 0.5f + 0.5f * std::sin((u * 7.0f + v * 3.0f) * 3.14159f + 1.4f * std::sin(v * 12.0f));
            const float fine = 0.5f + 0.5f * std::cos((u * 19.0f - v * 13.0f) * 3.14159f);
            Vec3 c = glm::mix(colA, colB, vein * 0.65f + fine * 0.35f);

            const float edge = std::min({u, 1.0f - u, v, 1.0f - v});
            float rough = roughnessBase + 0.08f * vein;
            float metal = 0.02f;

            float nx = std::cos(u * 18.0f) * 0.06f;
            float ny = std::sin(v * 18.0f) * 0.06f;
            if (edge < 0.032f) {
                // 石砖嵌缝微暗与法线折角
                c *= 0.82f;
                rough += 0.14f;
                if (u < 0.032f) nx = -0.35f;
                else if (u > 0.968f) nx = 0.35f;
                if (v < 0.032f) ny = -0.35f;
                else if (v > 0.968f) ny = 0.35f;
            } else if (addGoldBorder && edge >= 0.055f && edge < 0.082f) {
                // 古典金线细框镶嵌
                c = Vec3(0.92f, 0.74f, 0.36f);
                metal = 0.92f;
                rough = 0.24f;
            }

            const Vec3 nrm = glm::normalize(Vec3(nx, ny, 1.0f));
            tb.baseColor[idx + 0] = static_cast<std::uint8_t>(std::clamp(c.r * 255.0f, 0.0f, 255.0f));
            tb.baseColor[idx + 1] = static_cast<std::uint8_t>(std::clamp(c.g * 255.0f, 0.0f, 255.0f));
            tb.baseColor[idx + 2] = static_cast<std::uint8_t>(std::clamp(c.b * 255.0f, 0.0f, 255.0f));
            tb.baseColor[idx + 3] = 255;

            tb.normal[idx + 0] = static_cast<std::uint8_t>((nrm.x * 0.5f + 0.5f) * 255.0f);
            tb.normal[idx + 1] = static_cast<std::uint8_t>((nrm.y * 0.5f + 0.5f) * 255.0f);
            tb.normal[idx + 2] = static_cast<std::uint8_t>((nrm.z * 0.5f + 0.5f) * 255.0f);
            tb.normal[idx + 3] = 255;

            tb.mr[idx + 0] = 255;
            tb.mr[idx + 1] = static_cast<std::uint8_t>(std::clamp(rough * 255.0f, 15.0f, 255.0f));
            tb.mr[idx + 2] = static_cast<std::uint8_t>(std::clamp(metal * 255.0f, 0.0f, 255.0f));
            tb.mr[idx + 3] = 255;

            tb.emissive[idx + 3] = 255;
        }
    }
    return tb;
}

TextureBundle MakeBrassGoldTexture() {
    constexpr int S = 256;
    TextureBundle tb;
    tb.name = "BrushedGold";
    tb.baseColor.resize(S * S * 4);
    tb.normal.resize(S * S * 4);
    tb.mr.resize(S * S * 4);
    tb.emissive.resize(S * S * 4, 0);

    for (int y = 0; y < S; ++y) {
        for (int x = 0; x < S; ++x) {
            const float u = static_cast<float>(x) / S;
            const float v = static_cast<float>(y) / S;
            const std::size_t idx = (static_cast<std::size_t>(y) * S + x) * 4;
            const float brush = 0.5f + 0.5f * std::sin(v * 180.0f + 0.6f * std::sin(u * 24.0f));
            const Vec3 c = glm::mix(Vec3(0.84f, 0.65f, 0.28f), Vec3(0.96f, 0.80f, 0.42f), brush * 0.4f);

            tb.baseColor[idx + 0] = static_cast<std::uint8_t>(c.r * 255.0f);
            tb.baseColor[idx + 1] = static_cast<std::uint8_t>(c.g * 255.0f);
            tb.baseColor[idx + 2] = static_cast<std::uint8_t>(c.b * 255.0f);
            tb.baseColor[idx + 3] = 255;

            const Vec3 nrm = glm::normalize(Vec3(0.0f, 0.08f * std::cos(v * 180.0f), 1.0f));
            tb.normal[idx + 0] = static_cast<std::uint8_t>((nrm.x * 0.5f + 0.5f) * 255.0f);
            tb.normal[idx + 1] = static_cast<std::uint8_t>((nrm.y * 0.5f + 0.5f) * 255.0f);
            tb.normal[idx + 2] = static_cast<std::uint8_t>((nrm.z * 0.5f + 0.5f) * 255.0f);
            tb.normal[idx + 3] = 255;

            tb.mr[idx + 0] = 255;
            tb.mr[idx + 1] = static_cast<std::uint8_t>((0.18f + 0.10f * brush) * 255.0f);
            tb.mr[idx + 2] = 245; // 高金属度
            tb.mr[idx + 3] = 255;
            tb.emissive[idx + 3] = 255;
        }
    }
    return tb;
}

TextureBundle MakeWaterTexture() {
    constexpr int S = 256;
    TextureBundle tb;
    tb.name = "MirrorWater";
    tb.baseColor.resize(S * S * 4);
    tb.normal.resize(S * S * 4);
    tb.mr.resize(S * S * 4);
    tb.emissive.resize(S * S * 4, 0);

    for (int y = 0; y < S; ++y) {
        for (int x = 0; x < S; ++x) {
            const float u = static_cast<float>(x) / S;
            const float v = static_cast<float>(y) / S;
            const std::size_t idx = (static_cast<std::size_t>(y) * S + x) * 4;

            // 低频柔滑绸缎水波纹（避免高频格子感，保留青碧镜面光泽）
            const float w1 = std::sin((u * 2.0f + v * 1.0f) * glm::two_pi<float>());
            const float w2 = std::cos((u * 1.0f - v * 2.0f) * glm::two_pi<float>());
            const float w3 = std::sin((u * 3.0f + v * 3.0f) * glm::two_pi<float>());
            const float blend = 0.5f + 0.08f * (0.5f * w1 + 0.35f * w2 + 0.15f * w3);
            const Vec3 col = glm::mix(Vec3(0.09f, 0.34f, 0.44f), Vec3(0.13f, 0.43f, 0.52f), blend);

            tb.baseColor[idx + 0] = static_cast<std::uint8_t>(col.r * 255.0f);
            tb.baseColor[idx + 1] = static_cast<std::uint8_t>(col.g * 255.0f);
            tb.baseColor[idx + 2] = static_cast<std::uint8_t>(col.b * 255.0f);
            tb.baseColor[idx + 3] = 255;

            const Vec3 nrm = glm::normalize(Vec3(
                0.025f * std::cos((u * 2.0f + v * 1.0f) * glm::two_pi<float>()),
                0.025f * std::sin((u * 1.0f - v * 2.0f) * glm::two_pi<float>()),
                1.0f));
            tb.normal[idx + 0] = static_cast<std::uint8_t>((nrm.x * 0.5f + 0.5f) * 255.0f);
            tb.normal[idx + 1] = static_cast<std::uint8_t>((nrm.y * 0.5f + 0.5f) * 255.0f);
            tb.normal[idx + 2] = static_cast<std::uint8_t>((nrm.z * 0.5f + 0.5f) * 255.0f);
            tb.normal[idx + 3] = 255;

            tb.mr[idx + 0] = 255;
            tb.mr[idx + 1] = 22; // 低粗糙度 (~0.086) 呈现静谧丝滑镜面水池
            tb.mr[idx + 2] = 75;
            tb.mr[idx + 3] = 255;
            tb.emissive[idx + 3] = 255;
        }
    }
    return tb;
}

std::vector<std::uint8_t> EncodePngRgba(int w, int h, const std::vector<std::uint8_t>& rgba) {
    std::vector<std::uint8_t> out;
    auto cb = [](void* ctx, void* data, int size) {
        auto* v = static_cast<std::vector<std::uint8_t>*>(ctx);
        const auto* p = static_cast<const std::uint8_t*>(data);
        v->insert(v->end(), p, p + size);
    };
    stbi_write_png_to_func(cb, &out, w, h, 4, rgba.data(), w * 4);
    return out;
}

/// 将多部件多材质的精细模型写出为标准嵌入式 .glb 文件
bool WriteComposedGlb(
    const std::string& outputPath,
    const std::string& modelName,
    const std::vector<SubMeshPart>& parts,
    const std::vector<MatDef>& materials,
    const std::vector<TextureBundle>& texBundles
) {
    tinygltf::Model model;
    model.asset.version = "2.0";
    model.asset.generator = "VIPTERRA MonumentMeshGen";

    tinygltf::Buffer bin;
    auto append = [&](const void* src, std::size_t sizeBytes, int target) -> int {
        while (bin.data.size() % 4 != 0) bin.data.push_back(0);
        const std::size_t offset = bin.data.size();
        const auto* ptr = static_cast<const std::uint8_t*>(src);
        bin.data.insert(bin.data.end(), ptr, ptr + sizeBytes);
        tinygltf::BufferView bv;
        bv.buffer = 0;
        bv.byteOffset = offset;
        bv.byteLength = sizeBytes;
        bv.target = target;
        const int idx = static_cast<int>(model.bufferViews.size());
        model.bufferViews.push_back(bv);
        return idx;
    };

    tinygltf::Sampler sampler;
    sampler.magFilter = TINYGLTF_TEXTURE_FILTER_LINEAR;
    sampler.minFilter = TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_LINEAR;
    sampler.wrapS = TINYGLTF_TEXTURE_WRAP_REPEAT;
    sampler.wrapT = TINYGLTF_TEXTURE_WRAP_REPEAT;
    model.samplers.push_back(sampler);

    auto addPng = [&](const std::vector<std::uint8_t>& rgba, const std::string& tname) -> int {
        const auto png = EncodePngRgba(256, 256, rgba);
        const int bv = append(png.data(), png.size(), 0);
        tinygltf::Image img;
        img.name = tname;
        img.mimeType = "image/png";
        img.bufferView = bv;
        const int imgIdx = static_cast<int>(model.images.size());
        model.images.push_back(img);
        tinygltf::Texture tex;
        tex.source = imgIdx;
        tex.sampler = 0;
        const int texIdx = static_cast<int>(model.textures.size());
        model.textures.push_back(tex);
        return texIdx;
    };

    struct BundleTexIds { int base = -1, nrm = -1, mr = -1; };
    std::vector<BundleTexIds> bundleIds(texBundles.size());
    for (std::size_t i = 0; i < texBundles.size(); ++i) {
        bundleIds[i].base = addPng(texBundles[i].baseColor, texBundles[i].name + "_Base");
        bundleIds[i].nrm  = addPng(texBundles[i].normal,    texBundles[i].name + "_Nrm");
        bundleIds[i].mr   = addPng(texBundles[i].mr,        texBundles[i].name + "_MR");
    }

    for (const auto& md : materials) {
        tinygltf::Material mat;
        mat.name = md.name;
        mat.doubleSided = md.doubleSided;
        mat.alphaMode = md.alphaBlend ? "BLEND" : "OPAQUE";
        mat.pbrMetallicRoughness.baseColorFactor = { md.baseColorFactor.r, md.baseColorFactor.g, md.baseColorFactor.b, md.baseColorFactor.a };
        mat.pbrMetallicRoughness.metallicFactor = md.metallic;
        mat.pbrMetallicRoughness.roughnessFactor = md.roughness;
        mat.emissiveFactor = { md.emissiveFactor.r, md.emissiveFactor.g, md.emissiveFactor.b };
        if (md.texBundleIndex >= 0 && md.texBundleIndex < static_cast<int>(bundleIds.size())) {
            const auto& ids = bundleIds[md.texBundleIndex];
            mat.pbrMetallicRoughness.baseColorTexture.index = ids.base;
            mat.pbrMetallicRoughness.metallicRoughnessTexture.index = ids.mr;
            mat.normalTexture.index = ids.nrm;
            // 有贴图时因子取 1.0 让贴图直接驱动金属/粗糙度
            mat.pbrMetallicRoughness.metallicFactor = 1.0;
            mat.pbrMetallicRoughness.roughnessFactor = 1.0;
        }
        model.materials.push_back(std::move(mat));
    }

    auto makeAcc = [&](int bv, int compType, std::size_t count, int type) -> int {
        tinygltf::Accessor acc;
        acc.bufferView = bv;
        acc.componentType = compType;
        acc.count = count;
        acc.type = type;
        const int idx = static_cast<int>(model.accessors.size());
        model.accessors.push_back(acc);
        return idx;
    };

    tinygltf::Mesh gltfMesh;
    gltfMesh.name = modelName;

    for (const auto& part : parts) {
        if (part.mesh.vertices.empty() || part.mesh.indices.empty()) continue;
        std::vector<Vec3> pos, nrm;
        std::vector<Vec2> uv;
        std::vector<Vec4> tan;
        pos.reserve(part.mesh.vertices.size());
        nrm.reserve(part.mesh.vertices.size());
        uv.reserve(part.mesh.vertices.size());
        tan.reserve(part.mesh.vertices.size());
        for (const auto& v : part.mesh.vertices) {
            pos.push_back(v.position);
            nrm.push_back(v.normal);
            uv.push_back(v.texCoord);
            tan.push_back(v.tangent);
        }

        const int bvPos = append(pos.data(), pos.size() * sizeof(Vec3), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvNrm = append(nrm.data(), nrm.size() * sizeof(Vec3), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvUv  = append(uv.data(),  uv.size()  * sizeof(Vec2), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvTan = append(tan.data(), tan.size() * sizeof(Vec4), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvIdx = append(part.mesh.indices.data(), part.mesh.indices.size() * sizeof(std::uint32_t), TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER);

        const int accPos = makeAcc(bvPos, TINYGLTF_COMPONENT_TYPE_FLOAT, pos.size(), TINYGLTF_TYPE_VEC3);
        model.accessors[accPos].minValues = { part.mesh.bounds.min.x, part.mesh.bounds.min.y, part.mesh.bounds.min.z };
        model.accessors[accPos].maxValues = { part.mesh.bounds.max.x, part.mesh.bounds.max.y, part.mesh.bounds.max.z };
        const int accNrm = makeAcc(bvNrm, TINYGLTF_COMPONENT_TYPE_FLOAT, nrm.size(), TINYGLTF_TYPE_VEC3);
        const int accUv  = makeAcc(bvUv,  TINYGLTF_COMPONENT_TYPE_FLOAT, uv.size(),  TINYGLTF_TYPE_VEC2);
        const int accTan = makeAcc(bvTan, TINYGLTF_COMPONENT_TYPE_FLOAT, tan.size(), TINYGLTF_TYPE_VEC4);
        const int accIdx = makeAcc(bvIdx, TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT, part.mesh.indices.size(), TINYGLTF_TYPE_SCALAR);

        tinygltf::Primitive prim;
        prim.attributes["POSITION"] = accPos;
        prim.attributes["NORMAL"] = accNrm;
        prim.attributes["TEXCOORD_0"] = accUv;
        prim.attributes["TANGENT"] = accTan;
        prim.indices = accIdx;
        prim.material = part.materialIndex;
        prim.mode = TINYGLTF_MODE_TRIANGLES;
        gltfMesh.primitives.push_back(prim);
    }

    model.buffers.push_back(std::move(bin));
    model.meshes.push_back(std::move(gltfMesh));

    tinygltf::Node node;
    node.name = modelName;
    node.mesh = 0;
    model.nodes.push_back(node);

    tinygltf::Scene scene;
    scene.name = "MonumentScene";
    scene.nodes.push_back(0);
    model.scenes.push_back(scene);
    model.defaultScene = 0;

    FileSystem::EnsureDirectory(fs::u8path(outputPath).parent_path().u8string());
    tinygltf::TinyGLTF writer;
    return writer.WriteGltfSceneToFile(&model, outputPath, true, true, false, true);
}

inline Mat4 Tr(float x, float y, float z) { return glm::translate(Mat4(1.0f), Vec3(x, y, z)); }
inline Mat4 TrRot(float x, float y, float z, float rxDeg, float ryDeg, float rzDeg) {
    return glm::translate(Mat4(1.0f), Vec3(x, y, z)) * glm::toMat4(glm::quat(glm::radians(Vec3(rxDeg, ryDeg, rzDeg))));
}

} // namespace

bool GenerateMonumentModels(const std::string& outputDir) {
    FileSystem::EnsureDirectory(outputDir);

    // 共用 6 套高精度 PBR 纹理
    const TextureBundle texIvory = MakeMarbleTexture("IvoryStone", Vec3(0.94f, 0.92f, 0.88f), Vec3(0.86f, 0.84f, 0.80f), 0.56f, true);
    const TextureBundle texTeal  = MakeMarbleTexture("TealStone",  Vec3(0.24f, 0.58f, 0.64f), Vec3(0.18f, 0.45f, 0.52f), 0.62f, false);
    const TextureBundle texCoral = MakeMarbleTexture("CoralTerracotta", Vec3(0.92f, 0.56f, 0.48f), Vec3(0.82f, 0.46f, 0.39f), 0.58f, true);
    const TextureBundle texGold  = MakeBrassGoldTexture();
    const TextureBundle texWater = MakeWaterTexture();

    bool ok = true;

    // -------------------------------------------------------------------------
    // 1. mv_tile_stone.glb：1x1x1 古典象牙白金线镶边大理石砖（带倒角顶板）
    // -------------------------------------------------------------------------
    {
        MeshData stoneBody, topCap;
        AppendTransformedMesh(stoneBody, MakeBox(0.98f, 0.82f, 0.98f), Tr(0, -0.09f, 0));
        AppendTransformedMesh(topCap, MakeFrustumBox(1.0f, 1.0f, 0.94f, 0.94f, 0.18f), Tr(0, 0.41f, 0));
        ok &= WriteComposedGlb(outputDir + "/mv_tile_stone.glb", "StoneTile",
            { {stoneBody, 0}, {topCap, 1} },
            {
                {"TealBase", Vec4(1.0f), 0.0f, 0.6f, Vec3(0.0f), false, false, 0},
                {"IvoryTop", Vec4(1.0f), 0.0f, 0.5f, Vec3(0.0f), false, false, 1},
            },
            { texTeal, texIvory });
    }

    // -------------------------------------------------------------------------
    // 2. mv_tile_coral.glb：暖珊瑚陶土高台石块
    // -------------------------------------------------------------------------
    {
        MeshData body, goldTrim;
        AppendTransformedMesh(body, MakeFrustumBox(0.98f, 0.98f, 1.0f, 1.0f, 0.92f), Tr(0, 0.04f, 0));
        AppendTransformedMesh(goldTrim, MakeBox(1.02f, 0.08f, 1.02f), Tr(0, -0.44f, 0));
        ok &= WriteComposedGlb(outputDir + "/mv_tile_coral.glb", "CoralTile",
            { {body, 0}, {goldTrim, 1} },
            {
                {"CoralStone", Vec4(1.0f), 0.0f, 0.58f, Vec3(0.0f), false, false, 0},
                {"GoldTrim",   Vec4(1.0f), 0.9f, 0.22f, Vec3(0.0f), false, false, 1},
            },
            { texCoral, texGold });
    }

    // -------------------------------------------------------------------------
    // 3. mv_stair_flight.glb：6 级精雕石阶 + 两侧矮栏杆（沿 -Z 方向逐级上升 1 米）
    // -------------------------------------------------------------------------
    {
        MeshData steps, rails;
        constexpr int N = 6;
        for (int i = 0; i < N; ++i) {
            const float z = 0.5f - (static_cast<float>(i) + 0.5f) / N;
            const float h = (static_cast<float>(i) + 1.0f) / N;
            // 基础偏移 y = -0.5 处起建到 +0.5 顶面，刚好无缝连接下一层顶部！
            AppendTransformedMesh(steps, MakeBox(0.84f, h, 1.0f / N + 0.01f), Tr(0, -0.5f + h * 0.5f, z));
        }
        // 两侧倾斜扶手与两端立柱
        AppendTransformedMesh(rails, MakeBox(0.08f, 0.28f, 0.10f), Tr(-0.44f, -0.15f,  0.43f));
        AppendTransformedMesh(rails, MakeBox(0.08f, 0.28f, 0.10f), Tr( 0.44f, -0.15f,  0.43f));
        AppendTransformedMesh(rails, MakeBox(0.08f, 0.28f, 0.10f), Tr(-0.44f,  0.60f, -0.43f));
        AppendTransformedMesh(rails, MakeBox(0.08f, 0.28f, 0.10f), Tr( 0.44f,  0.60f, -0.43f));
        AppendTransformedMesh(rails, MakeBox(0.09f, 0.08f, 1.32f), TrRot(-0.44f, 0.24f, 0.0f, 42.0f, 0, 0));
        AppendTransformedMesh(rails, MakeBox(0.09f, 0.08f, 1.32f), TrRot( 0.44f, 0.24f, 0.0f, 42.0f, 0, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_stair_flight.glb", "StairFlight",
            { {steps, 0}, {rails, 1} },
            {
                {"IvorySteps", Vec4(1.0f), 0.0f, 0.55f, Vec3(0.0f), false, false, 0},
                {"TealRails",  Vec4(1.0f), 0.0f, 0.62f, Vec3(0.0f), false, false, 1},
            },
            { texIvory, texTeal });
    }

    // -------------------------------------------------------------------------
    // 4. mv_arch_gate.glb：真实镂空摩尔式尖拱门廊（底柱 + 多段拱券 + 黄金门楣）
    // -------------------------------------------------------------------------
    {
        MeshData stone, gold;
        // 双立柱（垂直跨度坐在砖顶 y=0 起升至 y=1.95，中心按各自位置）
        AppendTransformedMesh(stone, MakeBox(0.16f, 1.30f, 0.24f), Tr(-0.42f, 0.65f, 0));
        AppendTransformedMesh(stone, MakeBox(0.16f, 1.30f, 0.24f), Tr( 0.42f, 0.65f, 0));
        AppendTransformedMesh(gold,  MakeBox(0.20f, 0.08f, 0.28f), Tr(-0.42f, 1.28f, 0));
        AppendTransformedMesh(gold,  MakeBox(0.20f, 0.08f, 0.28f), Tr( 0.42f, 1.28f, 0));
        // 尖拱门券与顶部山墙
        for (int s = 0; s < 7; ++s) {
            const float t = static_cast<float>(s) / 6.0f;
            const float angle = t * glm::pi<float>();
            const float px = -0.34f * std::cos(angle);
            const float py = 1.32f + 0.42f * std::sin(angle) + (1.0f - std::fabs(t - 0.5f) * 2.0f) * 0.14f;
            const float tilt = (0.5f - t) * 75.0f;
            AppendTransformedMesh(stone, MakeBox(0.18f, 0.16f, 0.24f), TrRot(px, py, 0, 0, 0, tilt));
        }
        AppendTransformedMesh(stone, MakeFrustumBox(1.04f, 0.28f, 0.88f, 0.24f, 0.22f), Tr(0, 1.98f, 0));
        AppendTransformedMesh(gold, MakeOctahedron(0.08f, 0.16f, 0.08f), Tr(0, 2.22f, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_arch_gate.glb", "ArchGate",
            { {stone, 0}, {gold, 1} },
            {
                {"IvoryArch", Vec4(1.0f), 0.0f, 0.52f, Vec3(0.0f), false, false, 0},
                {"GoldOrnament", Vec4(1.0f), 0.92f, 0.22f, Vec3(0.0f), false, false, 1},
            },
            { texIvory, texGold });
    }

    // -------------------------------------------------------------------------
    // 5. mv_pillar_carved.glb：12 棱古典凹槽立柱（高 1.0 米，可按 Y 缩放支撑任意高度）
    // -------------------------------------------------------------------------
    {
        MeshData shaft, capGold;
        AppendTransformedMesh(shaft, ProceduralMesh::CreateCylinder(0.24f, 0.88f, 12), Tr(0, 0.0f, 0));
        AppendTransformedMesh(capGold, MakeFrustumBox(0.62f, 0.62f, 0.50f, 0.50f, 0.08f), Tr(0, -0.46f, 0));
        AppendTransformedMesh(capGold, MakeFrustumBox(0.50f, 0.50f, 0.62f, 0.62f, 0.08f), Tr(0,  0.46f, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_pillar_carved.glb", "CarvedPillar",
            { {shaft, 0}, {capGold, 1} },
            {
                {"TealShaft", Vec4(1.0f), 0.0f, 0.60f, Vec3(0.0f), false, false, 0},
                {"GoldCap",   Vec4(1.0f), 0.88f, 0.26f, Vec3(0.0f), false, false, 1},
            },
            { texTeal, texGold });
    }

    // -------------------------------------------------------------------------
    // 6. mv_rotary_wheel.glb：4 臂黄铜星盘旋钮 + 中心翡翠宝珠
    // -------------------------------------------------------------------------
    {
        MeshData brass, jewel;
        AppendTransformedMesh(brass, MakeTorus(0.52f, 0.07f, 36, 12), Mat4(1.0f));
        AppendTransformedMesh(brass, ProceduralMesh::CreateCylinder(0.14f, 0.14f, 16), Mat4(1.0f));
        for (int k = 0; k < 4; ++k) {
            const float a = k * 90.0f;
            const float rad = glm::radians(a);
            AppendTransformedMesh(brass, MakeBox(0.10f, 0.09f, 0.58f), TrRot(std::sin(rad) * 0.42f, 0, std::cos(rad) * 0.42f, 0, a, 0));
            AppendTransformedMesh(brass, ProceduralMesh::CreateSphere(0.10f, 16, 10), Tr(std::sin(rad) * 0.72f, 0, std::cos(rad) * 0.72f));
        }
        AppendTransformedMesh(jewel, MakeOctahedron(0.12f, 0.16f, 0.12f), Tr(0, 0.08f, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_rotary_wheel.glb", "RotaryWheel",
            { {brass, 0}, {jewel, 1} },
            {
                {"BrassWheel", Vec4(1.0f), 0.94f, 0.22f, Vec3(0.0f), false, false, 0},
                {"EmeraldCore", Vec4(0.18f, 0.92f, 0.76f, 1.0f), 0.1f, 0.15f, Vec3(0.35f, 1.45f, 1.15f), false, false, -1},
            },
            { texGold });
    }

    // -------------------------------------------------------------------------
    // 7. mv_totem_prism.glb：双层雕纹青碧图腾棱柱 + 黄金菱形慧眼 + 顶面行走石台
    // -------------------------------------------------------------------------
    {
        MeshData body, topPlate, goldEye;
        AppendTransformedMesh(topPlate, MakeFrustumBox(1.0f, 1.0f, 0.94f, 0.94f, 0.18f), Tr(0, 0.41f, 0));
        AppendTransformedMesh(body, MakeBox(0.92f, 2.32f, 0.92f), Tr(0, -0.84f, 0));
        AppendTransformedMesh(goldEye, MakeBox(0.96f, 0.08f, 0.96f), Tr(0, -0.45f, 0));
        AppendTransformedMesh(goldEye, MakeOctahedron(0.14f, 0.22f, 0.52f), Tr(0, -0.85f, 0));
        AppendTransformedMesh(goldEye, MakeOctahedron(0.52f, 0.22f, 0.14f), Tr(0, -0.85f, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_totem_prism.glb", "TotemPrism",
            { {body, 0}, {topPlate, 1}, {goldEye, 2} },
            {
                {"TealTotem", Vec4(1.0f), 0.0f, 0.58f, Vec3(0.0f), false, false, 0},
                {"CoralTop",  Vec4(1.0f), 0.0f, 0.50f, Vec3(0.0f), false, false, 1},
                {"GoldEye",   Vec4(1.0f), 0.92f, 0.22f, Vec3(0.25f, 0.18f, 0.05f), false, false, 2},
            },
            { texTeal, texCoral, texGold });
    }

    // -------------------------------------------------------------------------
    // 8. mv_pressure_plate.glb：嵌金符文压力开关（坐落于砖面 y=0 上方）
    // -------------------------------------------------------------------------
    {
        MeshData rim, runePad;
        AppendTransformedMesh(rim, ProceduralMesh::CreateCylinder(0.38f, 0.08f, 8), Tr(0, 0.04f, 0));
        AppendTransformedMesh(runePad, ProceduralMesh::CreateCylinder(0.28f, 0.07f, 8), Tr(0, 0.06f, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_pressure_plate.glb", "PressurePlate",
            { {rim, 0}, {runePad, 1} },
            {
                {"GoldRim", Vec4(1.0f), 0.92f, 0.25f, Vec3(0.0f), false, false, 0},
                {"RuneGlow", Vec4(0.32f, 0.95f, 0.88f, 1.0f), 0.1f, 0.2f, Vec3(0.45f, 1.40f, 1.30f), false, false, -1},
            },
            { texGold });
    }

    // -------------------------------------------------------------------------
    // 9. mv_altar_monument.glb：双层八角圣坛 + 四柱华盖 + 中心悬浮黄金星轮
    // -------------------------------------------------------------------------
    {
        MeshData ivory, gold, jewel;
        AppendTransformedMesh(ivory, ProceduralMesh::CreateCylinder(0.56f, 0.10f, 8), Tr(0, 0.05f, 0));
        AppendTransformedMesh(ivory, ProceduralMesh::CreateCylinder(0.42f, 0.10f, 8), Tr(0, 0.15f, 0));
        for (int k = 0; k < 4; ++k) {
            const float a = glm::radians(45.0f + k * 90.0f);
            AppendTransformedMesh(gold, ProceduralMesh::CreateCylinder(0.035f, 1.15f, 10), Tr(std::cos(a) * 0.36f, 0.72f, std::sin(a) * 0.36f));
        }
        AppendTransformedMesh(ivory, MakeCone(0.52f, 0.05f, 0.55f, 8), Tr(0, 1.56f, 0));
        AppendTransformedMesh(gold,  MakeOctahedron(0.08f, 0.16f, 0.08f), Tr(0, 1.92f, 0));
        AppendTransformedMesh(jewel, MakeOctahedron(0.18f, 0.28f, 0.18f), Tr(0, 0.78f, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_altar_monument.glb", "SummitAltar",
            { {ivory, 0}, {gold, 1}, {jewel, 2} },
            {
                {"AltarStone", Vec4(1.0f), 0.0f, 0.45f, Vec3(0.0f), false, false, 0},
                {"AltarGold",  Vec4(1.0f), 0.94f, 0.18f, Vec3(0.0f), false, false, 1},
                {"AltarStar",  Vec4(1.0f, 0.88f, 0.48f, 1.0f), 0.85f, 0.15f, Vec3(1.6f, 1.1f, 0.35f), false, false, -1},
            },
            { texIvory, texGold });
    }

    // -------------------------------------------------------------------------
    // 10. mv_lantern_tower.glb：水榭莲花穹顶灯塔（温暖琥珀自发光窗）
    // -------------------------------------------------------------------------
    {
        MeshData tower, dome, glowWindow;
        AppendTransformedMesh(tower, MakeBox(1.1f, 4.2f, 1.1f), Tr(0, 2.1f, 0));
        AppendTransformedMesh(tower, MakeFrustumBox(1.36f, 1.36f, 1.18f, 1.18f, 0.35f), Tr(0, 0.18f, 0));
        AppendTransformedMesh(dome,  MakeCone(0.75f, 0.04f, 1.2f, 8), Tr(0, 4.8f, 0));
        AppendTransformedMesh(glowWindow, MakeBox(1.14f, 0.65f, 0.42f), Tr(0, 3.35f, 0));
        AppendTransformedMesh(glowWindow, MakeBox(0.42f, 0.65f, 1.14f), Tr(0, 3.35f, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_lantern_tower.glb", "LanternTower",
            { {tower, 0}, {dome, 1}, {glowWindow, 2} },
            {
                {"TowerTeal", Vec4(1.0f), 0.0f, 0.60f, Vec3(0.0f), false, false, 0},
                {"DomeCoral", Vec4(1.0f), 0.0f, 0.50f, Vec3(0.0f), false, false, 1},
                {"AmberLantern", Vec4(1.0f, 0.82f, 0.50f, 1.0f), 0.0f, 0.25f, Vec3(2.4f, 1.45f, 0.55f), false, false, -1},
            },
            { texTeal, texCoral });
    }

    // -------------------------------------------------------------------------
    // 11. mv_hero_ida.glb：折纸几何风主角艾拉（原点在脚底 y=0）
    // -------------------------------------------------------------------------
    {
        MeshData cloak, cape, skin, goldCrown;
        AppendTransformedMesh(cloak, MakeCone(0.24f, 0.09f, 0.58f, 16), Tr(0, 0.35f, 0));
        AppendTransformedMesh(cape,  MakeCone(0.15f, 0.06f, 0.22f, 16), Tr(0, 0.60f, 0));
        AppendTransformedMesh(skin,  ProceduralMesh::CreateSphere(0.11f, 20, 12), Tr(0, 0.78f, 0));
        AppendTransformedMesh(cloak, MakeCone(0.13f, 0.005f, 0.26f, 16), Tr(0, 0.96f, 0)); // 标志性高白锥帽
        AppendTransformedMesh(goldCrown, MakeTorus(0.12f, 0.018f, 20, 8), Tr(0, 0.86f, 0));
        AppendTransformedMesh(skin,  MakeBox(0.055f, 0.12f, 0.065f), Tr(-0.06f, 0.06f, 0));
        AppendTransformedMesh(skin,  MakeBox(0.055f, 0.12f, 0.065f), Tr( 0.06f, 0.06f, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_hero_ida.glb", "HeroIda",
            { {cloak, 0}, {cape, 1}, {skin, 2}, {goldCrown, 3} },
            {
                {"IdaWhite", Vec4(0.98f, 0.97f, 0.95f, 1.0f), 0.02f, 0.42f, Vec3(0.08f, 0.08f, 0.09f), false, false, -1},
                {"IdaTeal",  Vec4(0.32f, 0.70f, 0.76f, 1.0f), 0.05f, 0.45f, Vec3(0.0f), false, false, -1},
                {"IdaDark",  Vec4(0.14f, 0.15f, 0.19f, 1.0f), 0.0f,  0.55f, Vec3(0.0f), false, false, -1},
                {"IdaGold",  Vec4(1.0f), 0.92f, 0.20f, Vec3(0.15f, 0.10f, 0.02f), false, false, 0},
            },
            { texGold });
    }

    // -------------------------------------------------------------------------
    // 12. mv_echo_avatar.glb：半透明青蓝自发光水晶回响分身
    // -------------------------------------------------------------------------
    {
        MeshData ghost;
        AppendTransformedMesh(ghost, MakeCone(0.24f, 0.09f, 0.58f, 16), Tr(0, 0.35f, 0));
        AppendTransformedMesh(ghost, ProceduralMesh::CreateSphere(0.11f, 18, 10), Tr(0, 0.78f, 0));
        AppendTransformedMesh(ghost, MakeCone(0.13f, 0.005f, 0.26f, 16), Tr(0, 0.96f, 0));
        AppendTransformedMesh(ghost, MakeTorus(0.30f, 0.02f, 24, 8), Tr(0, 0.04f, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_echo_avatar.glb", "EchoAvatar",
            { {ghost, 0} },
            {
                {"EchoCrystal", Vec4(0.35f, 0.92f, 1.0f, 0.58f), 0.15f, 0.18f, Vec3(0.35f, 1.15f, 1.65f), true, true, -1},
            },
            {});
    }

    // -------------------------------------------------------------------------
    // 13. mv_sentinel_crow.glb：折纸几何风守望渡鸦（原点在脚底 y=0）
    // -------------------------------------------------------------------------
    {
        MeshData body, beak;
        AppendTransformedMesh(body, MakeCone(0.18f, 0.08f, 0.44f, 10), TrRot(0, 0.26f, 0, -14.0f, 0, 0));
        AppendTransformedMesh(body, ProceduralMesh::CreateSphere(0.11f, 14, 10), Tr(0, 0.52f, 0.06f));
        AppendTransformedMesh(body, MakeBox(0.06f, 0.28f, 0.16f), TrRot(-0.18f, 0.28f, -0.02f, 0, 0,  16.0f));
        AppendTransformedMesh(body, MakeBox(0.06f, 0.28f, 0.16f), TrRot( 0.18f, 0.28f, -0.02f, 0, 0, -16.0f));
        AppendTransformedMesh(beak, MakeCone(0.055f, 0.002f, 0.22f, 8), TrRot(0, 0.52f, 0.20f, 95.0f, 0, 0));

        ok &= WriteComposedGlb(outputDir + "/mv_sentinel_crow.glb", "SentinelCrow",
            { {body, 0}, {beak, 1} },
            {
                {"CrowInk",  Vec4(0.11f, 0.12f, 0.16f, 1.0f), 0.22f, 0.36f, Vec3(0.0f), false, false, -1},
                {"CrowGold", Vec4(1.0f), 0.92f, 0.22f, Vec3(0.1f, 0.08f, 0.02f), false, false, 0},
            },
            { texGold });
    }

    // -------------------------------------------------------------------------
    // 14. mv_water_basin.glb：68x68 无垠静谧镜面水池（全覆盖 16:9 正交视口）
    // -------------------------------------------------------------------------
    {
        MeshData water = MakeBox(68.0f, 0.16f, 68.0f, 3.0f);
        ok &= WriteComposedGlb(outputDir + "/mv_water_basin.glb", "WaterBasin",
            { {water, 0} },
            { {"MirrorWaterMat", Vec4(1.0f), 0.25f, 0.12f, Vec3(0.0f), false, false, 0} },
            { texWater });
    }

    // -------------------------------------------------------------------------
    // 15. mv_click_ring.glb：精细镂空金色寻路指示圆环
    // -------------------------------------------------------------------------
    {
        MeshData ring = MakeTorus(0.32f, 0.03f, 32, 8);
        ok &= WriteComposedGlb(outputDir + "/mv_click_ring.glb", "ClickRing",
            { {ring, 0} },
            { {"ClickRingGold", Vec4(1.0f, 0.88f, 0.42f, 1.0f), 0.6f, 0.2f, Vec3(1.5f, 1.1f, 0.3f), false, false, -1} },
            {});
    }

    // -------------------------------------------------------------------------
    // 16. mv_star_petal.glb：通关庆典悬浮发光金色星晶
    // -------------------------------------------------------------------------
    {
        MeshData star = MakeOctahedron(0.12f, 0.20f, 0.12f);
        ok &= WriteComposedGlb(outputDir + "/mv_star_petal.glb", "StarPetal",
            { {star, 0} },
            { {"StarGlow", Vec4(1.0f, 0.90f, 0.48f, 1.0f), 0.5f, 0.15f, Vec3(2.2f, 1.6f, 0.5f), false, false, -1} },
            {});
    }

    if (ok) {
        VIPTERRA_LOG_INFO("AssetGen", "全部 16 套《镜塔回响》PBR .glb 3D 模型生成完成: ", outputDir);
    }
    return ok;
}

} // namespace vipterra::monument
