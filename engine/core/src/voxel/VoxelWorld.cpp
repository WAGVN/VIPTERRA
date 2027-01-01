/**
 * @file VoxelWorld.cpp
 * @brief 生产级体素世界系统实现（稀疏 16³ Section、4×4×4 洞穴插值、Section 网格切片缓存、双通道光照、多线程碰撞预构建、CRC32 V2 RLE）
 */

#include "vipterra/voxel/VoxelWorld.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/JobSystem.h"
#include "vipterra/core/SaveSystem.h"
#include "vipterra/math/Noise.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/renderer/SceneRenderer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_set>

namespace vipterra {
namespace {

constexpr std::uint32_t kChunkMagic = 0x4B484356u; // 'VCHK'
constexpr std::uint16_t kChunkVersionV1 = 1;
constexpr std::uint16_t kChunkVersionV2 = 2;

// 流体元数据编码：bits[4:0]=水平扩散距离(0..31)，bit[5]=垂直下落瀑布标志
constexpr std::uint16_t kFluidDistMask = 0x1Fu;
constexpr std::uint16_t kFluidFallingBit = 0x20u;
constexpr int kWaterMaxSpread = 16;
constexpr int kLavaOverworldMaxSpread = 8;
constexpr int kLavaNetherMaxSpread = 12;

constexpr int FluidDist(std::uint16_t m) noexcept {
    return static_cast<int>(m & kFluidDistMask);
}
constexpr bool FluidIsFalling(std::uint16_t m) noexcept {
    return (m & kFluidFallingBit) != 0u;
}
constexpr bool FluidIsSource(std::uint16_t m) noexcept {
    return (m & (kFluidDistMask | kFluidFallingBit)) == 0u;
}
constexpr std::uint16_t MakeFluidMeta(int dist, bool falling) noexcept {
    return static_cast<std::uint16_t>((std::clamp(dist, 0, 31) & static_cast<int>(kFluidDistMask)) | (falling ? kFluidFallingBit : 0u));
}

constexpr int kFloorDiv(int a, int b) noexcept {
    return (a >= 0) ? (a / b) : ((a - b + 1) / b);
}

constexpr int kFloorMod(int a, int b) noexcept {
    const int r = a % b;
    return (r < 0) ? (r + b) : r;
}

inline std::uint32_t NextFastRand(std::uint32_t& s) noexcept {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

/// 标准 IEEE 802.3 CRC32 校验（用于 RLE V2 区块数据完整性校验）
inline std::uint32_t ComputeCrc32(const std::uint8_t* data, std::size_t len) noexcept {
    static const std::array<std::uint32_t, 256> kTable = []() {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        crc = kTable[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

inline void AppendCollisionQuad(
    std::vector<Vertex>& outVerts,
    std::vector<std::uint32_t>& outIndices,
    const Vec3& p0, const Vec3& p1, const Vec3& p2, const Vec3& p3,
    const Vec3& normal, const Vec3& tangentDir
) {
    const std::uint32_t base = static_cast<std::uint32_t>(outVerts.size());
    Vertex v0; v0.position = p0; v0.normal = normal; v0.tangent = Vec4(tangentDir, 1.0f);
    Vertex v1; v1.position = p1; v1.normal = normal; v1.tangent = Vec4(tangentDir, 1.0f);
    Vertex v2; v2.position = p2; v2.normal = normal; v2.tangent = Vec4(tangentDir, 1.0f);
    Vertex v3; v3.position = p3; v3.normal = normal; v3.tangent = Vec4(tangentDir, 1.0f);
    outVerts.push_back(v0); outVerts.push_back(v1); outVerts.push_back(v2); outVerts.push_back(v3);
    outIndices.push_back(base + 0); outIndices.push_back(base + 1); outIndices.push_back(base + 2);
    outIndices.push_back(base + 0); outIndices.push_back(base + 2); outIndices.push_back(base + 3);
}

inline std::int8_t QuantizeNormComponent(float v) noexcept {
    const float clamped = std::clamp(v, -1.0f, 1.0f);
    return static_cast<std::int8_t>(std::lround(clamped * 127.0f));
}

inline std::uint16_t QuantizeUv01(float v) noexcept {
    const float clamped = std::clamp(v, 0.0f, 1.0f);
    return static_cast<std::uint16_t>(std::lround(clamped * 65535.0f));
}

inline std::uint8_t QuantizeColor01(float v) noexcept {
    const float clamped = std::clamp(v, 0.0f, 1.0f);
    return static_cast<std::uint8_t>(std::lround(clamped * 255.0f));
}

inline VoxelSectionVertex MakeVoxelSectionVertex(
    const Vec3& pos,
    const Vec3& normal,
    const Vec3& tangentDir,
    const Vec2& uv,
    const Vec4& color,
    const UVec4& lightMeta
) noexcept {
    VoxelSectionVertex v;
    v.px = pos.x; v.py = pos.y; v.pz = pos.z;
    v.nx = QuantizeNormComponent(normal.x);
    v.ny = QuantizeNormComponent(normal.y);
    v.nz = QuantizeNormComponent(normal.z);
    v.tx = QuantizeNormComponent(tangentDir.x);
    v.ty = QuantizeNormComponent(tangentDir.y);
    v.tz = QuantizeNormComponent(tangentDir.z);
    v.u = QuantizeUv01(uv.x);
    v.v = QuantizeUv01(uv.y);
    v.r = QuantizeColor01(color.r);
    v.g = QuantizeColor01(color.g);
    v.b = QuantizeColor01(color.b);
    v.a = QuantizeColor01(color.a);
    v.sun = static_cast<std::uint8_t>(std::min(15u, lightMeta.x));
    v.blk = static_cast<std::uint8_t>(std::min(15u, lightMeta.y));
    v.tintType = static_cast<std::uint8_t>(std::min(255u, lightMeta.z));
    return v;
}

inline void AppendVertexAOQuad(
    std::vector<VoxelSectionVertex>& outVerts,
    std::vector<std::uint32_t>& outIndices,
    const Vec3& p0, const Vec3& p1, const Vec3& p2, const Vec3& p3,
    const Vec3& normal, const Vec3& tangentDir,
    const Vec2& uvMin, const Vec2& uvMax,
    const Vec4& c0, const Vec4& c1, const Vec4& c2, const Vec4& c3,
    float lum0, float lum1, float lum2, float lum3,
    const UVec4& lightMeta = UVec4(15u, 0u, 0u, 0u)
) {
    const std::uint32_t base = static_cast<std::uint32_t>(outVerts.size());

    outVerts.push_back(MakeVoxelSectionVertex(p0, normal, tangentDir, Vec2(uvMin.x, uvMax.y), c0, lightMeta));
    outVerts.push_back(MakeVoxelSectionVertex(p1, normal, tangentDir, Vec2(uvMax.x, uvMax.y), c1, lightMeta));
    outVerts.push_back(MakeVoxelSectionVertex(p2, normal, tangentDir, Vec2(uvMax.x, uvMin.y), c2, lightMeta));
    outVerts.push_back(MakeVoxelSectionVertex(p3, normal, tangentDir, Vec2(uvMin.x, uvMin.y), c3, lightMeta));

    // 根据 AO/亮度对角线和选择最优剖分方向，消除四边体素面明暗各向异性折痕
    if (lum0 + lum2 >= lum1 + lum3) {
        outIndices.push_back(base + 0);
        outIndices.push_back(base + 1);
        outIndices.push_back(base + 2);
        outIndices.push_back(base + 0);
        outIndices.push_back(base + 2);
        outIndices.push_back(base + 3);
    } else {
        outIndices.push_back(base + 1);
        outIndices.push_back(base + 2);
        outIndices.push_back(base + 3);
        outIndices.push_back(base + 1);
        outIndices.push_back(base + 3);
        outIndices.push_back(base + 0);
    }
}

inline void AppendCollisionBoxSubmesh(
    std::vector<Vec3>& outVerts,
    std::vector<std::uint32_t>& outIndices,
    const Vec3& boxMin,
    const Vec3& boxMax
) {
    const Vec3 c = (boxMin + boxMax) * 0.5f;
    const Vec3 h = (boxMax - boxMin) * 0.5f;
    struct BoxFace { Vec3 n, r, u; };
    static constexpr BoxFace bf[6] = {
        { { 1, 0, 0}, { 0, 0,-1}, {0, 1, 0} },
        { {-1, 0, 0}, { 0, 0, 1}, {0, 1, 0} },
        { { 0, 1, 0}, { 1, 0, 0}, {0, 0,-1} },
        { { 0,-1, 0}, { 1, 0, 0}, {0, 0, 1} },
        { { 0, 0, 1}, { 1, 0, 0}, {0, 1, 0} },
        { { 0, 0,-1}, {-1, 0, 0}, {0, 1, 0} },
    };
    for (int fi = 0; fi < 6; ++fi) {
        const auto& f = bf[fi];
        const Vec3 fc = c + f.n * h;
        const Vec3 hr = f.r * h;
        const Vec3 hu = f.u * h;
        const std::uint32_t base = static_cast<std::uint32_t>(outVerts.size());
        outVerts.push_back(fc - hr - hu);
        outVerts.push_back(fc + hr - hu);
        outVerts.push_back(fc + hr + hu);
        outVerts.push_back(fc - hr + hu);
        outIndices.push_back(base + 0);
        outIndices.push_back(base + 1);
        outIndices.push_back(base + 2);
        outIndices.push_back(base + 0);
        outIndices.push_back(base + 2);
        outIndices.push_back(base + 3);
    }
}

inline void AppendBoxSubmesh(
    std::vector<VoxelSectionVertex>& outVerts,
    std::vector<std::uint32_t>& outIndices,
    const Vec3& boxMin,
    const Vec3& boxMax,
    const std::array<std::uint16_t, 6>& faceTiles,
    int atlasCols,
    int atlasRows,
    const Vec4& color,
    const UVec4& lightMeta = UVec4(15u, 0u, 0u, 0u)
) {
    const float invCols = 1.0f / static_cast<float>(std::max(1, atlasCols));
    const float invRows = 1.0f / static_cast<float>(std::max(1, atlasRows));
    const float padU = invCols * 0.002f;
    const float padV = invRows * 0.002f;

    const Vec3 c = (boxMin + boxMax) * 0.5f;
    const Vec3 h = (boxMax - boxMin) * 0.5f;

    struct BoxFace {
        Vec3 n, r, u;
        float shade;
    };
    static constexpr BoxFace bf[6] = {
        { { 1, 0, 0}, { 0, 0,-1}, {0, 1, 0}, 0.86f }, // +X
        { {-1, 0, 0}, { 0, 0, 1}, {0, 1, 0}, 0.86f }, // -X
        { { 0, 1, 0}, { 1, 0, 0}, {0, 0,-1}, 1.00f }, // +Y
        { { 0,-1, 0}, { 1, 0, 0}, {0, 0, 1}, 0.62f }, // -Y
        { { 0, 0, 1}, { 1, 0, 0}, {0, 1, 0}, 0.92f }, // +Z
        { { 0, 0,-1}, {-1, 0, 0}, {0, 1, 0}, 0.92f }, // -Z
    };

    for (int fi = 0; fi < 6; ++fi) {
        const auto& f = bf[fi];
        const Vec3 fc = c + f.n * h;
        const Vec3 hr = f.r * h;
        const Vec3 hu = f.u * h;

        const std::uint16_t tile = faceTiles[static_cast<std::size_t>(fi)];
        const int col = static_cast<int>(tile) % atlasCols;
        const int row = static_cast<int>(tile) / atlasCols;
        const Vec2 uvMin(col * invCols + padU, row * invRows + padV);
        const Vec2 uvMax((col + 1) * invCols - padU, (row + 1) * invRows - padV);

        const Vec4 fcCol(color.r * f.shade, color.g * f.shade, color.b * f.shade, color.a);
        AppendVertexAOQuad(
            outVerts, outIndices,
            fc - hr - hu, fc + hr - hu, fc + hr + hu, fc - hr + hu,
            f.n, f.r, uvMin, uvMax,
            fcCol, fcCol, fcCol, fcCol,
            1.0f, 1.0f, 1.0f, 1.0f,
            lightMeta
        );
    }
}

struct LightNode {
    int x = 0;
    int y = 0;
    int z = 0;
};

struct LightRemoveNode {
    int x = 0;
    int y = 0;
    int z = 0;
    std::uint8_t val = 0;
};

struct ThreadLightScratch {
    std::vector<LightNode> sunAddQ;
    std::vector<LightRemoveNode> sunRmQ;
    std::vector<LightNode> blkAddQ;
    std::vector<LightRemoveNode> blkRmQ;
};

inline ThreadLightScratch& GetLightScratch() noexcept {
    thread_local ThreadLightScratch scratch;
    return scratch;
}

constexpr int kDirs[6][3] = {
    { 1,  0,  0},
    {-1,  0,  0},
    { 0,  1,  0},
    { 0, -1,  0},
    { 0,  0,  1},
    { 0,  0, -1}
};

constexpr int kHorizDirs[4][2] = {
    { 1,  0},
    {-1,  0},
    { 0,  1},
    { 0, -1}
};

inline bool IsRedstoneTrackedBlock(const BlockDef* def) noexcept {
    return def && (def->isRedstonePowerSource || def->isRedstoneWire || def->isRedstoneConductor || def->isRedstoneRepeater);
}

inline void UnpackChunkKey(std::uint64_t key, int& outCx, int& outCz) noexcept {
    outCx = static_cast<int>(static_cast<std::int32_t>(static_cast<std::uint32_t>(key >> 32)));
    outCz = static_cast<int>(static_cast<std::int32_t>(static_cast<std::uint32_t>(key & 0xFFFFFFFFu)));
}

inline std::uint64_t NextGlobalCacheEpoch() noexcept {
    static std::atomic<std::uint64_t> gNextEpoch{1};
    return gNextEpoch.fetch_add(1, std::memory_order_relaxed);
}

inline void AppendMeshSlice(
    MeshData& dst,
    const std::vector<VoxelSectionVertex>& srcVerts,
    const std::vector<std::uint32_t>& srcIndices
) {
    if (srcIndices.empty()) return;
    const std::uint32_t base = static_cast<std::uint32_t>(dst.vertices.size());
    dst.vertices.reserve(dst.vertices.size() + srcVerts.size());
    constexpr float kInv127 = 1.0f / 127.0f;
    constexpr float kInv255 = 1.0f / 255.0f;
    constexpr float kInv65535 = 1.0f / 65535.0f;
    for (const auto& sv : srcVerts) {
        Vertex v;
        v.position = Vec3(sv.px, sv.py, sv.pz);
        v.normal = Vec3(sv.nx * kInv127, sv.ny * kInv127, sv.nz * kInv127);
        v.texCoord = Vec2(sv.u * kInv65535, sv.v * kInv65535);
        v.tangent = Vec4(sv.tx * kInv127, sv.ty * kInv127, sv.tz * kInv127, 1.0f);
        v.color = Vec4(sv.r * kInv255, sv.g * kInv255, sv.b * kInv255, sv.a * kInv255);
        v.joints = UVec4(sv.sun, sv.blk, sv.tintType, 0u);
        dst.vertices.push_back(v);
    }
    for (std::uint32_t idx : srcIndices) {
        dst.indices.push_back(base + idx);
    }
}

inline void AppendMeshSlice(
    MeshData& dst,
    const std::vector<Vec3>& srcVerts,
    const std::vector<std::uint32_t>& srcIndices
) {
    if (srcIndices.empty()) return;
    const std::uint32_t base = static_cast<std::uint32_t>(dst.vertices.size());
    dst.vertices.reserve(dst.vertices.size() + srcVerts.size());
    for (const auto& p : srcVerts) {
        Vertex v;
        v.position = p;
        dst.vertices.push_back(v);
    }
    for (std::uint32_t idx : srcIndices) {
        dst.indices.push_back(base + idx);
    }
}

} // namespace

VoxelWorld::VoxelWorld() {
    m_cacheEpoch = NextGlobalCacheEpoch();
    m_activeDim = &m_dimensions[m_currentDimension];
    RegisterDefaultBlocks();
}

VoxelWorld::DimensionState& VoxelWorld::CurrentDim() noexcept {
    if (!m_activeDim) {
        m_activeDim = &m_dimensions[m_currentDimension];
    }
    return *m_activeDim;
}

const VoxelWorld::DimensionState& VoxelWorld::CurrentDim() const noexcept {
    if (m_activeDim) return *m_activeDim;
    static const DimensionState kEmptyDim;
    auto it = m_dimensions.find(m_currentDimension);
    return (it != m_dimensions.end()) ? it->second : kEmptyDim;
}

std::size_t VoxelWorld::GetChunkCount() const noexcept {
    return m_activeDim ? m_activeDim->chunks.size() : 0u;
}

void VoxelWorld::RegisterDefaultBlocks() {
    m_registry.clear();
    m_fastDefs.fill(nullptr);
    // 面序：+X, -X, +Y, -Y, +Z, -Z
    BlockDef air{"Air", false, false, false, false, 0, 0.0f, {0,0,0,0,0,0}};
    air.lightOpacity = 0;
    RegisterBlock(0, std::move(air));

    RegisterBlock(1, BlockDef{"Grass", true, true, false, false, 0, 0.6f, {1, 1, 0, 2, 1, 1}});
    RegisterBlock(2, BlockDef{"Dirt", true, true, false, false, 0, 0.5f, {2, 2, 2, 2, 2, 2}});
    RegisterBlock(3, BlockDef{"Stone", true, true, false, false, 0, 1.5f, {3, 3, 3, 3, 3, 3}});
    RegisterBlock(4, BlockDef{"Cobblestone", true, true, false, false, 0, 2.0f, {4, 4, 4, 4, 4, 4}});
    RegisterBlock(5, BlockDef{"OakWood", true, true, false, false, 0, 2.0f, {6, 6, 5, 5, 6, 6}});

    BlockDef leaves{"OakLeaves", true, false, false, true, 0, 0.2f, {7, 7, 7, 7, 7, 7}};
    leaves.lightOpacity = 1;
    leaves.tintByBiome = true;
    RegisterBlock(6, std::move(leaves));

    RegisterBlock(7, BlockDef{"Sand", true, true, false, false, 0, 0.5f, {8, 8, 8, 8, 8, 8}});

    BlockDef water{"Water", false, false, true, false, 0, 100.0f, {9, 9, 9, 9, 9, 9}, Vec4(0.32f, 0.64f, 0.96f, 0.72f)};
    water.lightOpacity = 2;
    water.isFluid = true;
    water.fluidViscosity = 1;
    RegisterBlock(8, std::move(water));

    BlockDef glass{"Glass", true, false, false, true, 0, 0.3f, {10, 10, 10, 10, 10, 10}};
    glass.lightOpacity = 0;
    RegisterBlock(9, std::move(glass));

    RegisterBlock(10, BlockDef{"CoalOre", true, true, false, false, 0, 3.0f, {11, 11, 11, 11, 11, 11}});
    RegisterBlock(11, BlockDef{"IronOre", true, true, false, false, 0, 3.0f, {12, 12, 12, 12, 12, 12}});
    RegisterBlock(12, BlockDef{"Glowstone", true, true, false, false, 15, 0.3f, {13, 13, 13, 13, 13, 13}});

    // MC 1.14.4 常用扩展建筑/红石/植物/流体方块注册
    BlockDef lava{"Lava", false, false, true, false, 15, 100.0f, {13, 13, 13, 13, 13, 13}, Vec4(1.0f, 0.42f, 0.10f, 0.92f)};
    lava.lightOpacity = 1;
    lava.isFluid = true;
    lava.fluidViscosity = 2;
    RegisterBlock(13, std::move(lava));

    RegisterBlock(14, BlockDef{"Obsidian", true, true, false, false, 0, 50.0f, {11, 11, 11, 11, 11, 11}, Vec4(0.28f, 0.22f, 0.38f, 1.0f)});
    RegisterBlock(15, BlockDef{"OakPlanks", true, true, false, false, 0, 2.0f, {5, 5, 5, 5, 5, 5}});

    BlockDef slab{"OakSlab", true, false, false, false, 0, 2.0f, {5, 5, 5, 5, 5, 5}};
    slab.shape = BlockShape::Slab;
    slab.lightOpacity = 0;
    RegisterBlock(16, std::move(slab));

    BlockDef stair{"OakStairs", true, false, false, false, 0, 2.0f, {5, 5, 5, 5, 5, 5}};
    stair.shape = BlockShape::Stair;
    stair.lightOpacity = 0;
    RegisterBlock(17, std::move(stair));

    BlockDef torch{"Torch", false, false, false, true, 14, 0.0f, {13, 13, 13, 6, 13, 13}};
    torch.shape = BlockShape::Torch;
    torch.lightOpacity = 0;
    RegisterBlock(18, std::move(torch));

    BlockDef grassPlant{"TallGrass", false, false, false, true, 0, 0.0f, {7, 7, 7, 7, 7, 7}};
    grassPlant.shape = BlockShape::CrossPlant;
    grassPlant.lightOpacity = 0;
    grassPlant.tintByBiome = true;
    RegisterBlock(19, std::move(grassPlant));

    BlockDef fence{"OakFence", true, false, false, false, 0, 2.0f, {5, 5, 5, 5, 5, 5}};
    fence.shape = BlockShape::FencePost;
    fence.lightOpacity = 0;
    RegisterBlock(20, std::move(fence));

    BlockDef rsWire{"RedstoneWire", false, false, false, true, 0, 0.0f, {14, 14, 14, 14, 14, 14}};
    rsWire.shape = BlockShape::FlatLayer;
    rsWire.lightOpacity = 0;
    rsWire.isRedstoneWire = true;
    RegisterBlock(21, std::move(rsWire));

    BlockDef rsTorch{"RedstoneTorch", false, false, false, true, 7, 0.0f, {14, 14, 14, 6, 14, 14}};
    rsTorch.shape = BlockShape::Torch;
    rsTorch.lightOpacity = 0;
    rsTorch.isRedstonePowerSource = true;
    RegisterBlock(22, std::move(rsTorch));

    BlockDef rsRep{"RedstoneRepeater", true, false, false, true, 0, 0.0f, {15, 15, 14, 3, 15, 15}};
    rsRep.shape = BlockShape::FlatLayer;
    rsRep.lightOpacity = 0;
    rsRep.isRedstoneRepeater = true;
    RegisterBlock(23, std::move(rsRep));

    BlockDef snow{"SnowLayer", true, false, false, false, 0, 0.1f, {15, 15, 15, 15, 15, 15}, Vec4(0.96f, 0.98f, 1.0f, 1.0f)};
    snow.shape = BlockShape::FlatLayer;
    snow.lightOpacity = 0;
    RegisterBlock(24, std::move(snow));
}

BlockId VoxelWorld::RegisterBlock(BlockId id, BlockDef def) {
    m_registry[id] = std::move(def);
    if (id < m_fastDefs.size()) {
        m_fastDefs[id] = &m_registry[id];
    }
    return id;
}

const BlockDef* VoxelWorld::GetBlockDef(BlockId id) const noexcept {
    if (id < m_fastDefs.size()) return m_fastDefs[id];
    if (auto it = m_registry.find(id); it != m_registry.end()) {
        return &it->second;
    }
    return nullptr;
}

void VoxelWorld::ConfigureAtlas(const std::string& textureKey, int cols, int rows) {
    if (m_atlasTextureKey != textureKey) {
        m_defaultAtlasBuilt = false;
    }
    m_atlasTextureKey = textureKey;
    m_atlasCols = std::max(1, cols);
    m_atlasRows = std::max(1, rows);
    for (auto& kv : CurrentDim().chunks) {
        kv.second->MarkAllSectionsDirty();
    }
}

void VoxelWorld::SetAtlasPbr(const std::string& normalTextureKey, float roughness, float normalScale) {
    m_atlasNormalKey = normalTextureKey;
    m_atlasRoughness = std::clamp(roughness, 0.05f, 1.0f);
    m_atlasNormalScale = std::max(0.0f, normalScale);
    for (auto& kv : CurrentDim().chunks) {
        kv.second->meshDirty = true;
    }
}

void VoxelWorld::SetRealisticWater(bool enabled) {
    if (m_realisticWater == enabled) return;
    m_realisticWater = enabled;
    for (auto& kv : CurrentDim().chunks) {
        kv.second->meshDirty = true;
    }
}

void VoxelWorld::SetFoliageTints(const Vec3& grassTint, const Vec3& leavesTint) {
    m_grassTint = grassTint;
    m_leavesTint = leavesTint;
}

void VoxelWorld::BuildDefaultAtlas(AssetManager& assets, SceneRenderer* renderer) {
    constexpr int kTileSize = 16;
    constexpr int kCols = 4;
    constexpr int kRows = 4;
    if (m_defaultAtlasBuilt && m_atlasTextureKey == "voxel://default_atlas" && assets.GetTexture(m_atlasTextureKey) != nullptr) {
        return;
    }

    ImageDataRGBA8 img;
    img.width = kTileSize * kCols;
    img.height = kTileSize * kRows;
    img.srgb = true;
    img.pixels.resize(static_cast<std::size_t>(img.width) * img.height * 4, 255);

    auto paintTile = [&](int tileIdx, auto pixelFn) {
        const int tx = tileIdx % kCols;
        const int ty = tileIdx / kCols;
        for (int y = 0; y < kTileSize; ++y) {
            for (int x = 0; x < kTileSize; ++x) {
                const int px = tx * kTileSize + x;
                const int py = ty * kTileSize + y;
                const std::uint32_t h = (static_cast<std::uint32_t>(px * 73856093u) ^ static_cast<std::uint32_t>(py * 19349663u));
                const float jitter = (static_cast<float>(h & 15u) / 15.0f - 0.5f) * 24.0f;
                Vec4 rgba = pixelFn(x, y, jitter);
                const std::size_t idx = (static_cast<std::size_t>(py) * img.width + px) * 4;
                img.pixels[idx + 0] = static_cast<std::uint8_t>(std::clamp(rgba.r, 0.0f, 255.0f));
                img.pixels[idx + 1] = static_cast<std::uint8_t>(std::clamp(rgba.g, 0.0f, 255.0f));
                img.pixels[idx + 2] = static_cast<std::uint8_t>(std::clamp(rgba.b, 0.0f, 255.0f));
                img.pixels[idx + 3] = static_cast<std::uint8_t>(std::clamp(rgba.a, 0.0f, 255.0f));
            }
        }
    };

    paintTile(0, [](int, int, float j) { return Vec4(92 + j, 158 + j, 62 + j * 0.6f, 255); });
    paintTile(1, [](int, int y, float j) {
        if (y < 4) return Vec4(92 + j, 158 + j, 62 + j * 0.6f, 255);
        return Vec4(122 + j, 85 + j * 0.7f, 56 + j * 0.5f, 255);
    });
    paintTile(2, [](int, int, float j) { return Vec4(122 + j, 85 + j * 0.7f, 56 + j * 0.5f, 255); });
    paintTile(3, [](int, int, float j) { return Vec4(132 + j, 134 + j, 136 + j, 255); });
    paintTile(4, [](int x, int y, float j) {
        const bool seam = (y % 8 == 0) || ((x + (y / 8) * 4) % 8 == 0);
        const float mul = seam ? 0.68f : 1.0f;
        return Vec4((125 + j) * mul, (125 + j) * mul, (128 + j) * mul, 255);
    });
    paintTile(5, [](int x, int y, float j) {
        const int r = std::max(std::abs(x - 7), std::abs(y - 7));
        return (r % 2 == 0) ? Vec4(180 + j * 0.5f, 144 + j * 0.5f, 92 + j * 0.4f, 255)
                            : Vec4(142 + j * 0.5f, 108 + j * 0.5f, 68 + j * 0.4f, 255);
    });
    paintTile(6, [](int x, int, float j) {
        const float stripe = (x % 3 == 0) ? -14.0f : 6.0f;
        return Vec4(104 + j + stripe, 78 + j + stripe * 0.8f, 48 + j * 0.5f, 255);
    });
    paintTile(7, [](int x, int y, float j) {
        const bool gap = ((x + y * 3) % 7 == 0);
        return gap ? Vec4(44, 88, 34, 255) : Vec4(68 + j, 132 + j, 52 + j * 0.6f, 255);
    });
    paintTile(8, [](int, int, float j) { return Vec4(219 + j * 0.7f, 206 + j * 0.7f, 152 + j * 0.6f, 255); });
    paintTile(9, [](int x, int y, float j) {
        const float wave = ((x + y) % 5 == 0) ? 18.0f : 0.0f;
        return Vec4(58 + j * 0.4f + wave, 128 + j * 0.4f + wave, 224 + j * 0.4f, 192);
    });
    paintTile(10, [](int x, int y, float) {
        const bool edge = (x == 0 || y == 0 || x == 15 || y == 15 || (x + y == 10));
        return edge ? Vec4(220, 240, 248, 240) : Vec4(180, 220, 235, 110);
    });
    paintTile(11, [](int x, int y, float j) {
        const bool ore = (x >= 4 && x <= 11 && y >= 4 && y <= 11 && ((x * 3 + y) % 4 == 0));
        return ore ? Vec4(36, 36, 40, 255) : Vec4(130 + j, 132 + j, 135 + j, 255);
    });
    paintTile(12, [](int x, int y, float j) {
        const bool ore = (x >= 3 && x <= 12 && y >= 3 && y <= 12 && ((x * 5 + y * 2) % 5 == 0));
        return ore ? Vec4(208, 174, 144, 255) : Vec4(130 + j, 132 + j, 135 + j, 255);
    });
    paintTile(13, [](int x, int y, float j) {
        const int d = std::abs(x - 7) + std::abs(y - 7);
        const float glow = (d < 6) ? 250.0f : 210.0f;
        return Vec4(glow, std::min(255.0f, glow - 22.0f + j * 0.4f), 118 + j, 255);
    });
    paintTile(14, [](int, int, float j) { return Vec4(178 + j, 92 + j, 74 + j, 255); });
    paintTile(15, [](int x, int y, float) {
        return ((x == 0 || y == 0)) ? Vec4(80, 80, 80, 255) : Vec4(220, 220, 220, 255);
    });

    m_atlasTextureKey = "voxel://default_atlas";
    m_atlasCols = kCols;
    m_atlasRows = kRows;
    assets.RegisterTexture(m_atlasTextureKey, std::move(img));
    if (renderer) {
        renderer->InvalidateTexture(m_atlasTextureKey);
    }
    m_defaultAtlasBuilt = true;
}

IVec2 VoxelWorld::WorldToChunk(int wx, int wz) noexcept {
    return IVec2(kFloorDiv(wx, VoxelChunk::kSizeX), kFloorDiv(wz, VoxelChunk::kSizeZ));
}

std::uint64_t VoxelWorld::PackChunkKey(int cx, int cz) noexcept {
    const std::uint64_t ux = static_cast<std::uint32_t>(cx);
    const std::uint64_t uz = static_cast<std::uint32_t>(cz);
    return (ux << 32) | uz;
}

namespace {
struct ThreadChunkSlot {
    std::uint64_t epoch = 0;
    int dimension = 0;
    int cx = 0;
    int cz = 0;
    VoxelChunk* ptr = nullptr;
};
inline std::array<ThreadChunkSlot, 64>& GetThreadChunkCache() noexcept {
    thread_local std::array<ThreadChunkSlot, 64> cache{};
    return cache;
}
inline std::size_t ThreadSlotIdx(int cx, int cz) noexcept {
    return (static_cast<std::size_t>(cx) & 7u) | ((static_cast<std::size_t>(cz) & 7u) << 3);
}
} // namespace

void VoxelWorld::DestroyChunkEntities(VoxelChunk& ch, World* ecsWorld) {
    if (m_cleanupAssets || m_cleanupRenderer) {
        const std::string tagBase = std::to_string(m_currentDimension) + "_" + std::to_string(ch.cx) + "_" + std::to_string(ch.cz);
        const std::string prefix = "voxel_chunk://" + tagBase;
        for (const char* suffix : {"_opaque", "_cutout", "_liquid", "_emissive", "_collision"}) {
            const std::string key = prefix + suffix;
            if (m_cleanupAssets) m_cleanupAssets->UnregisterMesh(key);
            if (m_cleanupRenderer) m_cleanupRenderer->InvalidateMesh(key);
        }
    }
    if (!ecsWorld) return;
    if (!ch.opaqueEntity.IsNull() && ecsWorld->IsAlive(ch.opaqueEntity)) ecsWorld->DestroyEntity(ch.opaqueEntity);
    if (!ch.cutoutEntity.IsNull() && ecsWorld->IsAlive(ch.cutoutEntity)) ecsWorld->DestroyEntity(ch.cutoutEntity);
    if (!ch.liquidEntity.IsNull() && ecsWorld->IsAlive(ch.liquidEntity)) ecsWorld->DestroyEntity(ch.liquidEntity);
    if (!ch.emissiveEntity.IsNull() && ecsWorld->IsAlive(ch.emissiveEntity)) ecsWorld->DestroyEntity(ch.emissiveEntity);
    ch.opaqueEntity = Entity::Null();
    ch.cutoutEntity = Entity::Null();
    ch.liquidEntity = Entity::Null();
    ch.emissiveEntity = Entity::Null();
}

void VoxelWorld::MarkChunkRingDirty(int cx, int cz) noexcept {
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (VoxelChunk* nch = GetChunk(cx + dx, cz + dz)) {
                nch->MarkAllSectionsDirty();
            }
        }
    }
}

void VoxelWorld::SetDimension(int dimensionId, World* ecsWorld) {
    if (m_currentDimension == dimensionId) return;
    CancelAndDrainAsyncChunks();
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    if (ecsWorld && m_activeDim) {
        for (auto& kv : m_activeDim->chunks) {
            DestroyChunkEntities(*kv.second, ecsWorld);
        }
    }
    m_currentDimension = dimensionId;
    m_activeDim = &m_dimensions[m_currentDimension];
    {
        std::lock_guard<std::mutex> alock(m_asyncMutex);
        m_readyAsyncKeys.clear();
    }
    m_cacheEpoch = NextGlobalCacheEpoch();
    m_hasSyncedPhysicsCollision = false;
    for (auto& kv : m_activeDim->chunks) {
        kv.second->MarkAllSectionsDirty();
    }
}

void VoxelWorld::ClearCurrentDimUnlocked(World* ecsWorld) {
    auto& dim = CurrentDim();
    for (auto& kv : dim.chunks) {
        DestroyChunkEntities(*kv.second, ecsWorld);
    }
    dim.chunks.clear();
    dim.scheduledTicks.clear();
    {
        std::lock_guard<std::mutex> alock(m_asyncMutex);
        m_readyAsyncKeys.clear();
    }
    m_cacheEpoch = NextGlobalCacheEpoch();
    m_bulkTouchedChunks.clear();
    m_hasSyncedPhysicsCollision = false;
}

void VoxelWorld::Clear(World* ecsWorld) {
    CancelAndDrainAsyncChunks();
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    ClearCurrentDimUnlocked(ecsWorld);
}

void VoxelWorld::ClearAllDimensions(World* ecsWorld) {
    FlushPersistence();
    CancelAndDrainAsyncChunks();
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    const int saved = m_currentDimension;
    for (auto& kv : m_dimensions) {
        m_currentDimension = kv.first;
        m_activeDim = &kv.second;
        ClearCurrentDimUnlocked(ecsWorld);
    }
    m_dimensions.clear();
    m_currentDimension = saved;
    m_activeDim = &m_dimensions[m_currentDimension];
    m_cacheEpoch = NextGlobalCacheEpoch();
    m_currentTick = 0;
    m_bulkEditDepth = 0;
    m_hasSyncedPhysicsCollision = false;
}

VoxelChunk* VoxelWorld::GetChunk(int cx, int cz) {
    auto& dim = CurrentDim();
    auto& slot = GetThreadChunkCache()[ThreadSlotIdx(cx, cz)];
    const std::uint64_t epoch = m_cacheEpoch.load(std::memory_order_acquire);
    if (slot.epoch == epoch && slot.dimension == m_currentDimension && slot.cx == cx && slot.cz == cz) {
        return slot.ptr;
    }
    auto it = dim.chunks.find(PackChunkKey(cx, cz));
    VoxelChunk* res = (it != dim.chunks.end()) ? it->second.get() : nullptr;
    if (res) {
        slot = {epoch, m_currentDimension, cx, cz, res};
    }
    return res;
}

const VoxelChunk* VoxelWorld::GetChunk(int cx, int cz) const {
    const auto& dim = CurrentDim();
    auto& slot = GetThreadChunkCache()[ThreadSlotIdx(cx, cz)];
    const std::uint64_t epoch = m_cacheEpoch.load(std::memory_order_acquire);
    if (slot.epoch == epoch && slot.dimension == m_currentDimension && slot.cx == cx && slot.cz == cz) {
        return slot.ptr;
    }
    auto it = dim.chunks.find(PackChunkKey(cx, cz));
    VoxelChunk* res = (it != dim.chunks.end()) ? it->second.get() : nullptr;
    if (res) {
        slot = {epoch, m_currentDimension, cx, cz, res};
    }
    return res;
}

VoxelChunk& VoxelWorld::GetOrCreateChunkUnlocked(int cx, int cz) {
    auto& dim = CurrentDim();
    const std::uint64_t key = PackChunkKey(cx, cz);
    auto& ptr = dim.chunks[key];
    if (!ptr) {
        ptr = std::make_unique<VoxelChunk>();
        ptr->cx = cx;
        ptr->cz = cz;
        ptr->MarkAllSectionsDirty();
        GetThreadChunkCache()[ThreadSlotIdx(cx, cz)] = {
            m_cacheEpoch.load(std::memory_order_acquire), m_currentDimension, cx, cz, ptr.get()
        };
        for (int dz = -1; dz <= 1; ++dz) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dz == 0) continue;
                if (VoxelChunk* nbr = GetChunk(cx + dx, cz + dz)) {
                    nbr->MarkAllSectionsDirty();
                }
            }
        }
    }
    return *ptr;
}

VoxelChunk& VoxelWorld::GetOrCreateChunk(int cx, int cz) {
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    return GetOrCreateChunkUnlocked(cx, cz);
}

BlockId VoxelWorld::GetBlock(int wx, int wy, int wz) const {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return kBlockAir;
    const IVec2 cc = WorldToChunk(wx, wz);
    const VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch) return kBlockAir;
    return ch->GetBlock(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ));
}

std::uint16_t VoxelWorld::GetBlockMeta(int wx, int wy, int wz) const {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return 0;
    const IVec2 cc = WorldToChunk(wx, wz);
    const VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch) return 0;
    return ch->GetMeta(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ));
}

bool VoxelWorld::SetBlockMeta(int wx, int wy, int wz, std::uint16_t meta) {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return false;
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    const IVec2 cc = WorldToChunk(wx, wz);
    VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch) return false;
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);
    if (ch->GetMeta(lx, wy, lz) == meta) return false;
    ch->SetMeta(lx, wy, lz, meta);
    ch->MarkSectionDirty(wy);
    ch->modifiedByUser = true;
    MarkChunkAndNeighborsDirty(wx, wz, true);
    return true;
}

void VoxelWorld::SetBiome(int wx, int wz, std::uint8_t biomeId) {
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    const IVec2 cc = WorldToChunk(wx, wz);
    VoxelChunk& ch = GetOrCreateChunkUnlocked(cc.x, cc.y);
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);
    ch.biomes[VoxelChunk::ColumnIndex(lx, lz)] = biomeId;
    ch.modifiedByUser = true;
    ch.meshDirty = true;
}

std::uint8_t VoxelWorld::GetBiome(int wx, int wz) const {
    const IVec2 cc = WorldToChunk(wx, wz);
    const VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch) return 0;
    return ch->biomes[VoxelChunk::ColumnIndex(kFloorMod(wx, VoxelChunk::kSizeX), kFloorMod(wz, VoxelChunk::kSizeZ))];
}

void VoxelWorld::SetBlockEntityData(int wx, int wy, int wz, const std::string& json) {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return;
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    const IVec2 cc = WorldToChunk(wx, wz);
    VoxelChunk& ch = GetOrCreateChunkUnlocked(cc.x, cc.y);
    const std::uint32_t idx = static_cast<std::uint32_t>(
        VoxelChunk::Index(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ))
    );
    if (json.empty()) {
        if (ch.blockEntities) ch.blockEntities->erase(idx);
    } else {
        if (!ch.blockEntities) {
            ch.blockEntities = std::make_unique<std::unordered_map<std::uint32_t, std::string>>();
        }
        (*ch.blockEntities)[idx] = json;
    }
    ch.modifiedByUser = true;
}

std::string VoxelWorld::GetBlockEntityData(int wx, int wy, int wz) const {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return {};
    const IVec2 cc = WorldToChunk(wx, wz);
    const VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch || !ch->blockEntities) return {};
    const std::uint32_t idx = static_cast<std::uint32_t>(
        VoxelChunk::Index(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ))
    );
    return ch->FindBlockEntityData(idx);
}

void VoxelWorld::RemoveBlockEntityData(int wx, int wy, int wz) {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return;
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    const IVec2 cc = WorldToChunk(wx, wz);
    if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
        if (!ch->blockEntities) return;
        const std::uint32_t idx = static_cast<std::uint32_t>(
            VoxelChunk::Index(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ))
        );
        if (ch->blockEntities->erase(idx) > 0) {
            ch->modifiedByUser = true;
        }
    }
}

std::uint8_t VoxelWorld::GetSunLight(int wx, int wy, int wz) const {
    if (wy < 0) return 0;
    if (wy >= VoxelChunk::kSizeY) return 15;
    const IVec2 cc = WorldToChunk(wx, wz);
    const VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch) return 15;
    return ch->GetSunLight(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ));
}

std::uint8_t VoxelWorld::GetBlockLight(int wx, int wy, int wz) const {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return 0;
    const IVec2 cc = WorldToChunk(wx, wz);
    const VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch) return 0;
    return ch->GetBlockLight(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ));
}

void VoxelWorld::SetSkyLightMultiplier(float mult01) {
    m_skyLightMultiplier = std::clamp(mult01, 0.05f, 1.0f);
}

void VoxelWorld::SetSunLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return;
    const IVec2 cc = WorldToChunk(wx, wz);
    if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
        ch->SetSunLight(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ), v);
        ch->MarkSectionDirty(wy);
        MarkChunkAndNeighborsDirty(wx, wz, false);
    }
}

void VoxelWorld::SetBlockLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return;
    const IVec2 cc = WorldToChunk(wx, wz);
    if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
        ch->SetBlockLight(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ), v);
        ch->MarkSectionDirty(wy);
        MarkChunkAndNeighborsDirty(wx, wz, false);
    }
}

bool VoxelWorld::IsSolidAt(int wx, int wy, int wz) const noexcept {
    const BlockDef* def = GetBlockDef(GetBlock(wx, wy, wz));
    return def && def->solid;
}

bool VoxelWorld::IsOpaqueAt(int wx, int wy, int wz) const noexcept {
    const BlockDef* def = GetBlockDef(GetBlock(wx, wy, wz));
    return def && def->opaque;
}

std::uint8_t VoxelWorld::GetLightOpacityAt(int wx, int wy, int wz) const noexcept {
    const BlockDef* def = GetBlockDef(GetBlock(wx, wy, wz));
    if (!def) return 0;
    if (def->opaque) return 15;
    return def->lightOpacity;
}

void VoxelWorld::MarkChunkAndNeighborsDirty(int wx, int wz, bool markCollision) noexcept {
    const IVec2 cc = WorldToChunk(wx, wz);
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);
    auto mark = [&](int cx, int cz) {
        if (VoxelChunk* ch = GetChunk(cx, cz)) {
            ch->MarkAllSectionsDirty();
            if (markCollision) ch->collisionDirty = true;
        }
    };
    if (VoxelChunk* selfCh = GetChunk(cc.x, cc.y)) {
        selfCh->meshDirty = true;
        if (markCollision) selfCh->collisionDirty = true;
    }
    const int dx = (lx == 0) ? -1 : ((lx == VoxelChunk::kSizeX - 1) ? 1 : 0);
    const int dz = (lz == 0) ? -1 : ((lz == VoxelChunk::kSizeZ - 1) ? 1 : 0);
    if (dx != 0) mark(cc.x + dx, cc.y);
    if (dz != 0) mark(cc.x, cc.y + dz);
    if (dx != 0 && dz != 0) mark(cc.x + dx, cc.y + dz);
}

void VoxelWorld::UpdateRedstoneIndex(VoxelChunk& ch, std::uint32_t localIdx, BlockId oldId, BlockId newId) {
    const bool wasRs = IsRedstoneTrackedBlock(GetBlockDef(oldId));
    const bool isRs = IsRedstoneTrackedBlock(GetBlockDef(newId));
    if (wasRs == isRs) return;
    if (isRs) {
        if (std::find(ch.redstoneCells.begin(), ch.redstoneCells.end(), localIdx) == ch.redstoneCells.end()) {
            ch.redstoneCells.push_back(localIdx);
        }
    } else {
        auto it = std::find(ch.redstoneCells.begin(), ch.redstoneCells.end(), localIdx);
        if (it != ch.redstoneCells.end()) {
            *it = ch.redstoneCells.back();
            ch.redstoneCells.pop_back();
        }
    }
}

void VoxelWorld::BeginBulkEdit() {
    ++m_bulkEditDepth;
}

void VoxelWorld::EndBulkEditUnlocked(bool relightAll) {
    if (m_bulkEditDepth <= 0) return;
    --m_bulkEditDepth;
    if (m_bulkEditDepth > 0 || m_bulkTouchedChunks.empty()) return;

    std::sort(m_bulkTouchedChunks.begin(), m_bulkTouchedChunks.end());
    m_bulkTouchedChunks.erase(
        std::unique(m_bulkTouchedChunks.begin(), m_bulkTouchedChunks.end()),
        m_bulkTouchedChunks.end()
    );

    std::vector<IVec2> coords;
    coords.reserve(m_bulkTouchedChunks.size() * 9u);
    std::unordered_set<std::uint64_t> seenKeys;
    seenKeys.reserve(m_bulkTouchedChunks.size() * 12u);
    for (std::uint64_t key : m_bulkTouchedChunks) {
        int cx = 0, cz = 0;
        UnpackChunkKey(key, cx, cz);
        if (relightAll) {
            for (int dz = -1; dz <= 1; ++dz) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const std::uint64_t nk = PackChunkKey(cx + dx, cz + dz);
                    if (seenKeys.insert(nk).second && GetChunk(cx + dx, cz + dz) != nullptr) {
                        coords.emplace_back(cx + dx, cz + dz);
                    }
                }
            }
        } else if (seenKeys.insert(key).second) {
            coords.emplace_back(cx, cz);
        }
    }
    m_bulkTouchedChunks.clear();

    if (relightAll) {
        RecomputeLightingForBatchUnlocked(coords);
        for (const IVec2& cc : coords) {
            if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
                ch->MarkAllSectionsDirty();
            }
        }
    } else {
        for (const IVec2& cc : coords) {
            if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
                ch->MarkAllSectionsDirty();
                MarkChunkRingDirty(cc.x, cc.y);
            }
        }
    }
}

void VoxelWorld::EndBulkEdit(bool relightAll) {
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    EndBulkEditUnlocked(relightAll);
}

bool VoxelWorld::FillColumn(int wx, int wz, int yMin, int yMax, BlockId id) {
    if (yMin > yMax) std::swap(yMin, yMax);
    yMin = std::max(0, yMin);
    yMax = std::min(VoxelChunk::kSizeY - 1, yMax);
    if (yMin > yMax) return false;

    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    const bool autoBulk = (m_bulkEditDepth == 0);
    if (autoBulk) BeginBulkEdit();

    bool anyChanged = false;
    const IVec2 cc = WorldToChunk(wx, wz);
    VoxelChunk& ch = GetOrCreateChunkUnlocked(cc.x, cc.y);
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);

    for (int y = yMin; y <= yMax; ++y) {
        const BlockId oldId = ch.GetBlock(lx, y, lz);
        const std::uint16_t oldMeta = ch.GetMeta(lx, y, lz);
        if (oldId == id && oldMeta == 0) continue;

        ch.SetBlock(lx, y, lz, id);
        ch.SetMeta(lx, y, lz, 0);
        ch.MarkSectionDirty(y);
        ch.modifiedByUser = true;
        if (oldId != id) {
            const std::uint32_t localIdx = static_cast<std::uint32_t>(VoxelChunk::Index(lx, y, lz));
            if (ch.blockEntities) ch.blockEntities->erase(localIdx);
            UpdateRedstoneIndex(ch, localIdx, oldId, id);
        }
        anyChanged = true;
    }

    if (anyChanged) {
        MarkChunkAndNeighborsDirty(wx, wz, true);
        m_bulkTouchedChunks.push_back(PackChunkKey(cc.x, cc.y));
    }

    if (autoBulk) EndBulkEditUnlocked(true);
    return anyChanged;
}

int VoxelWorld::GetTopSolidY(int wx, int wz) const {
    const IVec2 cc = WorldToChunk(wx, wz);
    const VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch) return -1;
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);
    for (int sec = VoxelChunk::kSectionCount - 1; sec >= 0; --sec) {
        const auto& s = ch->sections[static_cast<std::size_t>(sec)];
        if (!s || s->nonAirCount == 0) continue;
        for (int sly = 15; sly >= 0; --sly) {
            const BlockId id = s->blocks[VoxelSection::LocalIndex(lx, sly, lz)];
            if (id == kBlockAir) continue;
            const BlockDef* def = GetBlockDef(id);
            if (def && def->solid) {
                return sec * VoxelChunk::kSectionHeight + sly;
            }
        }
    }
    return -1;
}

bool VoxelWorld::SetBlock(int wx, int wy, int wz, BlockId id) {
    return SetBlockState(wx, wy, wz, id, 0);
}

bool VoxelWorld::SetBlockState(int wx, int wy, int wz, BlockId id, std::uint16_t meta) {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return false;
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    const IVec2 cc = WorldToChunk(wx, wz);
    VoxelChunk& ch = GetOrCreateChunkUnlocked(cc.x, cc.y);
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);
    const BlockId oldId = ch.GetBlock(lx, wy, lz);
    const std::uint16_t oldMeta = ch.GetMeta(lx, wy, lz);
    if (oldId == id && oldMeta == meta) return false;

    ch.SetBlock(lx, wy, lz, id);
    ch.SetMeta(lx, wy, lz, meta);
    ch.MarkSectionDirty(wy);
    ch.modifiedByUser = true;
    if (oldId != id) {
        const std::uint32_t idx = static_cast<std::uint32_t>(VoxelChunk::Index(lx, wy, lz));
        if (ch.blockEntities) ch.blockEntities->erase(idx);
        UpdateRedstoneIndex(ch, idx, oldId, id);
    }
    MarkChunkAndNeighborsDirty(wx, wz, true);
    if (m_bulkEditDepth > 0) {
        m_bulkTouchedChunks.push_back(PackChunkKey(cc.x, cc.y));
    } else if (oldId != id) {
        PropagateLightUpdateUnlocked(wx, wy, wz, oldId, id);
    }
    return true;
}

void VoxelWorld::PropagateLightUpdate(int wx, int wy, int wz, BlockId oldId, BlockId newId) {
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    PropagateLightUpdateUnlocked(wx, wy, wz, oldId, newId);
}

void VoxelWorld::PropagateLightUpdateUnlocked(int wx, int wy, int wz, BlockId oldId, BlockId newId) {
    const BlockDef* oldDef = GetBlockDef(oldId);
    const BlockDef* newDef = GetBlockDef(newId);
    const bool oldOpaque = oldDef && oldDef->opaque;
    const bool newOpaque = newDef && newDef->opaque;
    const std::uint8_t oldOpacity = oldDef ? (oldOpaque ? 15u : oldDef->lightOpacity) : 0u;
    const std::uint8_t newOpacity = newDef ? (newOpaque ? 15u : newDef->lightOpacity) : 0u;
    const std::uint8_t oldEmit = oldDef ? oldDef->lightEmission : 0u;
    const std::uint8_t newEmit = newDef ? newDef->lightEmission : 0u;

    // 光学属性完全相同（如泥土<->石头、非发光普通块互换）无需触发任何光照 BFS
    if (oldOpaque == newOpaque && oldOpacity == newOpacity && oldEmit == newEmit) {
        return;
    }

    auto& ls = GetLightScratch();
    auto& blkRmQ = ls.blkRmQ;
    auto& blkAddQ = ls.blkAddQ;
    auto& sunRmQ = ls.sunRmQ;
    auto& sunAddQ = ls.sunAddQ;
    blkRmQ.clear();
    blkAddQ.clear();
    sunRmQ.clear();
    sunAddQ.clear();

    // 1. 方块自发光（火把/荧光石/岩浆）双阶段扁平 BFS 移除与重播
    const std::uint8_t curBlockLight = GetBlockLight(wx, wy, wz);
    if (newOpaque || newOpacity > oldOpacity || oldEmit > newEmit) {
        if (curBlockLight > 0) {
            blkRmQ.push_back({wx, wy, wz, curBlockLight});
            SetBlockLightRaw(wx, wy, wz, 0);
        }
    }
    if (newEmit > 0) {
        SetBlockLightRaw(wx, wy, wz, newEmit);
        blkAddQ.push_back({wx, wy, wz});
    } else if (!newOpaque && (oldOpaque || newOpacity < oldOpacity)) {
        // 挖掉阻挡方块的空隙允许邻域既有火把/熔岩光直接扩散进来
        for (const auto& d : kDirs) {
            const int nx = wx + d[0];
            const int ny = wy + d[1];
            const int nz = wz + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            if (GetBlockLight(nx, ny, nz) > 1u) {
                blkAddQ.push_back({nx, ny, nz});
            }
        }
    }

    for (std::size_t head = 0; head < blkRmQ.size(); ++head) {
        const auto cur = blkRmQ[head];
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const std::uint8_t nVal = GetBlockLight(nx, ny, nz);
            if (nVal == 0) continue;
            const BlockDef* nd = GetBlockDef(GetBlock(nx, ny, nz));
            const std::uint8_t nEmit = nd ? nd->lightEmission : 0;
            if (nVal < cur.val) {
                if (nEmit > 0u) {
                    // 较弱自发光方块（如红石火把）被更强光源覆盖过：清退旧光晕并恢复自身基准发光再重播
                    SetBlockLightRaw(nx, ny, nz, nEmit);
                    blkRmQ.push_back({nx, ny, nz, nVal});
                    blkAddQ.push_back({nx, ny, nz});
                } else {
                    SetBlockLightRaw(nx, ny, nz, 0);
                    blkRmQ.push_back({nx, ny, nz, nVal});
                }
            } else if (nVal >= cur.val || nEmit > 0) {
                blkAddQ.push_back({nx, ny, nz});
            }
        }
    }

    for (std::size_t head = 0; head < blkAddQ.size(); ++head) {
        const auto cur = blkAddQ[head];
        const std::uint8_t curVal = GetBlockLight(cur.x, cur.y, cur.z);
        if (curVal <= 1) continue;
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const std::uint8_t op = GetLightOpacityAt(nx, ny, nz);
            if (op >= 15) continue;
            const std::uint8_t stepLoss = std::max<std::uint8_t>(1u, op);
            if (curVal <= stepLoss) continue;
            const std::uint8_t nv = static_cast<std::uint8_t>(curVal - stepLoss);
            if (GetBlockLight(nx, ny, nz) < nv) {
                SetBlockLightRaw(nx, ny, nz, nv);
                blkAddQ.push_back({nx, ny, nz});
            }
        }
    }

    // 2. 日光通道列传播 + BFS 移除与扩散（支持真实 lightOpacity）
    const std::uint8_t oldSun = GetSunLight(wx, wy, wz);
    const std::uint8_t aboveSun = (wy + 1 < VoxelChunk::kSizeY) ? GetSunLight(wx, wy + 1, wz) : 15;

    if (newOpaque || newOpacity > oldOpacity) {
        if (oldSun > 0) {
            sunRmQ.push_back({wx, wy, wz, oldSun});
            SetSunLightRaw(wx, wy, wz, 0);
            if (oldSun == 15) {
                for (int yy = wy - 1; yy >= 0; --yy) {
                    if (IsOpaqueAt(wx, yy, wz)) break;
                    const std::uint8_t colSun = GetSunLight(wx, yy, wz);
                    if (colSun == 0) break;
                    sunRmQ.push_back({wx, yy, wz, colSun});
                    SetSunLightRaw(wx, yy, wz, 0);
                }
            }
        }
    } else {
        if (aboveSun == 15 && newOpacity == 0) {
            for (int yy = wy; yy >= 0; --yy) {
                const std::uint8_t op = GetLightOpacityAt(wx, yy, wz);
                if (op >= 15) break;
                if (op == 0) {
                    SetSunLightRaw(wx, yy, wz, 15);
                    sunAddQ.push_back({wx, yy, wz});
                } else {
                    const std::uint8_t nv = static_cast<std::uint8_t>(15 - op);
                    if (GetSunLight(wx, yy, wz) < nv) {
                        SetSunLightRaw(wx, yy, wz, nv);
                        sunAddQ.push_back({wx, yy, wz});
                    }
                    break;
                }
            }
        } else {
            for (const auto& d : kDirs) {
                const int nx = wx + d[0];
                const int ny = wy + d[1];
                const int nz = wz + d[2];
                if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
                if (GetSunLight(nx, ny, nz) > 1) {
                    sunAddQ.push_back({nx, ny, nz});
                }
            }
        }
    }

    for (std::size_t head = 0; head < sunRmQ.size(); ++head) {
        const auto cur = sunRmQ[head];
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const IVec2 ncc = WorldToChunk(nx, nz);
            if (!GetChunk(ncc.x, ncc.y)) continue;
            const std::uint8_t nVal = GetSunLight(nx, ny, nz);
            if (nVal == 0) continue;
            if (nVal < cur.val || (d[1] == -1 && cur.val == 15 && nVal == 15)) {
                SetSunLightRaw(nx, ny, nz, 0);
                sunRmQ.push_back({nx, ny, nz, nVal});
            } else {
                sunAddQ.push_back({nx, ny, nz});
            }
        }
    }

    for (std::size_t head = 0; head < sunAddQ.size(); ++head) {
        const auto cur = sunAddQ[head];
        const std::uint8_t curVal = GetSunLight(cur.x, cur.y, cur.z);
        if (curVal <= 1) continue;
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const IVec2 ncc = WorldToChunk(nx, nz);
            if (!GetChunk(ncc.x, ncc.y)) continue;
            const std::uint8_t op = GetLightOpacityAt(nx, ny, nz);
            if (op >= 15) continue;
            std::uint8_t nextVal = 0;
            if (d[1] == -1 && curVal == 15) {
                nextVal = static_cast<std::uint8_t>(15 - op);
            } else {
                const std::uint8_t loss = std::max<std::uint8_t>(1u, op);
                nextVal = (curVal > loss) ? static_cast<std::uint8_t>(curVal - loss) : 0u;
            }
            if (nextVal > 0 && GetSunLight(nx, ny, nz) < nextVal) {
                SetSunLightRaw(nx, ny, nz, nextVal);
                sunAddQ.push_back({nx, ny, nz});
            }
        }
    }
}

void VoxelWorld::RecomputeLightingForChunk(int cx, int cz) {
    RecomputeLightingForBatch({IVec2(cx, cz)});
}

void VoxelWorld::RecomputeLightingForBatch(const std::vector<IVec2>& coords) {
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    RecomputeLightingForBatchUnlocked(coords);
}

void VoxelWorld::RecomputeLightingForBatchUnlocked(const std::vector<IVec2>& coords) {
    if (coords.empty()) return;

    std::vector<VoxelChunk*> targets;
    targets.reserve(coords.size());
    std::unordered_set<std::uint64_t> targetKeys;
    targetKeys.reserve(coords.size() * 2);

    for (const IVec2& cc : coords) {
        const std::uint64_t key = PackChunkKey(cc.x, cc.y);
        if (targetKeys.insert(key).second) {
            if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
                targets.push_back(ch);
            }
        }
    }
    if (targets.empty()) return;

    auto& ls = GetLightScratch();
    auto& sunQ = ls.sunAddQ;
    auto& blockQ = ls.blkAddQ;
    sunQ.clear();
    blockQ.clear();

    // 1. 清零目标区块光照（高空全空 Section 保持 0xF0 零分配）与垂直天光柱状扫描
    for (VoxelChunk* chPtr : targets) {
        VoxelChunk& ch = *chPtr;
        int maxSec = -1;
        for (int s = VoxelChunk::kSectionCount - 1; s >= 0; --s) {
            if (ch.GetSectionBlockCount(s) > 0) {
                maxSec = s;
                break;
            }
        }
        for (int s = 0; s < VoxelChunk::kSectionCount; ++s) {
            const std::uint8_t defLight = (s > maxSec) ? 0xF0u : 0x00u;
            ch.emptySectionLight[static_cast<std::size_t>(s)] = defLight;
            if (auto& secPtr = ch.sections[static_cast<std::size_t>(s)]) {
                secPtr->uniformLight = defLight;
                if (s > maxSec) {
                    secPtr->light.reset();
                } else if (secPtr->light) {
                    secPtr->light->fill(0);
                }
            }
        }

        const int topY = (maxSec >= 0) ? std::min(VoxelChunk::kSizeY - 1, (maxSec + 1) * VoxelChunk::kSectionHeight - 1) : 0;
        const int baseX = ch.cx * VoxelChunk::kSizeX;
        const int baseZ = ch.cz * VoxelChunk::kSizeZ;

        for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
            for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
                std::uint8_t sun = 15;
                for (int ly = topY; ly >= 0; --ly) {
                    const BlockId id = ch.GetBlock(lx, ly, lz);
                    if (id == kBlockAir) {
                        if (sun > 0) ch.SetSunLight(lx, ly, lz, sun);
                        continue;
                    }
                    const BlockDef* def = GetBlockDef(id);
                    const bool opaque = def && def->opaque;
                    if (def && def->lightEmission > 0) {
                        ch.SetBlockLight(lx, ly, lz, def->lightEmission);
                        blockQ.push_back({baseX + lx, ly, baseZ + lz});
                    }
                    if (opaque) {
                        sun = 0;
                    } else {
                        const std::uint8_t op = def ? def->lightOpacity : 0u;
                        if (op > 0) {
                            sun = (sun > op) ? static_cast<std::uint8_t>(sun - op) : 0u;
                        }
                        if (sun > 0) ch.SetSunLight(lx, ly, lz, sun);
                    }
                }
            }
        }
        ch.lightInitialized = true;
        ch.MarkAllSectionsDirty();
    }

    // 2. 收集暗区边界与跨区块邻接边界种子
    for (VoxelChunk* chPtr : targets) {
        VoxelChunk& ch = *chPtr;
        int selfTopSec = -1;
        for (int s = VoxelChunk::kSectionCount - 1; s >= 0; --s) {
            if (ch.GetSectionBlockCount(s) > 0) { selfTopSec = s; break; }
        }
        const VoxelChunk* nXm = GetChunk(ch.cx - 1, ch.cz);
        const VoxelChunk* nXp = GetChunk(ch.cx + 1, ch.cz);
        const VoxelChunk* nZm = GetChunk(ch.cx, ch.cz - 1);
        const VoxelChunk* nZp = GetChunk(ch.cx, ch.cz + 1);

        auto topSecOf = [](const VoxelChunk* c) noexcept -> int {
            if (!c) return -1;
            for (int s = VoxelChunk::kSectionCount - 1; s >= 0; --s) {
                if (c->GetSectionBlockCount(s) > 0) return s;
            }
            return -1;
        };
        const int maxAnySec = std::max({selfTopSec, topSecOf(nXm), topSecOf(nXp), topSecOf(nZm), topSecOf(nZp)});
        const int topY = (maxAnySec >= 0) ? std::min(VoxelChunk::kSizeY - 1, (maxAnySec + 1) * VoxelChunk::kSectionHeight - 1) : 0;
        const int baseX = ch.cx * VoxelChunk::kSizeX;
        const int baseZ = ch.cz * VoxelChunk::kSizeZ;

        for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
            for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
                for (int ly = topY; ly >= 0; --ly) {
                    const std::uint8_t sl = ch.GetSunLight(lx, ly, lz);
                    if (sl <= 1) continue;
                    auto needSeed = [&](int nlx, int nlz) -> bool {
                        if (nlx >= 0 && nlx < 16 && nlz >= 0 && nlz < 16) {
                            const BlockDef* nd = GetBlockDef(ch.GetBlock(nlx, ly, nlz));
                            return !(nd && nd->opaque) && ch.GetSunLight(nlx, ly, nlz) + 1 < sl;
                        }
                        if (nlx < 0) return nXm && nXm->GetSunLight(15, ly, nlz) + 1 < sl;
                        if (nlx >= 16) return nXp && nXp->GetSunLight(0, ly, nlz) + 1 < sl;
                        if (nlz < 0) return nZm && nZm->GetSunLight(nlx, ly, 15) + 1 < sl;
                        if (nlz >= 16) return nZp && nZp->GetSunLight(nlx, ly, 0) + 1 < sl;
                        return false;
                    };
                    if (needSeed(lx - 1, lz) || needSeed(lx + 1, lz) || needSeed(lx, lz - 1) || needSeed(lx, lz + 1)) {
                        sunQ.push_back({baseX + lx, ly, baseZ + lz});
                    }
                }
            }
        }

        auto seedNbrEdge = [&](const VoxelChunk* nbr, int ncx, int ncz, int edgeX, int edgeZ, bool varyZ) {
            if (!nbr || targetKeys.find(PackChunkKey(ncx, ncz)) != targetKeys.end()) return;
            for (int ly = 0; ly <= topY; ++ly) {
                for (int i = 0; i < 16; ++i) {
                    const int nlx = varyZ ? edgeX : i;
                    const int nlz = varyZ ? i : edgeZ;
                    const int wx = ncx * 16 + nlx;
                    const int wz = ncz * 16 + nlz;
                    if (nbr->GetSunLight(nlx, ly, nlz) > 1) sunQ.push_back({wx, ly, wz});
                    if (nbr->GetBlockLight(nlx, ly, nlz) > 1) blockQ.push_back({wx, ly, wz});
                }
            }
        };
        seedNbrEdge(nXm, ch.cx - 1, ch.cz, 15, 0, true);
        seedNbrEdge(nXp, ch.cx + 1, ch.cz, 0, 0, true);
        seedNbrEdge(nZm, ch.cx, ch.cz - 1, 0, 15, false);
        seedNbrEdge(nZp, ch.cx, ch.cz + 1, 0, 0, false);
    }

    // 3. 日光与方块光源扁平队列泛洪
    for (std::size_t head = 0; head < sunQ.size(); ++head) {
        const auto cur = sunQ[head];
        const std::uint8_t curVal = GetSunLight(cur.x, cur.y, cur.z);
        if (curVal <= 1) continue;
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const IVec2 ncc = WorldToChunk(nx, nz);
            VoxelChunk* nch = GetChunk(ncc.x, ncc.y);
            if (!nch) continue;
            const int nlx = kFloorMod(nx, 16), nlz = kFloorMod(nz, 16);
            const BlockDef* nd = GetBlockDef(nch->GetBlock(nlx, ny, nlz));
            const std::uint8_t op = nd ? (nd->opaque ? 15u : nd->lightOpacity) : 0u;
            if (op >= 15) continue;
            std::uint8_t nv = 0;
            if (d[1] == -1 && curVal == 15) {
                nv = static_cast<std::uint8_t>(15 - op);
            } else {
                const std::uint8_t loss = std::max<std::uint8_t>(1u, op);
                nv = (curVal > loss) ? static_cast<std::uint8_t>(curVal - loss) : 0u;
            }
            if (nv > 0 && nch->GetSunLight(nlx, ny, nlz) < nv) {
                nch->SetSunLight(nlx, ny, nlz, nv);
                nch->MarkSectionDirty(ny);
                sunQ.push_back({nx, ny, nz});
            }
        }
    }

    for (std::size_t head = 0; head < blockQ.size(); ++head) {
        const auto cur = blockQ[head];
        const std::uint8_t curVal = GetBlockLight(cur.x, cur.y, cur.z);
        if (curVal <= 1) continue;
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const IVec2 ncc = WorldToChunk(nx, nz);
            VoxelChunk* nch = GetChunk(ncc.x, ncc.y);
            if (!nch) continue;
            const int nlx = kFloorMod(nx, 16), nlz = kFloorMod(nz, 16);
            const BlockDef* nd = GetBlockDef(nch->GetBlock(nlx, ny, nlz));
            const std::uint8_t op = nd ? (nd->opaque ? 15u : nd->lightOpacity) : 0u;
            if (op >= 15) continue;
            const std::uint8_t loss = std::max<std::uint8_t>(1u, op);
            if (curVal <= loss) continue;
            const std::uint8_t nv = static_cast<std::uint8_t>(curVal - loss);
            if (nch->GetBlockLight(nlx, ny, nlz) < nv) {
                nch->SetBlockLight(nlx, ny, nlz, nv);
                nch->MarkSectionDirty(ny);
                blockQ.push_back({nx, ny, nz});
            }
        }
    }
}

void VoxelWorld::RecomputeAllLighting() {
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    std::vector<IVec2> allCoords;
    allCoords.reserve(CurrentDim().chunks.size());
    for (const auto& kv : CurrentDim().chunks) {
        allCoords.emplace_back(kv.second->cx, kv.second->cz);
    }
    RecomputeLightingForBatchUnlocked(allCoords);
}

void VoxelWorld::GenerateChunkTerrainInto(VoxelChunk& ch, std::uint32_t seed) const {
    GenerateChunkTerrainWithProfile(ch, seed, m_terrainProfile);
}

void VoxelWorld::GenerateChunkTerrainWithProfile(VoxelChunk& ch, std::uint32_t seed, const VoxelTerrainProfile& profile) {
    for (auto& s : ch.sections) s.reset();
    ch.emptySectionLight.fill(0xF0u);
    ch.redstoneCells.clear();
    if (ch.blockEntities) ch.blockEntities->clear();
    ch.collisionDirty = true;
    ch.lightInitialized = false;
    ch.modifiedByUser = false;

    if (profile.enabled) {
        const VoxelTerrainProfile& p = profile;
        const int baseX = ch.cx * VoxelChunk::kSizeX;
        const int baseZ = ch.cz * VoxelChunk::kSizeZ;
        std::array<int, 256> topYMap{};
        std::array<BlockId, 256> topIdMap{};

        auto clampI = [](int v, int lo, int hi) noexcept { return v < lo ? lo : (v > hi ? hi : v); };
        auto clampF = [](float v, float lo, float hi) noexcept { return v < lo ? lo : (v > hi ? hi : v); };
        auto smoothstepF = [&](float edge0, float edge1, float x) noexcept {
            const float t = clampF((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        };

        // 预评估 18×18 扩展高度与群系缓冲，O(1) 计算陡坡悬崖法线梯度，避免重复噪声采样
        constexpr int kPadW = 18;
        struct ColInfo {
            int h = 40;
            float ridge = 0.0f;
            bool inVolcano = false;
            float volDist = 999.0f;
            bool isGlacier = false;
            bool isOcean = false;
        };
        std::array<ColInfo, kPadW * kPadW> colGrid{};

        for (int pz = -1; pz <= VoxelChunk::kSizeZ; ++pz) {
            for (int px = -1; px <= VoxelChunk::kSizeX; ++px) {
                const int wx = baseX + px;
                const int wz = baseZ + pz;
                const float fwx = static_cast<float>(wx);
                const float fwz = static_cast<float>(wz);

                float cont = Noise::Fbm2D(fwx * 0.0052f, fwz * 0.0052f, 3, 2.0f, 0.5f, seed + 17u);
                const float macroTemp = Noise::Fbm2D(fwx * 0.0042f, fwz * 0.0042f, 2, 2.0f, 0.5f, seed + 313u);
                const float hills = Noise::Fbm2D(fwx * 0.022f, fwz * 0.022f, 4, 2.0f, 0.5f, 101u) * p.hillAmp;
                const float ridgeRaw = std::max(0.0f, Noise::Ridged3D(fwx * 0.015f, 0.5f, fwz * 0.015f, 4, 2.05f, 0.5f, 202u));
                const float ridgeSharp = std::pow(clampF(ridgeRaw, 0.0f, 1.0f), 1.45f);

                // 出生点周边视野构造：西侧开阔深海海湾、北侧巍峨雪山群峰，远距区块无缝过渡到纯大陆噪声
                const float dxSpawn = fwx - static_cast<float>(p.spawnClearX);
                const float dzSpawn = fwz - static_cast<float>(p.spawnClearZ);
                const float distSpawn = std::sqrt(dxSpawn * dxSpawn + dzSpawn * dzSpawn);
                const float farBlend = smoothstepF(52.0f, 96.0f, distSpawn);

                if (farBlend < 0.999f) {
                    const float nearW = 1.0f - farBlend;
                    const float bayMask = smoothstepF(-10.0f, -34.0f, fwx) * smoothstepF(-32.0f, 18.0f, fwz);
                    const float northMtnMask = smoothstepF(-12.0f, -36.0f, fwz);
                    const float meadowMask = 1.0f - smoothstepF(10.0f, 28.0f, distSpawn);
                    cont = cont * (0.45f + 0.55f * farBlend)
                         - bayMask * 0.42f * nearW
                         + northMtnMask * 0.38f * nearW
                         + meadowMask * 0.14f * nearW;
                }

                float hF = p.baseHeight + hills * 0.72f;
                bool isOcean = false;
                if (cont < -0.04f) {
                    // 深海盆地：水深可达 6~26 格（海底 y=10..30，海平面 y=36）
                    const float oceanDepth = smoothstepF(-0.04f, -0.45f, cont);
                    hF = static_cast<float>(p.seaLevel) - 2.0f - oceanDepth * 24.0f + hills * 0.25f;
                    isOcean = (cont < -0.08f);
                } else if (cont < 0.12f) {
                    // 沿海沙滩与缓坡平原
                    const float coastT = smoothstepF(-0.04f, 0.12f, cont);
                    hF = static_cast<float>(p.seaLevel) - 2.0f + coastT * 6.5f + hills * (0.35f + 0.40f * coastT);
                } else {
                    // 连绵高山与尖锐山脊（峰顶可达 y=75..136）
                    const float mtnMask = smoothstepF(0.12f, 0.44f, cont);
                    hF += mtnMask * (14.0f + ridgeSharp * p.ridgeAmp);
                }

                const float volDist = std::sqrt(static_cast<float>((wx - 13) * (wx - 13) + (wz + 1) * (wz + 1)));
                const bool inVolcano = (volDist < 5.8f);
                if (inVolcano) {
                    hF = static_cast<float>(p.seaLevel) - 2.0f + volDist * 0.55f;
                    isOcean = false;
                } else if (volDist < 8.4f) {
                    const float rimH = static_cast<float>(p.seaLevel + 7) - (volDist - 5.8f) * 1.4f;
                    hF = std::max(hF, rimH);
                }

                // 出生点草甸平滑融合，避免突兀断崖
                const float rSpawn = static_cast<float>(p.spawnClearRadius);
                if (distSpawn <= rSpawn + 4.5f) {
                    const float blendT = smoothstepF(rSpawn, rSpawn + 4.5f, distSpawn);
                    hF = static_cast<float>(p.spawnClearY) * (1.0f - blendT) + hF * blendT;
                }

                const bool isGlacier = (farBlend < 0.5f)
                    ? ((fwz < p.glacierStartZ) || (fwz < -12.0f && (fwx + Noise::Perlin2D(fwx * 0.15f, fwz * 0.15f, 7u) * 5.0f) > 4.0f))
                    : (macroTemp < -0.20f);

                ColInfo ci;
                ci.h = clampI(static_cast<int>(std::floor(hF)), 6, 150);
                ci.ridge = ridgeSharp;
                ci.inVolcano = inVolcano;
                ci.volDist = volDist;
                ci.isGlacier = isGlacier;
                ci.isOcean = isOcean && (ci.h < p.seaLevel - 2);
                colGrid[static_cast<std::size_t>((pz + 1) * kPadW + (px + 1))] = ci;
            }
        }

        auto colAt = [&](int px, int pz) -> const ColInfo& {
            return colGrid[static_cast<std::size_t>((pz + 1) * kPadW + (px + 1))];
        };

        for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
            for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
                const int wx = baseX + lx;
                const int wz = baseZ + lz;
                ch.SetBlock(lx, 0, lz, p.bedrock);

                const ColInfo& ci = colAt(lx, lz);
                const int h = ci.h;
                const float slopeX = static_cast<float>(std::abs(colAt(lx + 1, lz).h - colAt(lx - 1, lz).h)) * 0.5f;
                const float slopeZ = static_cast<float>(std::abs(colAt(lx, lz + 1).h - colAt(lx, lz - 1).h)) * 0.5f;
                const float slope = std::max(slopeX, slopeZ);

                const bool highSnowPeak = (h >= p.seaLevel + 34);
                ch.biomes[VoxelChunk::ColumnIndex(lx, lz)] =
                    ci.inVolcano ? 3u : ((ci.isGlacier || highSnowPeak) ? 2u : (ci.isOcean ? 1u : 0u));

                int colTopY = 0;
                BlockId colTopId = p.bedrock;
                const int stoneTop = std::min(h, h - 4);
                if (stoneTop >= 1) {
                    for (int y = 1; y <= stoneTop; ++y) {
                        const float ore = Noise::Perlin3D(static_cast<float>(wx) * 0.25f, static_cast<float>(y) * 0.25f, static_cast<float>(wz) * 0.25f, 505u);
                        ch.SetBlock(lx, y, lz, (ore > 0.44f) ? ((y < 32) ? p.ironOre : p.coalOre) : p.stone);
                    }
                    colTopY = stoneTop;
                    colTopId = p.stone;
                }

                const bool rockyCliff = (h >= p.seaLevel + 10 && slope >= 2.1f && !ci.inVolcano);
                const bool deepSeabed = (h <= p.seaLevel - 8);
                const bool sandyCoast = (!ci.inVolcano && !ci.isGlacier && !deepSeabed && h <= p.seaLevel + 2 && slope < 2.2f);

                for (int y = std::max(1, h - 3); y <= h; ++y) {
                    BlockId id = p.stone;
                    if (y == h) {
                        if (ci.inVolcano || ci.volDist < 7.2f) {
                            id = ((wx * 7 + wz * 3) % 5 == 0) ? p.obsidian : p.stone;
                        } else if (rockyCliff) {
                            id = (h >= p.seaLevel + 46 && ci.ridge > 0.48f) ? p.snowBlock : p.stone;
                        } else if (highSnowPeak || (ci.isGlacier && h > p.seaLevel)) {
                            if (h >= p.seaLevel + 46 && ci.ridge > 0.42f) id = p.blueIce;
                            else id = p.snowBlock;
                        } else if (deepSeabed) {
                            id = (Noise::Perlin2D(static_cast<float>(wx) * 0.06f, static_cast<float>(wz) * 0.06f, 611u) > 0.12f) ? p.sand : p.stone;
                        } else if (sandyCoast) {
                            id = p.sand;
                        } else {
                            id = p.grass;
                        }
                    } else {
                        if (rockyCliff || deepSeabed) id = p.stone;
                        else if (highSnowPeak || (ci.isGlacier && h > p.seaLevel)) id = (h >= p.seaLevel + 46) ? p.blueIce : p.snowBlock;
                        else if (sandyCoast) id = p.sand;
                        else if (!ci.inVolcano && ci.volDist >= 9.0f) id = p.dirt;
                    }
                    ch.SetBlock(lx, y, lz, id);
                    colTopY = y;
                    colTopId = id;
                }

                const int lavaLevel = p.seaLevel + 3;
                const int topLimit = ci.inVolcano ? std::max(h, lavaLevel) : std::max(h, p.seaLevel);
                if (topLimit > h) {
                    if (ci.inVolcano) {
                        for (int y = h + 1; y <= topLimit; ++y) ch.SetBlock(lx, y, lz, p.lava);
                        colTopY = topLimit;
                        colTopId = p.lava;
                    } else if (ci.isGlacier) {
                        for (int y = h + 1; y < p.seaLevel; ++y) ch.SetBlock(lx, y, lz, p.water);
                        ch.SetBlock(lx, p.seaLevel, lz, p.glacierIce);
                        colTopY = p.seaLevel;
                        colTopId = p.glacierIce;
                    } else {
                        for (int y = h + 1; y <= p.seaLevel; ++y) ch.SetBlock(lx, y, lz, p.water);
                        colTopY = p.seaLevel;
                        colTopId = p.water;
                    }
                }

                if (std::abs(wx - p.spawnClearX) <= p.spawnClearRadius && std::abs(wz - p.spawnClearZ) <= p.spawnClearRadius) {
                    for (int y = 1; y <= p.spawnClearY - 4; ++y) ch.SetBlock(lx, y, lz, p.stone);
                    for (int y = p.spawnClearY - 3; y <= p.spawnClearY - 1; ++y) ch.SetBlock(lx, y, lz, p.dirt);
                    ch.SetBlock(lx, p.spawnClearY, lz, p.grass);
                    for (int y = p.spawnClearY + 1; y <= p.spawnClearY + 16; ++y) ch.SetBlock(lx, y, lz, kBlockAir);
                    colTopY = p.spawnClearY;
                    colTopId = p.grass;
                }

                topYMap[static_cast<std::size_t>(lz * 16 + lx)] = colTopY;
                topIdMap[static_cast<std::size_t>(lz * 16 + lx)] = colTopId;
            }
        }

        // 植被装饰（树冠保留在区块内部 2 格安全边距内，避免跨区块截断）
        for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
            for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
                const int wx = baseX + lx;
                const int wz = baseZ + lz;
                if (std::abs(wx - p.spawnClearX) <= p.spawnClearRadius + 1 && std::abs(wz - p.spawnClearZ) <= p.spawnClearRadius + 1) continue;

                const int topY = topYMap[static_cast<std::size_t>(lz * 16 + lx)];
                const BlockId topId = topIdMap[static_cast<std::size_t>(lz * 16 + lx)];
                const float r = Noise::Cellular2D(static_cast<float>(wx) * 0.23f, static_cast<float>(wz) * 0.23f, 808u);
                const float rnd = std::abs(Noise::Perlin2D(static_cast<float>(wx) * 0.71f, static_cast<float>(wz) * 0.67f, 909u));
                const float forestNoise = Noise::Fbm2D(static_cast<float>(wx) * 0.018f, static_cast<float>(wz) * 0.018f, 2, 2.0f, 0.5f, 404u);
                const float slopeX = static_cast<float>(std::abs(colAt(lx + 1, lz).h - colAt(lx - 1, lz).h)) * 0.5f;
                const float slopeZ = static_cast<float>(std::abs(colAt(lx, lz + 1).h - colAt(lx, lz - 1).h)) * 0.5f;
                const float slope = std::max(slopeX, slopeZ);

                if (topId == p.grass) {
                    const bool alpineSpruceZone = (topY >= p.seaLevel + 16 && topY <= p.seaLevel + 34 && slope < 1.8f);
                    const float treeThresh = (forestNoise > 0.08f) ? 0.062f : 0.024f;
                    if (lx >= 2 && lx <= 13 && lz >= 2 && lz <= 13 && r < treeThresh && topY + 8 < VoxelChunk::kSizeY) {
                        if (alpineSpruceZone) {
                            for (int y = 1; y <= 6; ++y) ch.SetBlock(lx, topY + y, lz, p.oakLog);
                            for (int dy = 2; dy <= 7; ++dy) {
                                const int rad = (dy >= 6) ? 1 : ((dy >= 4) ? 2 : 1);
                                for (int dz = -rad; dz <= rad; ++dz) {
                                    for (int dx = -rad; dx <= rad; ++dx) {
                                        if (dx == 0 && dz == 0 && dy <= 6) continue;
                                        if (ch.GetBlock(lx + dx, topY + dy, lz + dz) == kBlockAir) {
                                            ch.SetBlock(lx + dx, topY + dy, lz + dz, p.spruceLeaves);
                                        }
                                    }
                                }
                            }
                        } else if (slope < 1.6f && topY < p.seaLevel + 24) {
                            for (int y = 1; y <= 4; ++y) ch.SetBlock(lx, topY + y, lz, p.oakLog);
                            for (int dy = 3; dy <= 5; ++dy) {
                                const int rad = (dy == 5) ? 1 : 2;
                                for (int dz = -rad; dz <= rad; ++dz) {
                                    for (int dx = -rad; dx <= rad; ++dx) {
                                        if (dx == 0 && dz == 0 && dy <= 4) continue;
                                        if (std::abs(dx) == 2 && std::abs(dz) == 2 && dy == 4) continue;
                                        if (ch.GetBlock(lx + dx, topY + dy, lz + dz) == kBlockAir) {
                                            ch.SetBlock(lx + dx, topY + dy, lz + dz, p.oakLeaves);
                                        }
                                    }
                                }
                            }
                        }
                    } else if (rnd > 0.56f && slope < 1.8f) {
                        ch.SetBlock(lx, topY + 1, lz, p.tallGrass);
                    } else if (rnd > 0.44f && ((wx * 13 + wz * 7) % 11 == 0) && slope < 1.8f) {
                        ch.SetBlock(lx, topY + 1, lz, p.redFlower);
                    } else if (rnd > 0.40f && ((wx * 5 + wz * 17) % 13 == 0) && slope < 1.8f) {
                        ch.SetBlock(lx, topY + 1, lz, p.yellowFlower);
                    }
                } else if (topId == p.snowBlock) {
                    if (lx >= 2 && lx <= 13 && lz >= 2 && lz <= 13 && r < 0.032f && topY < p.seaLevel + 40 && slope < 1.6f && topY + 8 < VoxelChunk::kSizeY) {
                        for (int y = 1; y <= 6; ++y) ch.SetBlock(lx, topY + y, lz, p.oakLog);
                        for (int dy = 2; dy <= 7; ++dy) {
                            const int rad = (dy >= 6) ? 1 : ((dy >= 4) ? 2 : 1);
                            for (int dz = -rad; dz <= rad; ++dz) {
                                for (int dx = -rad; dx <= rad; ++dx) {
                                    if (dx == 0 && dz == 0 && dy <= 6) continue;
                                    if (ch.GetBlock(lx + dx, topY + dy, lz + dz) == kBlockAir) {
                                        ch.SetBlock(lx + dx, topY + dy, lz + dz, p.spruceLeaves);
                                    }
                                }
                            }
                        }
                    } else if (rnd > 0.48f && slope < 1.8f && topY + 1 < VoxelChunk::kSizeY) {
                        ch.SetBlock(lx, topY + 1, lz, p.snowLayer);
                        ch.SetMeta(lx, topY + 1, lz, static_cast<std::uint16_t>(std::floor(rnd * 3.0f)));
                    }
                }
            }
        }

        if (ch.cx == 0 && ch.cz == 0) {
            const int ty = topYMap[10 * 16 + 2];
            const BlockId tid = topIdMap[10 * 16 + 2];
            if (tid != p.water && tid != p.lava && ty + 1 < VoxelChunk::kSizeY) {
                ch.SetBlock(2, ty + 1, 10, p.torch);
            }
        } else if (ch.cx == -1 && ch.cz == 0) {
            const int ty = topYMap[10 * 16 + 14];
            const BlockId tid = topIdMap[10 * 16 + 14];
            if (tid != p.water && tid != p.lava && ty + 1 < VoxelChunk::kSizeY) {
                ch.SetBlock(14, ty + 1, 10, p.torch);
            }
        }
        ch.MarkAllSectionsDirty();
        return;
    }

    const int baseX = ch.cx * VoxelChunk::kSizeX;
    const int baseZ = ch.cz * VoxelChunk::kSizeZ;
    constexpr int kSeaLevel = 34;

    // 1. 预计算 16×16 列高度并确定粗糙 3D 洞穴晶格上界
    std::array<int, 256> surfaceHeights{};
    int maxCaveY = 0;
    for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
        for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
            const int wx = baseX + lx;
            const int wz = baseZ + lz;
            const float cont = Noise::Fbm2D(static_cast<float>(wx) * 0.008f, static_cast<float>(wz) * 0.008f, 4, 2.0f, 0.5f, seed);
            const float detail = Noise::Fbm2D(static_cast<float>(wx) * 0.032f, static_cast<float>(wz) * 0.032f, 3, 2.0f, 0.5f, seed + 17u);
            const int sh = std::clamp(38 + static_cast<int>(cont * 20.0f + detail * 6.0f), 8, VoxelChunk::kSizeY - 24);
            surfaceHeights[static_cast<std::size_t>(lz * 16 + lx)] = sh;
            if (sh - 3 > maxCaveY) maxCaveY = sh - 3;
        }
    }

    // 2. 4×4×4 粗糙晶格评估 Fbm3D 洞穴（边界与相邻区块共享，(maxCaveY >> 2) + 2 保证 gy + 1 永不越界）
    const int nyGrid = (maxCaveY > 4) ? ((maxCaveY >> 2) + 2) : 2;
    std::vector<float> caveGrid(static_cast<std::size_t>(5 * nyGrid * 5), 0.0f);
    auto gridAt = [&](int gx, int gy, int gz) -> float& {
        return caveGrid[(static_cast<std::size_t>(gy) * 5u + static_cast<std::size_t>(gz)) * 5u + static_cast<std::size_t>(gx)];
    };
    if (maxCaveY > 4) {
        for (int gy = 0; gy < nyGrid; ++gy) {
            const float wyf = static_cast<float>(gy * 4) * 0.055f;
            for (int gz = 0; gz < 5; ++gz) {
                const float wzf = static_cast<float>(baseZ + gz * 4) * 0.045f;
                for (int gx = 0; gx < 5; ++gx) {
                    const float wxf = static_cast<float>(baseX + gx * 4) * 0.045f;
                    gridAt(gx, gy, gz) = Noise::Fbm3D(wxf, wyf, wzf, 3, 2.0f, 0.5f, seed + 99u);
                }
            }
        }
    }

    auto sampleCave = [&](int lx, int ly, int lz) -> float {
        const int gx = lx >> 2;
        const int gy = ly >> 2;
        const int gz = lz >> 2;
        const float tx = static_cast<float>(lx & 3) * 0.25f;
        const float ty = static_cast<float>(ly & 3) * 0.25f;
        const float tz = static_cast<float>(lz & 3) * 0.25f;

        const float c000 = gridAt(gx, gy, gz);
        const float c100 = gridAt(gx + 1, gy, gz);
        const float c010 = gridAt(gx, gy + 1, gz);
        const float c110 = gridAt(gx + 1, gy + 1, gz);
        const float c001 = gridAt(gx, gy, gz + 1);
        const float c101 = gridAt(gx + 1, gy, gz + 1);
        const float c011 = gridAt(gx, gy + 1, gz + 1);
        const float c111 = gridAt(gx + 1, gy + 1, gz + 1);

        const float x00 = c000 + (c100 - c000) * tx;
        const float x10 = c010 + (c110 - c010) * tx;
        const float x01 = c001 + (c101 - c001) * tx;
        const float x11 = c011 + (c111 - c011) * tx;
        const float y0 = x00 + (x10 - x00) * ty;
        const float y1 = x01 + (x11 - x01) * ty;
        return y0 + (y1 - y0) * tz;
    };

    // 3. Y 轴外层分 Section 填充，保证相邻层访问命中同一 VoxelSection
    for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
        for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
            const int wx = baseX + lx;
            const int wz = baseZ + lz;
            const int surfaceH = surfaceHeights[static_cast<std::size_t>(lz * 16 + lx)];
            const int topCol = std::max(surfaceH, kSeaLevel);

            for (int ly = 0; ly <= topCol; ++ly) {
                if (ly > surfaceH) {
                    ch.SetBlock(lx, ly, lz, 8); // Water
                    continue;
                }
                if (ly > 4 && ly < surfaceH - 2) {
                    if (sampleCave(lx, ly, lz) > 0.36f) continue;
                }

                BlockId id = 3; // Stone
                if (ly == surfaceH) {
                    id = (surfaceH <= kSeaLevel + 1) ? 7 : 1;
                } else if (ly >= surfaceH - 3) {
                    id = (surfaceH <= kSeaLevel + 1) ? 7 : 2;
                } else {
                    const float ore = Noise::Perlin3D(static_cast<float>(wx) * 0.22f, static_cast<float>(ly) * 0.22f, static_cast<float>(wz) * 0.22f, seed + 501u);
                    if (ore > 0.45f) id = (ly < 24) ? 11 : 10;
                }
                ch.SetBlock(lx, ly, lz, id);
            }

            if (surfaceH > kSeaLevel + 2 && lx >= 2 && lx <= 13 && lz >= 2 && lz <= 13 && surfaceH + 6 < VoxelChunk::kSizeY) {
                const float treeProb = Noise::Cellular2D(static_cast<float>(wx) * 0.19f, static_cast<float>(wz) * 0.19f, seed + 777u);
                if (treeProb < 0.08f) {
                    for (int ty = 1; ty <= 4; ++ty) {
                        ch.SetBlock(lx, surfaceH + ty, lz, 5);
                    }
                    for (int dy = 3; dy <= 5; ++dy) {
                        const int rad = (dy == 5) ? 1 : 2;
                        for (int dz = -rad; dz <= rad; ++dz) {
                            for (int dx = -rad; dx <= rad; ++dx) {
                                if (dx == 0 && dz == 0 && dy <= 4) continue;
                                if (std::abs(dx) == 2 && std::abs(dz) == 2 && dy == 4) continue;
                                ch.SetBlock(lx + dx, surfaceH + dy, lz + dz, 6);
                            }
                        }
                    }
                }
            }
        }
    }
    ch.MarkAllSectionsDirty();
}

void VoxelWorld::SetTerrainProfile(const VoxelTerrainProfile& profile) {
    m_terrainProfile = profile;
    m_terrainProfile.enabled = true;
}

VoxelWorld::~VoxelWorld() {
    CancelAndDrainAsyncChunks();
    std::vector<std::future<Result>> pending;
    {
        std::lock_guard<std::mutex> lock(m_persistState->mutex);
        pending = std::move(m_pendingSaveFutures);
        m_pendingSaveFutures.clear();
    }
    for (auto& f : pending) {
        if (f.valid()) (void)f.get();
    }
}

void VoxelWorld::CancelAndDrainAsyncChunks() {
    m_asyncGeneration.fetch_add(1, std::memory_order_acq_rel);
    while (m_inFlightAsyncJobs.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
    }
    std::lock_guard<std::mutex> lock(m_asyncMutex);
    m_inFlightAsyncKeys.clear();
    m_readyAsyncKeys.clear();
    m_readyAsyncChunks.clear();
}

void VoxelWorld::UpdateStreamingAsync(
    const Vec3& viewerPos,
    int loadRadiusChunks,
    int unloadRadiusChunks,
    std::uint32_t seed,
    World* ecsWorld,
    int maxCommitPerFrame,
    bool strictCircle
) {
    const IVec2 center = WorldToChunk(
        static_cast<int>(std::floor(static_cast<double>(viewerPos.x) + m_worldOriginOffset.x)),
        static_cast<int>(std::floor(static_cast<double>(viewerPos.z) + m_worldOriginOffset.z))
    );
    unloadRadiusChunks = std::max(loadRadiusChunks + 1, unloadRadiusChunks);
    UnloadDistantChunks(viewerPos, unloadRadiusChunks, ecsWorld);

    auto& dim = CurrentDim();
    const std::uint64_t curGen = m_asyncGeneration.load(std::memory_order_acquire);
    const int curDim = m_currentDimension;

    // 1. 从后台完成队列每帧限额提交至主世界（防止单帧光照/网格抖动）
    std::vector<std::unique_ptr<VoxelChunk>> readyToCommit;
    {
        std::lock_guard<std::mutex> lock(m_asyncMutex);
        int committed = 0;
        const int commitLimit = std::max(1, maxCommitPerFrame);
        for (auto it = m_readyAsyncChunks.begin(); it != m_readyAsyncChunks.end(); ) {
            if (it->generation != curGen || it->dimension != curDim || !it->chunk) {
                if (it->chunk) m_readyAsyncKeys.erase(PackChunkKey(it->chunk->cx, it->chunk->cz));
                it = m_readyAsyncChunks.erase(it);
                continue;
            }
            const std::uint64_t rKey = PackChunkKey(it->chunk->cx, it->chunk->cz);
            const int dx = std::abs(it->chunk->cx - center.x);
            const int dz = std::abs(it->chunk->cz - center.y);
            if (dx > loadRadiusChunks + 1 || dz > loadRadiusChunks + 1) {
                m_readyAsyncKeys.erase(rKey);
                it = m_readyAsyncChunks.erase(it);
                continue;
            }
            if (committed < commitLimit) {
                m_readyAsyncKeys.erase(rKey);
                readyToCommit.push_back(std::move(it->chunk));
                ++committed;
                it = m_readyAsyncChunks.erase(it);
            } else {
                ++it;
            }
        }
    }
    std::vector<IVec2> newlyCommitted;
    if (!readyToCommit.empty()) {
        std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
        for (auto& chunkPtr : readyToCommit) {
            const int cx = chunkPtr->cx;
            const int cz = chunkPtr->cz;
            const std::uint64_t key = PackChunkKey(cx, cz);
            if (dim.chunks.find(key) == dim.chunks.end()) {
                dim.chunks.emplace(key, std::move(chunkPtr));
                newlyCommitted.emplace_back(cx, cz);
            }
        }
        if (!newlyCommitted.empty()) {
            m_cacheEpoch = NextGlobalCacheEpoch();
            RecomputeLightingForBatchUnlocked(newlyCommitted);
            for (const IVec2& nc : newlyCommitted) {
                static constexpr int kOrtho[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
                for (const auto& d : kOrtho) {
                    if (VoxelChunk* nch = GetChunk(nc.x + d[0], nc.y + d[1])) {
                        nch->MarkAllSectionsDirty();
                    }
                }
            }
        }
    }

    // 2. 扫描缺失区块：优先尝试从磁盘/待落盘缓存恢复玩家修改，再处理近身 1 环即时生成与外环后台派发
    struct Candidate {
        int cx = 0;
        int cz = 0;
        int cheb = 0;
        int distSq = 0;
    };
    const float rLim = strictCircle ? static_cast<float>(loadRadiusChunks) : (static_cast<float>(loadRadiusChunks) + 0.5f);
    const float rLimSq = rLim * rLim;
    std::vector<Candidate> candidates;
    for (int dz = -loadRadiusChunks; dz <= loadRadiusChunks; ++dz) {
        for (int dx = -loadRadiusChunks; dx <= loadRadiusChunks; ++dx) {
            const int dSq = dx * dx + dz * dz;
            if (static_cast<float>(dSq) > rLimSq) continue;
            const int cx = center.x + dx;
            const int cz = center.y + dz;
            if (!GetChunk(cx, cz)) {
                candidates.push_back({cx, cz, std::max(std::abs(dx), std::abs(dz)), dSq});
            }
        }
    }
    if (candidates.empty()) return;
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        return a.distSq < b.distSq;
    });

    std::vector<IVec2> immediateLighting;
    int inFlightCount = m_inFlightAsyncJobs.load(std::memory_order_acquire);
    constexpr int kMaxInFlight = 4;
    const VoxelTerrainProfile terrainProfileCopy = m_terrainProfile;

    for (const Candidate& c : candidates) {
        if (TryRestoreChunk(c.cx, c.cz)) {
            continue;
        }
        const std::uint64_t key = PackChunkKey(c.cx, c.cz);
        if (c.cheb <= 1) {
            std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
            if (!GetChunk(c.cx, c.cz)) {
                VoxelChunk& ch = GetOrCreateChunkUnlocked(c.cx, c.cz);
                GenerateChunkTerrainWithProfile(ch, seed, terrainProfileCopy);
                immediateLighting.emplace_back(c.cx, c.cz);
            }
            continue;
        }
        if (inFlightCount >= kMaxInFlight) break;
        {
            std::lock_guard<std::mutex> lock(m_asyncMutex);
            if (m_inFlightAsyncKeys.find(key) != m_inFlightAsyncKeys.end() ||
                m_readyAsyncKeys.find(key) != m_readyAsyncKeys.end()) {
                continue;
            }
            m_inFlightAsyncKeys.insert(key);
        }
        ++inFlightCount;
        m_inFlightAsyncJobs.fetch_add(1, std::memory_order_relaxed);
        const int cx = c.cx;
        const int cz = c.cz;
        const bool dispatched = JobSystem::Instance().Dispatch(
            JobPriority::Low,
            [this, cx, cz, key, seed, curGen, curDim, terrainProfileCopy]() {
                struct AsyncJobGuard {
                    VoxelWorld* self;
                    std::uint64_t k;
                    bool committed = false;
                    ~AsyncJobGuard() {
                        if (!committed) {
                            std::lock_guard<std::mutex> lock(self->m_asyncMutex);
                            self->m_inFlightAsyncKeys.erase(k);
                        }
                        self->m_inFlightAsyncJobs.fetch_sub(1, std::memory_order_release);
                    }
                } guard{this, key, false};

                auto chunk = std::make_unique<VoxelChunk>();
                chunk->cx = cx;
                chunk->cz = cz;
                if (m_asyncGeneration.load(std::memory_order_acquire) == curGen) {
                    GenerateChunkTerrainWithProfile(*chunk, seed, terrainProfileCopy);
                }
                {
                    std::lock_guard<std::mutex> lock(m_asyncMutex);
                    m_inFlightAsyncKeys.erase(key);
                    if (m_asyncGeneration.load(std::memory_order_acquire) == curGen) {
                        m_readyAsyncKeys.insert(key);
                        m_readyAsyncChunks.push_back({curDim, curGen, std::move(chunk)});
                    }
                    guard.committed = true;
                }
            }
        );
        if (!dispatched) {
            {
                std::lock_guard<std::mutex> lock(m_asyncMutex);
                m_inFlightAsyncKeys.erase(key);
            }
            m_inFlightAsyncJobs.fetch_sub(1, std::memory_order_release);
            break;
        }
    }

    if (!immediateLighting.empty()) {
        std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
        m_cacheEpoch = NextGlobalCacheEpoch();
        RecomputeLightingForBatchUnlocked(immediateLighting);
        for (const IVec2& ic : immediateLighting) {
            static constexpr int kOrtho[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
            for (const auto& d : kOrtho) {
                if (VoxelChunk* nch = GetChunk(ic.x + d[0], ic.y + d[1])) {
                    nch->MarkAllSectionsDirty();
                }
            }
        }
    }
}

void VoxelWorld::GenerateChunkTerrain(int cx, int cz, std::uint32_t seed) {
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    VoxelChunk& ch = GetOrCreateChunkUnlocked(cx, cz);
    GenerateChunkTerrainInto(ch, seed);
}

void VoxelWorld::SetPersistenceDirectory(const std::string& dirPath) {
    std::lock_guard<std::mutex> lock(m_persistState->mutex);
    m_persistenceDir = dirPath;
}

void VoxelWorld::EnqueueChunkAsyncSave(const ChunkPersistKey& cacheKey, const std::string& filePath, std::vector<std::uint8_t> bytes) {
    std::shared_ptr<PersistState> state = m_persistState;
    std::uint64_t seq = 0;
    std::shared_ptr<std::mutex> keyMutex;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        seq = state->nextSaveSeq++;
        state->pendingSavedChunks[cacheKey] = PendingSavedChunk{bytes, seq};
        auto& mtxPtr = state->keyWriteMutexes[cacheKey];
        if (!mtxPtr) mtxPtr = std::make_shared<std::mutex>();
        keyMutex = mtxPtr;
        m_pendingSaveFutures.erase(
            std::remove_if(m_pendingSaveFutures.begin(), m_pendingSaveFutures.end(),
                [](const std::future<Result>& f) {
                    return !f.valid() || f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                }),
            m_pendingSaveFutures.end()
        );
    }
    std::future<Result> fut = JobSystem::Instance().Submit(
        [state, keyMutex, cacheKey, seq, filePath, data = std::move(bytes)]() -> Result {
            std::lock_guard<std::mutex> ioLock(*keyMutex);
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                auto it = state->pendingSavedChunks.find(cacheKey);
                if (it != state->pendingSavedChunks.end() && it->second.seq > seq) {
                    return Result::Ok();
                }
            }
            Result res = SaveSystem::SaveBinary(filePath, 2u, data);
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                auto it = state->pendingSavedChunks.find(cacheKey);
                if (it != state->pendingSavedChunks.end() && it->second.seq == seq) {
                    state->pendingSavedChunks.erase(it);
                }
            }
            return res;
        },
        JobPriority::Low
    );
    if (fut.valid()) {
        std::lock_guard<std::mutex> lock(state->mutex);
        m_pendingSaveFutures.push_back(std::move(fut));
    }
}

void VoxelWorld::FlushPersistence() {
    struct PendingWriteItem {
        ChunkPersistKey cacheKey{};
        std::string filePath;
        std::vector<std::uint8_t> bytes;
    };
    std::vector<PendingWriteItem> items;
    {
        std::shared_lock<std::shared_mutex> chunksLock(m_chunksMutex);
        std::string persistDir;
        {
            std::lock_guard<std::mutex> lock(m_persistState->mutex);
            persistDir = m_persistenceDir;
        }
        if (!persistDir.empty()) {
            for (const auto& dkv : m_dimensions) {
                for (const auto& ckv : dkv.second.chunks) {
                    const VoxelChunk& ch = *ckv.second;
                    if (!ch.modifiedByUser) continue;
                    std::vector<std::uint8_t> bytes = SerializeChunkRleDirect(ch);
                    if (bytes.empty()) continue;
                    m_lastPersistenceBytes = bytes.size();
                    const ChunkPersistKey cacheKey{dkv.first, ch.cx, ch.cz};
                    const std::string filePath = persistDir + "/dim_" + std::to_string(dkv.first) +
                                                 "/chunk_" + std::to_string(ch.cx) + "_" + std::to_string(ch.cz) + ".vchk";
                    items.push_back({cacheKey, filePath, std::move(bytes)});
                }
            }
        }
    }
    for (auto& item : items) {
        EnqueueChunkAsyncSave(item.cacheKey, item.filePath, std::move(item.bytes));
    }
    std::vector<std::future<Result>> futures;
    {
        std::lock_guard<std::mutex> lock(m_persistState->mutex);
        futures = std::move(m_pendingSaveFutures);
        m_pendingSaveFutures.clear();
    }
    for (auto& f : futures) {
        if (f.valid()) (void)f.get();
    }
}

void VoxelWorld::UpdateStreaming(
    const Vec3& viewerPos,
    int loadRadiusChunks,
    int unloadRadiusChunks,
    std::uint32_t seed,
    World* ecsWorld,
    int maxNewChunks,
    bool strictCircle
) {
    const IVec2 center = WorldToChunk(
        static_cast<int>(std::floor(static_cast<double>(viewerPos.x) + m_worldOriginOffset.x)),
        static_cast<int>(std::floor(static_cast<double>(viewerPos.z) + m_worldOriginOffset.z))
    );
    unloadRadiusChunks = std::max(loadRadiusChunks + 1, unloadRadiusChunks);
    auto& dim = CurrentDim();

    auto makePersistKey = [&](int cx, int cz) noexcept -> ChunkPersistKey {
        return ChunkPersistKey{m_currentDimension, cx, cz};
    };
    std::string persistDir;
    {
        std::lock_guard<std::mutex> lock(m_persistState->mutex);
        persistDir = m_persistenceDir;
    }
    auto makeChunkFilePath = [&](int cx, int cz) -> std::string {
        return persistDir + "/dim_" + std::to_string(m_currentDimension) +
               "/chunk_" + std::to_string(cx) + "_" + std::to_string(cz) + ".vchk";
    };

    // 1. 卸载超出范围的区块：若被用户修改且配置了持久化目录，先取出再异步原子落盘
    struct EvictedChunk {
        std::unique_ptr<VoxelChunk> chunk;
        std::vector<std::uint8_t> bytes;
    };
    std::vector<IVec2> unloadedCoords;
    std::vector<EvictedChunk> evicted;
    {
        std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
        for (auto it = dim.chunks.begin(); it != dim.chunks.end(); ) {
            const int dx = std::abs(it->second->cx - center.x);
            const int dz = std::abs(it->second->cz - center.y);
            if (dx > unloadRadiusChunks || dz > unloadRadiusChunks) {
                const int cx = it->second->cx;
                const int cz = it->second->cz;
                std::vector<std::uint8_t> bytes;
                if (it->second->modifiedByUser && !persistDir.empty()) {
                    bytes = SerializeChunkRleDirect(*it->second);
                    if (!bytes.empty()) {
                        m_lastPersistenceBytes = bytes.size();
                    }
                }
                unloadedCoords.emplace_back(cx, cz);
                evicted.push_back({std::move(it->second), std::move(bytes)});
                it = dim.chunks.erase(it);
            } else {
                ++it;
            }
        }
        if (!unloadedCoords.empty()) {
            m_cacheEpoch = NextGlobalCacheEpoch();
        }
    }
    for (auto& ev : evicted) {
        if (!ev.bytes.empty()) {
            EnqueueChunkAsyncSave(makePersistKey(ev.chunk->cx, ev.chunk->cz), makeChunkFilePath(ev.chunk->cx, ev.chunk->cz), std::move(ev.bytes));
        }
        DestroyChunkEntities(*ev.chunk, ecsWorld);
    }
    for (const IVec2& uc : unloadedCoords) {
        MarkChunkRingDirty(uc.x, uc.y);
    }

    // 2. 收集缺失区块并按距离中心从近到远排序，支持单帧预算限流
    struct Candidate {
        int cx = 0;
        int cz = 0;
        int distSq = 0;
    };
    const float rLim = strictCircle ? static_cast<float>(loadRadiusChunks) : (static_cast<float>(loadRadiusChunks) + 0.5f);
    const float rLimSq = rLim * rLim;
    std::vector<Candidate> candidates;
    for (int dz = -loadRadiusChunks; dz <= loadRadiusChunks; ++dz) {
        for (int dx = -loadRadiusChunks; dx <= loadRadiusChunks; ++dx) {
            const int dSq = dx * dx + dz * dz;
            if (static_cast<float>(dSq) > rLimSq) continue;
            const int cx = center.x + dx;
            const int cz = center.y + dz;
            if (!GetChunk(cx, cz)) {
                candidates.push_back({cx, cz, dSq});
            }
        }
    }
    if (candidates.empty()) return;

    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        return a.distSq < b.distSq;
    });
    if (maxNewChunks > 0 && static_cast<int>(candidates.size()) > maxNewChunks) {
        candidates.resize(static_cast<std::size_t>(maxNewChunks));
    }

    // 3. 优先从持久化内存写回缓存或磁盘恢复已修改区块，未存档区块走受保护的程序化生成
    std::vector<std::vector<std::uint8_t>> candidateSavedBytes(candidates.size());
    if (!persistDir.empty()) {
        for (std::size_t ci = 0; ci < candidates.size(); ++ci) {
            const Candidate& c = candidates[ci];
            std::vector<std::uint8_t> savedBytes;
            {
                std::lock_guard<std::mutex> lock(m_persistState->mutex);
                if (auto pit = m_persistState->pendingSavedChunks.find(makePersistKey(c.cx, c.cz));
                    pit != m_persistState->pendingSavedChunks.end()) {
                    savedBytes = pit->second.bytes;
                }
            }
            if (savedBytes.empty()) {
                std::uint32_t ver = 0;
                (void)SaveSystem::LoadBinary(makeChunkFilePath(c.cx, c.cz), ver, savedBytes);
            }
            candidateSavedBytes[ci] = std::move(savedBytes);
        }
    }

    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    std::vector<VoxelChunk*> genPtrs;
    std::vector<IVec2> newlyLoaded;
    genPtrs.reserve(candidates.size());
    newlyLoaded.reserve(candidates.size());
    for (std::size_t ci = 0; ci < candidates.size(); ++ci) {
        const Candidate& c = candidates[ci];
        bool restored = false;
        const auto& savedBytes = candidateSavedBytes[ci];
        if (!savedBytes.empty() &&
            DeserializeChunkRleUnlocked(savedBytes.data(), savedBytes.size(), nullptr, nullptr, true, true)) {
            restored = true;
        }
        if (!restored) {
            VoxelChunk& ch = GetOrCreateChunkUnlocked(c.cx, c.cz);
            ch.modifiedByUser = false;
            genPtrs.push_back(&ch);
        }
        newlyLoaded.emplace_back(c.cx, c.cz);
    }

    if (genPtrs.size() >= 2) {
        JobSystem::Instance().ParallelFor(genPtrs.size(), 1, [&](std::size_t begin, std::size_t end) {
            for (std::size_t idx = begin; idx < end; ++idx) {
                GenerateChunkTerrainInto(*genPtrs[idx], seed);
            }
        });
    } else if (genPtrs.size() == 1) {
        GenerateChunkTerrainInto(*genPtrs[0], seed);
    }

    RecomputeLightingForBatchUnlocked(newlyLoaded);
    for (const IVec2& nl : newlyLoaded) {
        static constexpr int kOrtho[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
        for (const auto& d : kOrtho) {
            if (VoxelChunk* nch = GetChunk(nl.x + d[0], nl.y + d[1])) {
                nch->MarkAllSectionsDirty();
            }
        }
    }
}

bool VoxelWorld::HasChunk(int cx, int cz) const noexcept {
    return GetChunk(cx, cz) != nullptr;
}

bool VoxelWorld::TryRestoreChunk(int cx, int cz) {
    const ChunkPersistKey cacheKey{m_currentDimension, cx, cz};
    std::string persistDir;
    std::vector<std::uint8_t> savedBytes;
    {
        std::lock_guard<std::mutex> lock(m_persistState->mutex);
        persistDir = m_persistenceDir;
        if (persistDir.empty()) return false;
        if (auto pit = m_persistState->pendingSavedChunks.find(cacheKey); pit != m_persistState->pendingSavedChunks.end()) {
            savedBytes = pit->second.bytes;
        }
    }
    if (savedBytes.empty()) {
        const std::string filePath = persistDir + "/dim_" + std::to_string(m_currentDimension) +
                                     "/chunk_" + std::to_string(cx) + "_" + std::to_string(cz) + ".vchk";
        std::uint32_t ver = 0;
        (void)SaveSystem::LoadBinary(filePath, ver, savedBytes);
    }
    if (!savedBytes.empty()) {
        std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
        if (DeserializeChunkRleUnlocked(savedBytes.data(), savedBytes.size(), nullptr, nullptr, true, true)) {
            RecomputeLightingForBatchUnlocked({IVec2(cx, cz)});
            return true;
        }
    }
    return false;
}

int VoxelWorld::UnloadDistantChunks(const Vec3& viewerPos, int unloadRadiusChunks, World* ecsWorld) {
    const IVec2 center = WorldToChunk(
        static_cast<int>(std::floor(static_cast<double>(viewerPos.x) + m_worldOriginOffset.x)),
        static_cast<int>(std::floor(static_cast<double>(viewerPos.z) + m_worldOriginOffset.z))
    );
    unloadRadiusChunks = std::max(1, unloadRadiusChunks);
    auto& dim = CurrentDim();

    auto makePersistKey = [&](int cx, int cz) noexcept -> ChunkPersistKey {
        return ChunkPersistKey{m_currentDimension, cx, cz};
    };
    std::string persistDir;
    {
        std::lock_guard<std::mutex> lock(m_persistState->mutex);
        persistDir = m_persistenceDir;
    }
    auto makeChunkFilePath = [&](int cx, int cz) -> std::string {
        return persistDir + "/dim_" + std::to_string(m_currentDimension) +
               "/chunk_" + std::to_string(cx) + "_" + std::to_string(cz) + ".vchk";
    };

    struct EvictedChunk {
        std::unique_ptr<VoxelChunk> chunk;
        std::vector<std::uint8_t> bytes;
    };
    std::vector<IVec2> unloadedCoords;
    std::vector<EvictedChunk> evicted;
    {
        std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
        for (auto it = dim.chunks.begin(); it != dim.chunks.end(); ) {
            const int dx = std::abs(it->second->cx - center.x);
            const int dz = std::abs(it->second->cz - center.y);
            if (dx > unloadRadiusChunks || dz > unloadRadiusChunks) {
                const int cx = it->second->cx;
                const int cz = it->second->cz;
                std::vector<std::uint8_t> bytes;
                if (it->second->modifiedByUser && !persistDir.empty()) {
                    bytes = SerializeChunkRleDirect(*it->second);
                    if (!bytes.empty()) {
                        m_lastPersistenceBytes = bytes.size();
                    }
                }
                unloadedCoords.emplace_back(cx, cz);
                evicted.push_back({std::move(it->second), std::move(bytes)});
                it = dim.chunks.erase(it);
            } else {
                ++it;
            }
        }
        if (!unloadedCoords.empty()) {
            m_cacheEpoch = NextGlobalCacheEpoch();
        }
    }
    for (auto& ev : evicted) {
        if (!ev.bytes.empty()) {
            EnqueueChunkAsyncSave(makePersistKey(ev.chunk->cx, ev.chunk->cz), makeChunkFilePath(ev.chunk->cx, ev.chunk->cz), std::move(ev.bytes));
        }
        DestroyChunkEntities(*ev.chunk, ecsWorld);
    }
    if (!unloadedCoords.empty()) {
        for (const IVec2& uc : unloadedCoords) {
            MarkChunkRingDirty(uc.x, uc.y);
        }
    }
    return static_cast<int>(unloadedCoords.size());
}

void VoxelWorld::RebuildChunkMeshes(int cx, int cz, MeshData& outOpaque, MeshData& outLiquid) const {
    RebuildChunkMeshes(cx, cz, outOpaque, outLiquid, nullptr, nullptr, nullptr);
}

void VoxelWorld::RebuildChunkMeshes(
    int cx,
    int cz,
    MeshData& outOpaque,
    MeshData& outLiquid,
    MeshData* outCutout,
    MeshData* outCollision,
    MeshData* outEmissive
) const {
    outOpaque = MeshData{};
    outOpaque.name = "VoxelChunkOpaque_" + std::to_string(cx) + "_" + std::to_string(cz);
    outLiquid = MeshData{};
    outLiquid.name = "VoxelChunkLiquid_" + std::to_string(cx) + "_" + std::to_string(cz);
    if (outCutout) {
        *outCutout = MeshData{};
        outCutout->name = "VoxelChunkCutout_" + std::to_string(cx) + "_" + std::to_string(cz);
    }
    if (outCollision) {
        *outCollision = MeshData{};
        outCollision->name = "VoxelChunkCollision_" + std::to_string(cx) + "_" + std::to_string(cz);
    }
    if (outEmissive) {
        *outEmissive = MeshData{};
        outEmissive->name = "VoxelChunkEmissive_" + std::to_string(cx) + "_" + std::to_string(cz);
    }

    const VoxelChunk* ch = GetChunk(cx, cz);
    if (!ch) return;

    // 3x3 邻接区块指针缓存 + 快速 BlockDef 直表查找
    const VoxelChunk* nbr[3][3]{};
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dx = -1; dx <= 1; ++dx) {
            nbr[dz + 1][dx + 1] = (dx == 0 && dz == 0) ? ch : GetChunk(cx + dx, cz + dz);
        }
    }
    auto getDefFast = [this](BlockId id) noexcept -> const BlockDef* {
        if (id < m_fastDefs.size()) return m_fastDefs[id];
        auto it = m_registry.find(id);
        return (it != m_registry.end()) ? &it->second : nullptr;
    };
    auto resolveCell = [&](int lx, int ly, int lz, const VoxelChunk*& outCh, int& olx, int& olz) noexcept -> bool {
        if (ly < 0 || ly >= VoxelChunk::kSizeY) return false;
        int dcx = 1, dcz = 1;
        olx = lx;
        olz = lz;
        if (olx < 0) { dcx = 0; olx += 16; }
        else if (olx >= 16) { dcx = 2; olx -= 16; }
        if (olz < 0) { dcz = 0; olz += 16; }
        else if (olz >= 16) { dcz = 2; olz -= 16; }
        outCh = nbr[dcz][dcx];
        return outCh != nullptr;
    };
    auto getBlockFast = [&](int lx, int ly, int lz) noexcept -> BlockId {
        const VoxelChunk* target = nullptr;
        int olx = 0, olz = 0;
        if (!resolveCell(lx, ly, lz, target, olx, olz)) return kBlockAir;
        return target->GetBlock(olx, ly, olz);
    };
    auto getMetaFast = [&](int lx, int ly, int lz) noexcept -> std::uint16_t {
        const VoxelChunk* target = nullptr;
        int olx = 0, olz = 0;
        if (!resolveCell(lx, ly, lz, target, olx, olz)) return 0u;
        return target->GetMeta(olx, ly, olz);
    };
    auto computeLiquidCornerHeight = [&](int lx, int ly, int lz, int dx, int dz, BlockId liquidId) noexcept -> float {
        const BlockDef* liqDef = getDefFast(liquidId);
        const bool isWater = !liqDef || (liqDef->fluidViscosity <= 1);
        const float maxS = static_cast<float>(isWater ? kWaterMaxSpread : kLavaOverworldMaxSpread);
        float sum = 0.0f;
        float weight = 0.0f;
        for (int oz = 0; oz <= 1; ++oz) {
            for (int ox = 0; ox <= 1; ++ox) {
                const int cx = lx + dx - 1 + ox;
                const int cz = lz + dz - 1 + oz;
                const BlockId above = getBlockFast(cx, ly + 1, cz);
                if (above == liquidId) {
                    return 1.0f;
                }
                const BlockId bid = getBlockFast(cx, ly, cz);
                if (bid == liquidId) {
                    const std::uint16_t m = getMetaFast(cx, ly, cz);
                    if (FluidIsSource(m)) {
                        return 0.88f;
                    }
                    const float h = FluidIsFalling(m)
                        ? 0.95f
                        : std::max(0.10f, 0.88f - (static_cast<float>(FluidDist(m)) / maxS) * 0.76f);
                    sum += h;
                    weight += 1.0f;
                } else {
                    const BlockDef* bd = getDefFast(bid);
                    if (!bd || !bd->opaque) {
                        sum += 0.04f;
                        weight += 0.65f;
                    }
                }
            }
        }
        if (weight <= 0.0f) return 0.88f;
        return std::clamp(sum / weight, 0.10f, 1.0f);
    };
    auto isOpaqueFast = [&](int lx, int ly, int lz) noexcept -> bool {
        const BlockDef* d = getDefFast(getBlockFast(lx, ly, lz));
        return d && d->opaque;
    };
    auto getSunFast = [&](int lx, int ly, int lz) noexcept -> std::uint8_t {
        if (ly < 0) return 0;
        if (ly >= VoxelChunk::kSizeY) return 15;
        const VoxelChunk* target = nullptr;
        int olx = 0, olz = 0;
        if (!resolveCell(lx, ly, lz, target, olx, olz)) return 15;
        return target->GetSunLight(olx, ly, olz);
    };
    auto getBlkFast = [&](int lx, int ly, int lz) noexcept -> std::uint8_t {
        if (ly < 0 || ly >= VoxelChunk::kSizeY) return 0;
        const VoxelChunk* target = nullptr;
        int olx = 0, olz = 0;
        if (!resolveCell(lx, ly, lz, target, olx, olz)) return 0;
        return target->GetBlockLight(olx, ly, olz);
    };

    const float invCols = 1.0f / static_cast<float>(std::max(1, m_atlasCols));
    const float invRows = 1.0f / static_cast<float>(std::max(1, m_atlasRows));
    const float padU = invCols * 0.002f;
    const float padV = invRows * 0.002f;

    struct FaceBasis {
        Vec3 normal;
        Vec3 right;
        Vec3 up;
        IVec3 iNormal;
        IVec3 iRight;
        IVec3 iUp;
        float shade;
    };
    static constexpr FaceBasis faces[6] = {
        { { 1, 0, 0}, { 0, 0,-1}, {0, 1, 0}, { 1, 0, 0}, { 0, 0,-1}, {0, 1, 0}, 0.86f }, // +X
        { {-1, 0, 0}, { 0, 0, 1}, {0, 1, 0}, {-1, 0, 0}, { 0, 0, 1}, {0, 1, 0}, 0.86f }, // -X
        { { 0, 1, 0}, { 1, 0, 0}, {0, 0,-1}, { 0, 1, 0}, { 1, 0, 0}, {0, 0,-1}, 1.00f }, // +Y
        { { 0,-1, 0}, { 1, 0, 0}, {0, 0, 1}, { 0,-1, 0}, { 1, 0, 0}, {0, 0, 1}, 0.62f }, // -Y
        { { 0, 0, 1}, { 1, 0, 0}, {0, 1, 0}, { 0, 0, 1}, { 1, 0, 0}, {0, 1, 0}, 0.92f }, // +Z
        { { 0, 0,-1}, {-1, 0, 0}, {0, 1, 0}, { 0, 0,-1}, {-1, 0, 0}, {0, 1, 0}, 0.92f }, // -Z
    };

    // 若外部直接置位 meshDirty 而未设置具体 Section 掩码，则全量重算非空切片
    const std::uint16_t effectiveDirtyMask =
        (ch->sectionDirtyMask != 0) ? ch->sectionDirtyMask : (ch->meshDirty ? 0xFFFFu : 0u);

    int minActiveY = VoxelChunk::kSizeY;
    int maxActiveY = -1;

    for (int sec = 0; sec < VoxelChunk::kSectionCount; ++sec) {
        const auto& secPtr = ch->sections[static_cast<std::size_t>(sec)];
        SectionMeshSlice& slice = ch->sectionCache[static_cast<std::size_t>(sec)];
        const bool emptySec = (!secPtr || secPtr->nonAirCount == 0);

        if (emptySec) {
            slice.opaqueVerts.clear(); slice.opaqueVerts.shrink_to_fit();
            slice.opaqueIndices.clear(); slice.opaqueIndices.shrink_to_fit();
            slice.cutoutVerts.clear(); slice.cutoutVerts.shrink_to_fit();
            slice.cutoutIndices.clear(); slice.cutoutIndices.shrink_to_fit();
            slice.liquidVerts.clear(); slice.liquidVerts.shrink_to_fit();
            slice.liquidIndices.clear(); slice.liquidIndices.shrink_to_fit();
            slice.emissiveVerts.clear(); slice.emissiveVerts.shrink_to_fit();
            slice.emissiveIndices.clear(); slice.emissiveIndices.shrink_to_fit();
            slice.collisionExtraVerts.clear(); slice.collisionExtraVerts.shrink_to_fit();
            slice.collisionExtraIndices.clear(); slice.collisionExtraIndices.shrink_to_fit();
            slice.minY = 255;
            slice.maxY = 0;
            slice.hasAnyBlock = false;
            slice.builtWithCutout = true;
            slice.builtWithEmissive = true;
            slice.valid = true;
            continue;
        }

        const bool needRebuild =
            !slice.valid ||
            ((effectiveDirtyMask & static_cast<std::uint16_t>(1u << sec)) != 0u);

        if (needRebuild) {
            slice.opaqueVerts.clear(); slice.opaqueIndices.clear();
            slice.cutoutVerts.clear(); slice.cutoutIndices.clear();
            slice.liquidVerts.clear(); slice.liquidIndices.clear();
            slice.emissiveVerts.clear(); slice.emissiveIndices.clear();
            slice.collisionExtraVerts.clear(); slice.collisionExtraIndices.clear();
            slice.minY = 255;
            slice.maxY = 0;
            slice.hasAnyBlock = false;

            const int y0 = sec * VoxelChunk::kSectionHeight;
            struct FlatLiqCell {
                BlockId id = kBlockAir;
                float h = 0.0f;
                std::uint8_t sun = 15;
                std::uint8_t blk = 0;
                std::uint32_t tintType = 0;
                bool isHighEmissive = false;
                std::uint16_t tile = 0;
                Vec4 col{1.0f};
                bool active = false;
            };

            for (int sly = 0; sly < VoxelChunk::kSectionHeight; ++sly) {
                const int ly = y0 + sly;
                std::array<FlatLiqCell, 256> flatLiq{};
                bool anyFlatLiq = false;

                for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
                    for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
                        const BlockId id = secPtr->blocks[VoxelSection::LocalIndex(lx, sly, lz)];
                        if (id == kBlockAir) continue;
                        const BlockDef* def = getDefFast(id);
                        if (!def) continue;

                        slice.hasAnyBlock = true;
                        slice.minY = std::min(slice.minY, static_cast<std::uint8_t>(ly));
                        slice.maxY = std::max(slice.maxY, static_cast<std::uint8_t>(ly));

                        const std::uint16_t meta = ch->GetMeta(lx, ly, lz);
                        const Vec3 blockOrigin(static_cast<float>(lx), static_cast<float>(ly), static_cast<float>(lz));
                        const Vec3 blockCenter = blockOrigin + Vec3(0.5f);

                        // 始终按规范 5 路分类存入 sectionCache，确保 4 参/7 参重载共享缓存互不污染
                        const bool isHighEmissive = (def->lightEmission >= 10);
                        std::vector<VoxelSectionVertex>* dstV = &slice.opaqueVerts;
                        std::vector<std::uint32_t>* dstI = &slice.opaqueIndices;
                        if (isHighEmissive) {
                            dstV = &slice.emissiveVerts;
                            dstI = &slice.emissiveIndices;
                        } else if (def->cutout) {
                            dstV = &slice.cutoutVerts;
                            dstI = &slice.cutoutIndices;
                        } else if (def->liquid) {
                            dstV = &slice.liquidVerts;
                            dstI = &slice.liquidIndices;
                        }

                        auto getTintType = [&](int faceIdx) noexcept -> std::uint32_t {
                            if (def->liquid && def->lightEmission > 0) return 5u;
                            if (def->lightEmission > 0) return 4u;
                            if (id == 1) return (faceIdx == 2) ? 1u : 2u;
                            if (def->tintByBiome) return (def->shape == BlockShape::CrossPlant) ? 1u : 3u;
                            return 0u;
                        };

                        if (def->shape != BlockShape::FullCube) {
                            const std::uint32_t tintType = getTintType(2);
                            UVec4 cellMeta(getSunFast(lx, ly, lz), getBlkFast(lx, ly, lz), tintType, 0u);
                            Vec4 baseCol = def->tint;
                            if (def->isRedstoneWire) {
                                const std::uint8_t pwr = ch->GetRedstonePower(lx, ly, lz);
                                const float k = 0.25f + 0.75f * (static_cast<float>(pwr) / 15.0f);
                                baseCol = Vec4(k, 0.05f, 0.05f, 1.0f);
                                cellMeta.z = 4u;
                            }

                            auto emitBox = [&](const Vec3& bMin, const Vec3& bMax) {
                                AppendBoxSubmesh(*dstV, *dstI, blockOrigin + bMin, blockOrigin + bMax,
                                                 def->faceTiles, m_atlasCols, m_atlasRows, baseCol, cellMeta);
                                if (def->solid) {
                                    AppendCollisionBoxSubmesh(slice.collisionExtraVerts, slice.collisionExtraIndices,
                                                              blockOrigin + bMin, blockOrigin + bMax);
                                }
                            };

                            switch (def->shape) {
                                case BlockShape::CrossPlant: {
                                    const std::uint16_t tile = def->faceTiles[0];
                                    const int col = static_cast<int>(tile) % m_atlasCols;
                                    const int row = static_cast<int>(tile) / m_atlasCols;
                                    const Vec2 uvMin(col * invCols + padU, row * invRows + padV);
                                    const Vec2 uvMax((col + 1) * invCols - padU, (row + 1) * invRows - padV);
                                    const Vec3 a0 = blockOrigin + Vec3(0.15f, 0.0f, 0.15f);
                                    const Vec3 a1 = blockOrigin + Vec3(0.85f, 0.0f, 0.85f);
                                    const Vec3 a2 = blockOrigin + Vec3(0.85f, 0.90f, 0.85f);
                                    const Vec3 a3 = blockOrigin + Vec3(0.15f, 0.90f, 0.15f);
                                    const Vec3 b0 = blockOrigin + Vec3(0.15f, 0.0f, 0.85f);
                                    const Vec3 b1 = blockOrigin + Vec3(0.85f, 0.0f, 0.15f);
                                    const Vec3 b2 = blockOrigin + Vec3(0.85f, 0.90f, 0.15f);
                                    const Vec3 b3 = blockOrigin + Vec3(0.15f, 0.90f, 0.85f);
                                    AppendVertexAOQuad(*dstV, *dstI, a0, a1, a2, a3, glm::normalize(Vec3(-1, 0, 1)), glm::normalize(Vec3(1, 0, 1)), uvMin, uvMax, baseCol, baseCol, baseCol, baseCol, 1, 1, 1, 1, cellMeta);
                                    AppendVertexAOQuad(*dstV, *dstI, b0, b1, b2, b3, glm::normalize(Vec3(1, 0, 1)), glm::normalize(Vec3(1, 0, -1)), uvMin, uvMax, baseCol, baseCol, baseCol, baseCol, 1, 1, 1, 1, cellMeta);
                                    break;
                                }
                                case BlockShape::Slab: {
                                    if ((meta & 0x02u) != 0) emitBox(Vec3(0.0f, 0.0f, 0.0f), Vec3(1.0f, 1.0f, 1.0f));
                                    else if ((meta & 0x01u) != 0) emitBox(Vec3(0.0f, 0.5f, 0.0f), Vec3(1.0f, 1.0f, 1.0f));
                                    else emitBox(Vec3(0.0f, 0.0f, 0.0f), Vec3(1.0f, 0.5f, 1.0f));
                                    break;
                                }
                                case BlockShape::Stair: {
                                    const bool upsideDown = (meta & 0x04u) != 0;
                                    const std::uint16_t facing = meta & 0x03u;
                                    if (upsideDown) emitBox(Vec3(0.0f, 0.5f, 0.0f), Vec3(1.0f, 1.0f, 1.0f));
                                    else emitBox(Vec3(0.0f, 0.0f, 0.0f), Vec3(1.0f, 0.5f, 1.0f));
                                    const float sy0 = upsideDown ? 0.0f : 0.5f;
                                    const float sy1 = upsideDown ? 0.5f : 1.0f;
                                    if (facing == 0) emitBox(Vec3(0.0f, sy0, 0.5f), Vec3(1.0f, sy1, 1.0f));
                                    else if (facing == 1) emitBox(Vec3(0.0f, sy0, 0.0f), Vec3(0.5f, sy1, 1.0f));
                                    else if (facing == 2) emitBox(Vec3(0.0f, sy0, 0.0f), Vec3(1.0f, sy1, 0.5f));
                                    else emitBox(Vec3(0.5f, sy0, 0.0f), Vec3(1.0f, sy1, 1.0f));
                                    break;
                                }
                                case BlockShape::Torch: {
                                    Vec3 off(0.0f);
                                    if (meta == 1) off = Vec3(-0.25f, 0.18f, 0.0f);
                                    else if (meta == 2) off = Vec3(0.25f, 0.18f, 0.0f);
                                    else if (meta == 3) off = Vec3(0.0f, 0.18f, -0.25f);
                                    else if (meta == 4) off = Vec3(0.0f, 0.18f, 0.25f);
                                    emitBox(Vec3(0.4375f, 0.0f, 0.4375f) + off, Vec3(0.5625f, 0.625f, 0.5625f) + off);
                                    break;
                                }
                                case BlockShape::FlatLayer: {
                                    const float h = def->isRedstoneWire
                                        ? 0.0625f
                                        : static_cast<float>((meta & 0x07u) + 1u) / 8.0f;
                                    emitBox(Vec3(0.0f, 0.0f, 0.0f), Vec3(1.0f, h, 1.0f));
                                    break;
                                }
                                case BlockShape::FencePost: {
                                    emitBox(Vec3(0.375f, 0.0f, 0.375f), Vec3(0.625f, 1.0f, 0.625f));
                                    auto connects = [&](int nlx, int nly, int nlz) {
                                        const BlockDef* nd = getDefFast(getBlockFast(nlx, nly, nlz));
                                        return nd && (nd->opaque || nd->shape == BlockShape::FencePost);
                                    };
                                    if (connects(lx + 1, ly, lz)) emitBox(Vec3(0.625f, 0.375f, 0.4375f), Vec3(1.0f, 0.875f, 0.5625f));
                                    if (connects(lx - 1, ly, lz)) emitBox(Vec3(0.0f, 0.375f, 0.4375f), Vec3(0.375f, 0.875f, 0.5625f));
                                    if (connects(lx, ly, lz + 1)) emitBox(Vec3(0.4375f, 0.375f, 0.625f), Vec3(0.5625f, 0.875f, 1.0f));
                                    if (connects(lx, ly, lz - 1)) emitBox(Vec3(0.4375f, 0.375f, 0.0f), Vec3(0.5625f, 0.875f, 0.375f));
                                    break;
                                }
                                case BlockShape::CustomBox: {
                                    const Vec3 bMin = def->customBounds.valid ? def->customBounds.min : Vec3(0.0f);
                                    const Vec3 bMax = def->customBounds.valid ? def->customBounds.max : Vec3(1.0f);
                                    emitBox(bMin, bMax);
                                    break;
                                }
                                default:
                                    break;
                            }
                            continue;
                        }

                        // 预计算流体四角插值高度（使水/岩浆流呈光滑斜面，消除侧面突兀竖墙）
                        float liqH00 = 1.0f, liqH10 = 1.0f, liqH11 = 1.0f, liqH01 = 1.0f;
                        if (def->liquid) {
                            liqH00 = computeLiquidCornerHeight(lx, ly, lz, 0, 0, id);
                            liqH10 = computeLiquidCornerHeight(lx, ly, lz, 1, 0, id);
                            liqH11 = computeLiquidCornerHeight(lx, ly, lz, 1, 1, id);
                            liqH01 = computeLiquidCornerHeight(lx, ly, lz, 0, 1, id);
                        }

                        // 标准全立方体：保留每个像素瓷砖的独立四边形（适配 2D 纹理图集与顶角平滑 AO）
                        for (int fi = 0; fi < 6; ++fi) {
                            const FaceBasis& fb = faces[fi];
                            const int nlx = lx + fb.iNormal.x;
                            const int nly = ly + fb.iNormal.y;
                            const int nlz = lz + fb.iNormal.z;
                            const BlockId nId = getBlockFast(nlx, nly, nlz);
                            const BlockDef* nDef = getDefFast(nId);

                            if (def->liquid) {
                                if (nId == id) continue;
                                if (fi == 2) {
                                    if (nDef && nDef->solid && !nDef->opaque) continue;
                                    if (nDef && nDef->opaque && std::min(std::min(liqH00, liqH10), std::min(liqH11, liqH01)) >= 0.98f) {
                                        continue;
                                    }
                                } else {
                                    if (fi != 3) {
                                        const VoxelChunk* nbrCh = nullptr;
                                        int dummyX = 0, dummyZ = 0;
                                        if (!resolveCell(nlx, nly, nlz, nbrCh, dummyX, dummyZ)) {
                                            continue; // 远景未加载区块边界不生成悬空蓝色水墙
                                        }
                                    }
                                    if (nDef && (nDef->opaque || nDef->solid)) continue;
                                }
                            } else {
                                if (nDef && nDef->opaque) continue;
                                if (nId == id && !def->opaque) continue;
                            }

                            const std::uint16_t tile = def->faceTiles[static_cast<std::size_t>(fi)];
                            const int col = static_cast<int>(tile) % m_atlasCols;
                            const int row = static_cast<int>(tile) / m_atlasCols;
                            const Vec2 uvMin(col * invCols + padU, row * invRows + padV);
                            const Vec2 uvMax((col + 1) * invCols - padU, (row + 1) * invRows - padV);

                            const std::uint32_t tintType = getTintType(fi);
                            // 每个暴露面只查询一次外部空气格的双通道光照
                            const std::uint8_t sunU8 = getSunFast(nlx, nly, nlz);
                            const std::uint8_t blkU8 = getBlkFast(nlx, nly, nlz);
                            const UVec4 faceJoints(sunU8, blkU8, tintType, 0u);

                            if (def->liquid) {
                                if (fi == 2 &&
                                    std::abs(liqH00 - liqH10) < 1e-4f &&
                                    std::abs(liqH00 - liqH11) < 1e-4f &&
                                    std::abs(liqH00 - liqH01) < 1e-4f) {
                                    FlatLiqCell& fc = flatLiq[static_cast<std::size_t>(lz * 16 + lx)];
                                    fc.id = id;
                                    fc.h = liqH00;
                                    fc.sun = sunU8;
                                    fc.blk = blkU8;
                                    fc.tintType = tintType;
                                    fc.isHighEmissive = isHighEmissive;
                                    fc.tile = tile;
                                    fc.col = (def->lightEmission > 0) ? Vec4(1.0f) : Vec4(Vec3(fb.shade), 1.0f);
                                    fc.active = true;
                                    anyFlatLiq = true;
                                    continue;
                                }
                                const float fy = static_cast<float>(ly);
                                const float fx = static_cast<float>(lx);
                                const float fz = static_cast<float>(lz);
                                Vec3 v0, v1, v2, v3;
                                Vec3 faceN = fb.normal;
                                switch (fi) {
                                    case 2: // +Y
                                        v0 = Vec3(fx,        fy + liqH01, fz + 1.0f);
                                        v1 = Vec3(fx + 1.0f, fy + liqH11, fz + 1.0f);
                                        v2 = Vec3(fx + 1.0f, fy + liqH10, fz);
                                        v3 = Vec3(fx,        fy + liqH00, fz);
                                        {
                                            const Vec3 crossN = glm::cross(v1 - v0, v2 - v0);
                                            const float len = glm::length(crossN);
                                            faceN = (len > 1e-4f) ? (crossN / len) : Vec3(0.0f, 1.0f, 0.0f);
                                        }
                                        break;
                                    case 0: // +X
                                        v0 = Vec3(fx + 1.0f, fy,          fz + 1.0f);
                                        v1 = Vec3(fx + 1.0f, fy,          fz);
                                        v2 = Vec3(fx + 1.0f, fy + liqH10, fz);
                                        v3 = Vec3(fx + 1.0f, fy + liqH11, fz + 1.0f);
                                        break;
                                    case 1: // -X
                                        v0 = Vec3(fx, fy,          fz);
                                        v1 = Vec3(fx, fy,          fz + 1.0f);
                                        v2 = Vec3(fx, fy + liqH01, fz + 1.0f);
                                        v3 = Vec3(fx, fy + liqH00, fz);
                                        break;
                                    case 4: // +Z
                                        v0 = Vec3(fx,        fy,          fz + 1.0f);
                                        v1 = Vec3(fx + 1.0f, fy,          fz + 1.0f);
                                        v2 = Vec3(fx + 1.0f, fy + liqH11, fz + 1.0f);
                                        v3 = Vec3(fx,        fy + liqH01, fz + 1.0f);
                                        break;
                                    case 5: // -Z
                                        v0 = Vec3(fx + 1.0f, fy,          fz);
                                        v1 = Vec3(fx,        fy,          fz);
                                        v2 = Vec3(fx,        fy + liqH00, fz);
                                        v3 = Vec3(fx + 1.0f, fy + liqH10, fz);
                                        break;
                                    default: // -Y
                                        v0 = blockOrigin + Vec3(0.0f, 0.0f, 0.0f);
                                        v1 = blockOrigin + Vec3(1.0f, 0.0f, 0.0f);
                                        v2 = blockOrigin + Vec3(1.0f, 0.0f, 1.0f);
                                        v3 = blockOrigin + Vec3(0.0f, 0.0f, 1.0f);
                                        break;
                                }

                                if (def->lightEmission > 0) {
                                    const Vec4 cFull(1.0f);
                                    AppendVertexAOQuad(
                                        *dstV, *dstI,
                                        v0, v1, v2, v3,
                                        faceN, fb.right, uvMin, uvMax,
                                        cFull, cFull, cFull, cFull,
                                        1.0f, 1.0f, 1.0f, 1.0f, faceJoints
                                    );
                                } else {
                                    const Vec4 cLiq(Vec3(fb.shade), 1.0f);
                                    AppendVertexAOQuad(
                                        *dstV, *dstI,
                                        v0, v1, v2, v3,
                                        faceN, fb.right, uvMin, uvMax,
                                        cLiq, cLiq, cLiq, cLiq,
                                        1.0f, 1.0f, 1.0f, 1.0f, faceJoints
                                    );
                                }
                                continue;
                            }

                            const Vec3 faceCenter = blockCenter + fb.normal * 0.5f;
                            const Vec3 hr = fb.right * 0.5f;
                            const Vec3 hu = fb.up * 0.5f;

                            if (def->lightEmission > 0) {
                                const Vec4 cFull(1.0f);
                                AppendVertexAOQuad(
                                    *dstV, *dstI,
                                    faceCenter - hr - hu, faceCenter + hr - hu,
                                    faceCenter + hr + hu, faceCenter - hr + hu,
                                    fb.normal, fb.right, uvMin, uvMax,
                                    cFull, cFull, cFull, cFull,
                                    1.0f, 1.0f, 1.0f, 1.0f, faceJoints
                                );
                            } else {
                                const float sun = static_cast<float>(sunU8) / 15.0f;
                                const float blk = static_cast<float>(blkU8) / 15.0f;
                                const float baseLight = std::max(0.16f + 0.84f * sun, blk);
                                constexpr float kAoTable[4] = {0.42f, 0.62f, 0.80f, 1.00f};

                                auto cornerAo = [&](int sR, int sU, float& outLum) -> Vec4 {
                                    const int s1 = isOpaqueFast(nlx + fb.iRight.x * sR, nly + fb.iRight.y * sR, nlz + fb.iRight.z * sR) ? 1 : 0;
                                    const int s2 = isOpaqueFast(nlx + fb.iUp.x * sU,    nly + fb.iUp.y * sU,    nlz + fb.iUp.z * sU) ? 1 : 0;
                                    const int cn = isOpaqueFast(nlx + fb.iRight.x * sR + fb.iUp.x * sU,
                                                                nly + fb.iRight.y * sR + fb.iUp.y * sU,
                                                                nlz + fb.iRight.z * sR + fb.iUp.z * sU) ? 1 : 0;
                                    const int aoLevel = (s1 && s2) ? 0 : (3 - (s1 + s2 + cn));
                                    const float ao = kAoTable[aoLevel];
                                    outLum = ao * baseLight;
                                    return Vec4(Vec3(ao * fb.shade), 1.0f) * def->tint;
                                };

                                float l0 = 1.0f, l1 = 1.0f, l2 = 1.0f, l3 = 1.0f;
                                const Vec4 c0 = cornerAo(-1, -1, l0);
                                const Vec4 c1 = cornerAo( 1, -1, l1);
                                const Vec4 c2 = cornerAo( 1,  1, l2);
                                const Vec4 c3 = cornerAo(-1,  1, l3);

                                AppendVertexAOQuad(
                                    *dstV, *dstI,
                                    faceCenter - hr - hu, faceCenter + hr - hu,
                                    faceCenter + hr + hu, faceCenter - hr + hu,
                                    fb.normal, fb.right, uvMin, uvMax,
                                    c0, c1, c2, c3, l0, l1, l2, l3, faceJoints
                                );
                            }
                        }
                    }
                }

                // 同层平齐水面/岩浆顶面 2D 贪心合面：消除 1×1 格网接缝与区块内部水体锯齿
                if (anyFlatLiq) {
                    auto sameFlat = [](const FlatLiqCell& a, const FlatLiqCell& b) noexcept {
                        return b.active && b.id == a.id && std::abs(b.h - a.h) < 1e-4f &&
                               b.sun == a.sun && b.blk == a.blk && b.tintType == a.tintType &&
                               b.isHighEmissive == a.isHighEmissive;
                    };
                    const FaceBasis& fbTop = faces[2];
                    for (int z0 = 0; z0 < 16; ++z0) {
                        for (int x0 = 0; x0 < 16; ++x0) {
                            const FlatLiqCell baseCell = flatLiq[static_cast<std::size_t>(z0 * 16 + x0)];
                            if (!baseCell.active) continue;

                            int w = 1;
                            while (x0 + w < 16 && sameFlat(baseCell, flatLiq[static_cast<std::size_t>(z0 * 16 + x0 + w)])) {
                                ++w;
                            }
                            int d = 1;
                            while (z0 + d < 16) {
                                bool rowOk = true;
                                for (int k = 0; k < w; ++k) {
                                    if (!sameFlat(baseCell, flatLiq[static_cast<std::size_t>((z0 + d) * 16 + x0 + k)])) {
                                        rowOk = false;
                                        break;
                                    }
                                }
                                if (!rowOk) break;
                                ++d;
                            }
                            for (int dz = 0; dz < d; ++dz) {
                                for (int dx = 0; dx < w; ++dx) {
                                    flatLiq[static_cast<std::size_t>((z0 + dz) * 16 + x0 + dx)].active = false;
                                }
                            }

                            const int col = static_cast<int>(baseCell.tile) % m_atlasCols;
                            const int row = static_cast<int>(baseCell.tile) / m_atlasCols;
                            const Vec2 uvMin(col * invCols + padU, row * invRows + padV);
                            const Vec2 uvMax((col + 1) * invCols - padU, (row + 1) * invRows - padV);
                            const UVec4 faceJoints(baseCell.sun, baseCell.blk, baseCell.tintType, 0u);
                            const float yTop = static_cast<float>(ly) + baseCell.h;
                            const float fx0 = static_cast<float>(x0);
                            const float fz0 = static_cast<float>(z0);
                            const float fw = static_cast<float>(w);
                            const float fd = static_cast<float>(d);

                            std::vector<VoxelSectionVertex>& liqV = baseCell.isHighEmissive ? slice.emissiveVerts : slice.liquidVerts;
                            std::vector<std::uint32_t>& liqI = baseCell.isHighEmissive ? slice.emissiveIndices : slice.liquidIndices;
                            AppendVertexAOQuad(
                                liqV, liqI,
                                Vec3(fx0,      yTop, fz0 + fd),
                                Vec3(fx0 + fw, yTop, fz0 + fd),
                                Vec3(fx0 + fw, yTop, fz0),
                                Vec3(fx0,      yTop, fz0),
                                fbTop.normal, fbTop.right, uvMin, uvMax,
                                baseCell.col, baseCell.col, baseCell.col, baseCell.col,
                                1.0f, 1.0f, 1.0f, 1.0f, faceJoints
                            );
                        }
                    }
                }
            }

            slice.opaqueVerts.shrink_to_fit(); slice.opaqueIndices.shrink_to_fit();
            slice.cutoutVerts.shrink_to_fit(); slice.cutoutIndices.shrink_to_fit();
            slice.liquidVerts.shrink_to_fit(); slice.liquidIndices.shrink_to_fit();
            slice.emissiveVerts.shrink_to_fit(); slice.emissiveIndices.shrink_to_fit();
            slice.collisionExtraVerts.shrink_to_fit(); slice.collisionExtraIndices.shrink_to_fit();
            slice.builtWithCutout = true;
            slice.builtWithEmissive = true;
            slice.valid = true;
        }

        if (slice.hasAnyBlock) {
            minActiveY = std::min(minActiveY, static_cast<int>(slice.minY));
            maxActiveY = std::max(maxActiveY, static_cast<int>(slice.maxY));
        }
    }

    // 预估容量并拼接所有已缓存 Section 切片（4 参重载未传 outCutout/outEmissive 时并入 outOpaque，不破坏缓存）
    std::size_t opV = 0, opI = 0, liqV = 0, liqI = 0, cutV = 0, cutI = 0, emV = 0, emI = 0, colV = 0, colI = 0;
    for (int sec = 0; sec < VoxelChunk::kSectionCount; ++sec) {
        const SectionMeshSlice& s = ch->sectionCache[static_cast<std::size_t>(sec)];
        if (!s.hasAnyBlock) continue;
        opV += s.opaqueVerts.size();     opI += s.opaqueIndices.size();
        liqV += s.liquidVerts.size();    liqI += s.liquidIndices.size();
        cutV += s.cutoutVerts.size();    cutI += s.cutoutIndices.size();
        emV += s.emissiveVerts.size();   emI += s.emissiveIndices.size();
        colV += s.collisionExtraVerts.size(); colI += s.collisionExtraIndices.size();
    }
    const std::size_t extraOpV = (outCutout ? 0u : cutV) + (outEmissive ? 0u : emV);
    const std::size_t extraOpI = (outCutout ? 0u : cutI) + (outEmissive ? 0u : emI);
    outOpaque.vertices.reserve(opV + extraOpV); outOpaque.indices.reserve(opI + extraOpI);
    outLiquid.vertices.reserve(liqV); outLiquid.indices.reserve(liqI);
    if (outCutout) { outCutout->vertices.reserve(cutV); outCutout->indices.reserve(cutI); }
    if (outEmissive) { outEmissive->vertices.reserve(emV); outEmissive->indices.reserve(emI); }
    if (outCollision && colV > 0) { outCollision->vertices.reserve(colV); outCollision->indices.reserve(colI); }

    for (int sec = 0; sec < VoxelChunk::kSectionCount; ++sec) {
        const SectionMeshSlice& s = ch->sectionCache[static_cast<std::size_t>(sec)];
        if (!s.hasAnyBlock) continue;
        AppendMeshSlice(outOpaque, s.opaqueVerts, s.opaqueIndices);
        AppendMeshSlice(outLiquid, s.liquidVerts, s.liquidIndices);
        if (outCutout) AppendMeshSlice(*outCutout, s.cutoutVerts, s.cutoutIndices);
        else AppendMeshSlice(outOpaque, s.cutoutVerts, s.cutoutIndices);
        if (outEmissive) AppendMeshSlice(*outEmissive, s.emissiveVerts, s.emissiveIndices);
        else AppendMeshSlice(outOpaque, s.emissiveVerts, s.emissiveIndices);
        if (outCollision) AppendMeshSlice(*outCollision, s.collisionExtraVerts, s.collisionExtraIndices);
    }

    // 物理碰撞网格 2D 贪心合面（仅针对实心 FullCube，将 Jolt 三角形数降低 80%~95%）
    if (outCollision && minActiveY <= maxActiveY) {
        auto isSolidFullCubeLocal = [&](int lx, int ly, int lz) noexcept -> bool {
            const BlockDef* d = getDefFast(ch->GetBlock(lx, ly, lz));
            return d && d->solid && d->shape == BlockShape::FullCube;
        };
        auto isOpaqueOrSolidNeighbor = [&](int lx, int ly, int lz) noexcept -> bool {
            const BlockDef* d = getDefFast(getBlockFast(lx, ly, lz));
            return d && (d->opaque || (d->solid && d->shape == BlockShape::FullCube));
        };

        for (int fi = 0; fi < 6; ++fi) {
            const FaceBasis& fb = faces[fi];
            const int axis = (fi < 2) ? 0 : ((fi < 4) ? 1 : 2);
            const int dMin = (axis == 1) ? minActiveY : 0;
            const int dMax = (axis == 1) ? maxActiveY : 15;
            constexpr int uSize = 16;
            const int vMin = (axis == 1) ? 0 : minActiveY;
            const int vMax = (axis == 1) ? 15 : maxActiveY;
            const int vSpan = vMax - vMin + 1;
            std::vector<std::uint8_t> mask(static_cast<std::size_t>(uSize * vSpan), 0);

            for (int slice = dMin; slice <= dMax; ++slice) {
                std::fill(mask.begin(), mask.end(), static_cast<std::uint8_t>(0));
                for (int v = 0; v < vSpan; ++v) {
                    const int coordV = vMin + v;
                    if (axis != 1 && ch->GetSectionBlockCount(coordV / VoxelChunk::kSectionHeight) == 0) continue;
                    if (axis == 1 && ch->GetSectionBlockCount(slice / VoxelChunk::kSectionHeight) == 0) break;
                    for (int u = 0; u < uSize; ++u) {
                        int lx = 0, ly = 0, lz = 0;
                        if (axis == 0) { lx = slice; ly = coordV; lz = u; }
                        else if (axis == 1) { ly = slice; lz = coordV; lx = u; }
                        else { lz = slice; ly = coordV; lx = u; }

                        if (!isSolidFullCubeLocal(lx, ly, lz)) continue;
                        if (isOpaqueOrSolidNeighbor(lx + fb.iNormal.x, ly + fb.iNormal.y, lz + fb.iNormal.z)) continue;
                        mask[static_cast<std::size_t>(v * uSize + u)] = 1;
                    }
                }

                for (int v = 0; v < vSpan; ++v) {
                    for (int u = 0; u < uSize; ) {
                        if (!mask[static_cast<std::size_t>(v * uSize + u)]) { ++u; continue; }
                        int w = 1;
                        while (u + w < uSize && mask[static_cast<std::size_t>(v * uSize + u + w)]) ++w;
                        int h = 1;
                        while (v + h < vSpan) {
                            bool ok = true;
                            for (int k = 0; k < w; ++k) {
                                if (!mask[static_cast<std::size_t>((v + h) * uSize + u + k)]) { ok = false; break; }
                            }
                            if (!ok) break;
                            ++h;
                        }
                        for (int dy = 0; dy < h; ++dy) {
                            for (int dx = 0; dx < w; ++dx) {
                                mask[static_cast<std::size_t>((v + dy) * uSize + u + dx)] = 0;
                            }
                        }

                        Vec3 p0{}, p1{}, p2{}, p3{};
                        if (fi == 0) {
                            const float fx = static_cast<float>(slice + 1);
                            const float fy0 = static_cast<float>(vMin + v), fy1 = static_cast<float>(vMin + v + h);
                            const float fz0 = static_cast<float>(u), fz1 = static_cast<float>(u + w);
                            p0 = Vec3(fx, fy0, fz1); p1 = Vec3(fx, fy0, fz0); p2 = Vec3(fx, fy1, fz0); p3 = Vec3(fx, fy1, fz1);
                        } else if (fi == 1) {
                            const float fx = static_cast<float>(slice);
                            const float fy0 = static_cast<float>(vMin + v), fy1 = static_cast<float>(vMin + v + h);
                            const float fz0 = static_cast<float>(u), fz1 = static_cast<float>(u + w);
                            p0 = Vec3(fx, fy0, fz0); p1 = Vec3(fx, fy0, fz1); p2 = Vec3(fx, fy1, fz1); p3 = Vec3(fx, fy1, fz0);
                        } else if (fi == 2) {
                            const float fy = static_cast<float>(slice + 1);
                            const float fx0 = static_cast<float>(u), fx1 = static_cast<float>(u + w);
                            const float fz0 = static_cast<float>(vMin + v), fz1 = static_cast<float>(vMin + v + h);
                            p0 = Vec3(fx0, fy, fz1); p1 = Vec3(fx1, fy, fz1); p2 = Vec3(fx1, fy, fz0); p3 = Vec3(fx0, fy, fz0);
                        } else if (fi == 3) {
                            const float fy = static_cast<float>(slice);
                            const float fx0 = static_cast<float>(u), fx1 = static_cast<float>(u + w);
                            const float fz0 = static_cast<float>(vMin + v), fz1 = static_cast<float>(vMin + v + h);
                            p0 = Vec3(fx0, fy, fz0); p1 = Vec3(fx1, fy, fz0); p2 = Vec3(fx1, fy, fz1); p3 = Vec3(fx0, fy, fz1);
                        } else if (fi == 4) {
                            const float fz = static_cast<float>(slice + 1);
                            const float fx0 = static_cast<float>(u), fx1 = static_cast<float>(u + w);
                            const float fy0 = static_cast<float>(vMin + v), fy1 = static_cast<float>(vMin + v + h);
                            p0 = Vec3(fx0, fy0, fz); p1 = Vec3(fx1, fy0, fz); p2 = Vec3(fx1, fy1, fz); p3 = Vec3(fx0, fy1, fz);
                        } else {
                            const float fz = static_cast<float>(slice);
                            const float fx0 = static_cast<float>(u), fx1 = static_cast<float>(u + w);
                            const float fy0 = static_cast<float>(vMin + v), fy1 = static_cast<float>(vMin + v + h);
                            p0 = Vec3(fx1, fy0, fz); p1 = Vec3(fx0, fy0, fz); p2 = Vec3(fx0, fy1, fz); p3 = Vec3(fx1, fy1, fz);
                        }
                        AppendCollisionQuad(
                            outCollision->vertices, outCollision->indices,
                            p0, p1, p2, p3,
                            fb.normal, fb.right
                        );
                        u += w;
                    }
                }
            }
        }
    }

    outOpaque.RecomputeBounds();
    outLiquid.RecomputeBounds();
    if (outCutout) outCutout->RecomputeBounds();
    if (outCollision) outCollision->RecomputeBounds();
    if (outEmissive) outEmissive->RecomputeBounds();
}

void VoxelWorld::SetWorldOriginOffset(const Vec3& offset, World* ecsWorld) {
    SetWorldOriginOffsetD(glm::dvec3(offset), ecsWorld);
}

void VoxelWorld::SetWorldOriginOffsetD(const glm::dvec3& offset, World* ecsWorld) {
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    const glm::dvec3 delta = offset - m_worldOriginOffset;
    if (glm::length2(delta) < 1e-12) return;
    m_worldOriginOffset = offset;
    m_worldOriginOffsetF = Vec3(
        static_cast<float>(m_worldOriginOffset.x),
        static_cast<float>(m_worldOriginOffset.y),
        static_cast<float>(m_worldOriginOffset.z)
    );
    if (!ecsWorld) return;
    for (auto& kv : CurrentDim().chunks) {
        VoxelChunk& ch = *kv.second;
        const Vec3 origin(
            static_cast<float>(static_cast<double>(ch.cx * VoxelChunk::kSizeX) - m_worldOriginOffset.x),
            static_cast<float>(-m_worldOriginOffset.y),
            static_cast<float>(static_cast<double>(ch.cz * VoxelChunk::kSizeZ) - m_worldOriginOffset.z)
        );
        for (Entity e : {ch.opaqueEntity, ch.cutoutEntity, ch.liquidEntity, ch.emissiveEntity}) {
            if (!e.IsNull() && ecsWorld->IsAlive(e)) {
                if (auto* tf = ecsWorld->GetComponent<TransformComponent>(e)) {
                    tf->position = origin;
                    tf->dirty = true;
                }
            }
        }
    }
}

void VoxelWorld::SyncToWorld(
    World& world,
    AssetManager& assets,
    SceneRenderer* renderer,
    PhysicsWorld* physics,
    int maxChunksPerFrame,
    const Vec3* priorityPos
) {
    if (renderer) {
        auto& rs = renderer->GetSettings();
        rs.skyLightMultiplier = m_skyLightMultiplier;
        rs.voxelGrassTint = m_grassTint;
        rs.voxelLeavesTint = m_leavesTint;
    }

    std::vector<VoxelChunk*> dirtyChunks;
    dirtyChunks.reserve(CurrentDim().chunks.size());
    for (auto& kv : CurrentDim().chunks) {
        if (kv.second->meshDirty) {
            dirtyChunks.push_back(kv.second.get());
        }
    }
    if (dirtyChunks.empty()) return;

    if (maxChunksPerFrame > 0 && static_cast<int>(dirtyChunks.size()) > maxChunksPerFrame) {
        const Vec3 refPos = priorityPos ? *priorityPos : Vec3(0.0f);
        auto distFn = [&](const VoxelChunk* c) -> float {
            const double x = static_cast<double>(c->cx * VoxelChunk::kSizeX + 8) - m_worldOriginOffset.x - static_cast<double>(refPos.x);
            const double z = static_cast<double>(c->cz * VoxelChunk::kSizeZ + 8) - m_worldOriginOffset.z - static_cast<double>(refPos.z);
            return static_cast<float>(x * x + z * z);
        };
        auto nth = dirtyChunks.begin() + static_cast<std::ptrdiff_t>(maxChunksPerFrame);
        std::nth_element(dirtyChunks.begin(), nth, dirtyChunks.end(), [&](const VoxelChunk* a, const VoxelChunk* b) {
            return distFn(a) < distFn(b);
        });
        dirtyChunks.resize(static_cast<std::size_t>(maxChunksPerFrame));
    }

    m_cleanupAssets = &assets;
    if (renderer) m_cleanupRenderer = renderer;

    struct BuiltChunkMeshes {
        VoxelChunk* ch = nullptr;
        MeshData opaqueMesh;
        MeshData liquidMesh;
        MeshData cutoutMesh;
        MeshData collisionMesh;
        MeshData emissiveMesh;
        std::shared_ptr<void> builtCompoundShape;
        bool builtCollision = false;
    };

    const bool buildPhysicsShapesInWorker = (physics != nullptr);
    constexpr std::size_t kWaveSize = 8u;
    for (std::size_t waveStart = 0; waveStart < dirtyChunks.size(); waveStart += kWaveSize) {
        const std::size_t waveCount = std::min(kWaveSize, dirtyChunks.size() - waveStart);
        std::vector<BuiltChunkMeshes> built(waveCount);
        for (std::size_t i = 0; i < waveCount; ++i) {
            VoxelChunk* ch = dirtyChunks[waveStart + i];
            built[i].ch = ch;
            const bool missingEntity = ch->opaqueEntity.IsNull() || !world.IsAlive(ch->opaqueEntity);
            built[i].builtCollision = ch->collisionDirty
                || (ch->hasCollision && (missingEntity || (physics && !world.HasComponent<ColliderComponent>(ch->opaqueEntity))));
        }

        auto buildOne = [&](std::size_t i) {
            auto& b = built[i];
            RebuildChunkMeshes(
                b.ch->cx, b.ch->cz,
                b.opaqueMesh, b.liquidMesh, &b.cutoutMesh,
                b.builtCollision ? &b.collisionMesh : nullptr,
                &b.emissiveMesh
            );
            if (buildPhysicsShapesInWorker && b.builtCollision && !b.collisionMesh.indices.empty()) {
                std::vector<CollisionSectionData> secs(1);
                secs[0].vertices.reserve(b.collisionMesh.vertices.size());
                for (const auto& v : b.collisionMesh.vertices) {
                    secs[0].vertices.push_back(v.position);
                }
                secs[0].indices = b.collisionMesh.indices;
                b.builtCompoundShape = PhysicsWorld::BuildCompoundMeshShapeOpaque(secs);
            }
        };

        if (waveCount >= 2) {
            JobSystem::Instance().ParallelFor(waveCount, 1, [&](std::size_t begin, std::size_t end) {
                for (std::size_t idx = begin; idx < end; ++idx) {
                    buildOne(idx);
                }
            });
        } else {
            buildOne(0);
        }

        for (auto& item : built) {
        VoxelChunk& ch = *item.ch;
        MeshData& opaqueMesh = item.opaqueMesh;
        MeshData& liquidMesh = item.liquidMesh;
        MeshData& cutoutMesh = item.cutoutMesh;
        MeshData& collisionMesh = item.collisionMesh;
        MeshData& emissiveMesh = item.emissiveMesh;

        const std::string tagBase = std::to_string(m_currentDimension) + "_" + std::to_string(ch.cx) + "_" + std::to_string(ch.cz);
        const std::string opaqueKey = "voxel_chunk://" + tagBase + "_opaque";
        const std::string cutoutKey = "voxel_chunk://" + tagBase + "_cutout";
        const std::string liquidKey = "voxel_chunk://" + tagBase + "_liquid";
        const std::string emissiveKey = "voxel_chunk://" + tagBase + "_emissive";
        const std::string collisionKey = "voxel_chunk://" + tagBase + "_collision";
        const Vec3 chunkOrigin(
            static_cast<float>(static_cast<double>(ch.cx * VoxelChunk::kSizeX) - m_worldOriginOffset.x),
            static_cast<float>(-m_worldOriginOffset.y),
            static_cast<float>(static_cast<double>(ch.cz * VoxelChunk::kSizeZ) - m_worldOriginOffset.z)
        );

        auto setupMaterial = [&](PbrMaterialData& mat, bool isLiquid, bool isCutout, bool isEmissive = false) {
            mat.name = isEmissive ? "VoxelEmissiveMat" : (isLiquid ? "VoxelWaterMat" : (isCutout ? "VoxelCutoutMat" : "VoxelOpaqueMat"));
            const bool realisticLiq = isLiquid && m_realisticWater;
            mat.baseColorTexture = realisticLiq ? std::string{} : m_atlasTextureKey;
            mat.normalTexture = (isLiquid || isEmissive) ? std::string{} : m_atlasNormalKey;
            mat.normalScale = m_atlasNormalScale;
            mat.emissiveTexture = isEmissive ? m_atlasTextureKey : std::string{};
            mat.emissiveFactor = isEmissive ? Vec3(1.85f, 1.35f, 0.85f) : Vec3(0.0f);
            mat.nearestFilter = !realisticLiq;
            mat.voxelDynamicLighting = true;
            mat.metallicFactor = 0.0f;
            mat.roughnessFactor = isLiquid ? 0.08f : (isEmissive ? 0.65f : m_atlasRoughness);
            mat.alphaMode = isLiquid ? AlphaMode::Blend : ((isCutout || isEmissive) ? AlphaMode::Mask : AlphaMode::Opaque);
            mat.alphaCutoff = 0.5f;
            mat.doubleSided = isCutout || isEmissive || realisticLiq;
            if (realisticLiq) {
                mat.shadingModel = ShadingModel::Water;
                mat.waterWaveScale = 1.25f;
                mat.waterWaveSpeed = 1.05f;
                mat.baseColorFactor = Vec4(0.10f, 0.48f, 0.64f, 0.86f);
            } else {
                mat.shadingModel = ShadingModel::PBR;
                mat.baseColorFactor = Vec4(1.0f);
            }
        };

        const bool hasRenderOpaque = !opaqueMesh.indices.empty();
        if (item.builtCollision) {
            ch.hasCollision = !collisionMesh.indices.empty();
        }
        const bool hasCollision = item.builtCollision ? ch.hasCollision : (ch.hasCollision || (assets.GetMesh(collisionKey) != nullptr));
        if (item.builtCollision && ch.hasCollision && !item.builtCompoundShape) {
            assets.RegisterMesh(collisionKey, std::move(collisionMesh));
        }

        if (hasRenderOpaque || hasCollision) {
            if (hasRenderOpaque) {
                assets.RegisterMesh(opaqueKey, std::move(opaqueMesh));
                if (renderer) renderer->InvalidateMesh(opaqueKey);
            }

            if (ch.opaqueEntity.IsNull() || !world.IsAlive(ch.opaqueEntity)) {
                ch.opaqueEntity = world.CreateEntity("VoxelChunk_" + tagBase);
                if (auto* tag = world.GetComponent<TagComponent>(ch.opaqueEntity)) tag->tag = "Voxel";
                world.AddComponent<MeshRendererComponent>(ch.opaqueEntity);
            }
            if (auto* tf = world.GetComponent<TransformComponent>(ch.opaqueEntity)) {
                tf->position = chunkOrigin;
                tf->dirty = true;
            }
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.opaqueEntity)) {
                mr->meshPath = hasRenderOpaque ? opaqueKey : std::string{};
                mr->visible = hasRenderOpaque;
                setupMaterial(mr->material, false, false);
            }
            if (hasCollision) {
                if (!world.HasComponent<RigidBodyComponent>(ch.opaqueEntity)) {
                    auto& rb = world.AddComponent<RigidBodyComponent>(ch.opaqueEntity);
                    rb.motionType = BodyMotionType::Static;
                }
                if (!world.HasComponent<ColliderComponent>(ch.opaqueEntity)) {
                    world.AddComponent<ColliderComponent>(ch.opaqueEntity);
                }
                if (auto* col = world.GetComponent<ColliderComponent>(ch.opaqueEntity)) {
                    col->shapeType = ColliderShapeType::Mesh;
                    col->meshAssetKey = collisionKey;
                }
                if (item.builtCollision && physics) {
                    if (item.builtCompoundShape) {
                        physics->SetEntityCompoundShape(ch.opaqueEntity, chunkOrigin, item.builtCompoundShape);
                        m_hasSyncedPhysicsCollision = true;
                    } else {
                        physics->InvalidateBody(ch.opaqueEntity);
                    }
                }
            } else {
                // 无碰撞（如全是空气或仅含非实心/液体）时彻底移除碰撞组件，避免 SyncBodies 回退至视觉网格
                ch.hasCollision = false;
                assets.UnregisterMesh(collisionKey);
                if (physics) physics->InvalidateBody(ch.opaqueEntity);
                if (world.HasComponent<ColliderComponent>(ch.opaqueEntity)) {
                    world.RemoveComponent<ColliderComponent>(ch.opaqueEntity);
                }
                if (world.HasComponent<RigidBodyComponent>(ch.opaqueEntity)) {
                    world.RemoveComponent<RigidBodyComponent>(ch.opaqueEntity);
                }
            }
        } else if (!ch.opaqueEntity.IsNull() && world.IsAlive(ch.opaqueEntity)) {
            if (physics) physics->InvalidateBody(ch.opaqueEntity);
            world.DestroyEntity(ch.opaqueEntity);
            ch.opaqueEntity = Entity::Null();
        }

        if (!cutoutMesh.indices.empty()) {
            assets.RegisterMesh(cutoutKey, std::move(cutoutMesh));
            if (renderer) renderer->InvalidateMesh(cutoutKey);

            if (ch.cutoutEntity.IsNull() || !world.IsAlive(ch.cutoutEntity)) {
                ch.cutoutEntity = world.CreateEntity("VoxelCutout_" + tagBase);
                if (auto* tag = world.GetComponent<TagComponent>(ch.cutoutEntity)) tag->tag = "VoxelCutout";
                world.AddComponent<MeshRendererComponent>(ch.cutoutEntity);
            }
            if (auto* tf = world.GetComponent<TransformComponent>(ch.cutoutEntity)) {
                tf->position = chunkOrigin;
                tf->dirty = true;
            }
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.cutoutEntity)) {
                mr->meshPath = cutoutKey;
                mr->visible = true;
                setupMaterial(mr->material, false, true);
            }
        } else if (!ch.cutoutEntity.IsNull() && world.IsAlive(ch.cutoutEntity)) {
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.cutoutEntity)) {
                mr->visible = false;
            }
        }

        if (!liquidMesh.indices.empty()) {
            assets.RegisterMesh(liquidKey, std::move(liquidMesh));
            if (renderer) renderer->InvalidateMesh(liquidKey);

            if (ch.liquidEntity.IsNull() || !world.IsAlive(ch.liquidEntity)) {
                ch.liquidEntity = world.CreateEntity("VoxelWater_" + tagBase);
                if (auto* tag = world.GetComponent<TagComponent>(ch.liquidEntity)) tag->tag = "VoxelWater";
                auto& mr = world.AddComponent<MeshRendererComponent>(ch.liquidEntity);
                mr.castShadows = false;
            }
            if (auto* tf = world.GetComponent<TransformComponent>(ch.liquidEntity)) {
                tf->position = chunkOrigin;
                tf->dirty = true;
            }
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.liquidEntity)) {
                mr->meshPath = liquidKey;
                mr->visible = true;
                mr->castShadows = false;
                setupMaterial(mr->material, true, false);
            }
        } else if (!ch.liquidEntity.IsNull() && world.IsAlive(ch.liquidEntity)) {
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.liquidEntity)) {
                mr->visible = false;
            }
        }

        if (!emissiveMesh.indices.empty()) {
            assets.RegisterMesh(emissiveKey, std::move(emissiveMesh));
            if (renderer) renderer->InvalidateMesh(emissiveKey);

            if (ch.emissiveEntity.IsNull() || !world.IsAlive(ch.emissiveEntity)) {
                ch.emissiveEntity = world.CreateEntity("VoxelEmissive_" + tagBase);
                if (auto* tag = world.GetComponent<TagComponent>(ch.emissiveEntity)) tag->tag = "VoxelEmissive";
                auto& mr = world.AddComponent<MeshRendererComponent>(ch.emissiveEntity);
                mr.castShadows = false;
            }
            if (auto* tf = world.GetComponent<TransformComponent>(ch.emissiveEntity)) {
                tf->position = chunkOrigin;
                tf->dirty = true;
            }
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.emissiveEntity)) {
                mr->meshPath = emissiveKey;
                mr->visible = true;
                mr->castShadows = false;
                setupMaterial(mr->material, false, false, true);
            }
        } else if (!ch.emissiveEntity.IsNull() && world.IsAlive(ch.emissiveEntity)) {
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.emissiveEntity)) {
                mr->visible = false;
            }
        }

        ch.meshDirty = false;
        ch.sectionDirtyMask = 0;
        if (item.builtCollision) ch.collisionDirty = false;
        }
    }
}

VoxelRaycastHit VoxelWorld::Raycast(const Vec3& origin, const Vec3& direction, float maxDistance, bool hitLiquids) const {
    VoxelRaycastHit hit;
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z) ||
        !std::isfinite(direction.x) || !std::isfinite(direction.y) || !std::isfinite(direction.z) ||
        !std::isfinite(maxDistance)) {
        return hit;
    }
    const float dirLen = glm::length(direction);
    if (dirLen < 1e-6f || maxDistance <= 0.0f) return hit;
    const Vec3 dir = direction / dirLen;

    // 使用双精度将渲染空间射线起点换算回体素绝对坐标空间，避免百公里原点偏移量化误差
    const glm::dvec3 vOrigin = glm::dvec3(origin) + m_worldOriginOffset;
    int x = static_cast<int>(std::floor(vOrigin.x));
    int y = static_cast<int>(std::floor(vOrigin.y));
    int z = static_cast<int>(std::floor(vOrigin.z));

    const int stepX = (dir.x > 0.0f) ? 1 : ((dir.x < 0.0f) ? -1 : 0);
    const int stepY = (dir.y > 0.0f) ? 1 : ((dir.y < 0.0f) ? -1 : 0);
    const int stepZ = (dir.z > 0.0f) ? 1 : ((dir.z < 0.0f) ? -1 : 0);
    if (stepX < 0 && vOrigin.x == static_cast<double>(x)) --x;
    if (stepY < 0 && vOrigin.y == static_cast<double>(y)) --y;
    if (stepZ < 0 && vOrigin.z == static_cast<double>(z)) --z;

    constexpr float kInf = std::numeric_limits<float>::max();
    const float tDeltaX = (stepX != 0) ? std::fabs(1.0f / dir.x) : kInf;
    const float tDeltaY = (stepY != 0) ? std::fabs(1.0f / dir.y) : kInf;
    const float tDeltaZ = (stepZ != 0) ? std::fabs(1.0f / dir.z) : kInf;

    auto initialTMax = [](double orig, float d, int cell, int step) -> float {
        if (step == 0) return kInf;
        const double nextBoundary = static_cast<double>(cell + ((step > 0) ? 1 : 0));
        return static_cast<float>((nextBoundary - orig) / static_cast<double>(d));
    };

    float tMaxX = initialTMax(vOrigin.x, dir.x, x, stepX);
    float tMaxY = initialTMax(vOrigin.y, dir.y, y, stepY);
    float tMaxZ = initialTMax(vOrigin.z, dir.z, z, stepZ);

    float dist = 0.0f;
    IVec3 normal(0, 0, 0);

    // 游标级区块指针缓存，避免同一区块内连续步进重复查表
    int curCx = std::numeric_limits<int>::max();
    int curCz = std::numeric_limits<int>::max();
    const VoxelChunk* curCh = nullptr;
    const int maxSteps = std::max(64, static_cast<int>(std::ceil(maxDistance * 4.0f)) + 16);

    for (int iter = 0; iter < maxSteps; ++iter) {
        if (y >= 0 && y < VoxelChunk::kSizeY) {
            const int cx = kFloorDiv(x, VoxelChunk::kSizeX);
            const int cz = kFloorDiv(z, VoxelChunk::kSizeZ);
            if (cx != curCx || cz != curCz) {
                curCx = cx;
                curCz = cz;
                curCh = GetChunk(cx, cz);
            }
            if (curCh) {
                const int lx = kFloorMod(x, VoxelChunk::kSizeX);
                const int lz = kFloorMod(z, VoxelChunk::kSizeZ);
                const BlockId id = curCh->GetBlock(lx, y, lz);
                if (id != kBlockAir) {
                    const BlockDef* def = GetBlockDef(id);
                    if (def && (def->solid || (hitLiquids && def->liquid) ||
                                def->shape == BlockShape::Torch || def->shape == BlockShape::CrossPlant ||
                                def->shape == BlockShape::FlatLayer || def->shape == BlockShape::CustomBox)) {
                        hit.hit = true;
                        hit.blockPos = IVec3(x, y, z);
                        hit.faceNormal = normal;
                        hit.placePos = hit.blockPos + normal;
                        hit.blockId = id;
                        hit.meta = curCh->GetMeta(lx, y, lz);
                        hit.distance = dist;
                        hit.hitPoint = origin + dir * dist;
                        return hit;
                    }
                }
            }
        }

        if (tMaxX < tMaxY && tMaxX < tMaxZ) {
            dist = tMaxX;
            if (dist > maxDistance) break;
            x += stepX;
            tMaxX += tDeltaX;
            normal = IVec3(-stepX, 0, 0);
        } else if (tMaxY < tMaxZ) {
            dist = tMaxY;
            if (dist > maxDistance) break;
            y += stepY;
            tMaxY += tDeltaY;
            normal = IVec3(0, -stepY, 0);
        } else {
            dist = tMaxZ;
            if (dist > maxDistance) break;
            z += stepZ;
            tMaxZ += tDeltaZ;
            normal = IVec3(0, 0, -stepZ);
        }
    }
    return hit;
}

void VoxelWorld::ScheduleBlockTick(const IVec3& pos, std::uint32_t delayTicks, int priority, const std::string& tag) {
    auto& ticks = CurrentDim().scheduledTicks;
    const std::uint64_t targetTick = m_currentTick + static_cast<std::uint64_t>(std::max<std::uint32_t>(1u, delayTicks));
    auto cmp = [](const ScheduledTickEntry& a, const ScheduledTickEntry& b) noexcept {
        if (a.targetTick != b.targetTick) return a.targetTick > b.targetTick;
        return a.priority > b.priority;
    };
    for (auto& existing : ticks) {
        if (existing.pos == pos && existing.tag == tag) {
            if (targetTick < existing.targetTick) {
                existing.targetTick = targetTick;
                existing.priority = priority;
                std::make_heap(ticks.begin(), ticks.end(), cmp);
            }
            return;
        }
    }
    ticks.push_back({pos, targetTick, priority, tag});
    std::push_heap(ticks.begin(), ticks.end(), cmp);
}

bool VoxelWorld::StepFluidAt(int wx, int wy, int wz, std::vector<IVec3>* outChanged) {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return false;
    const BlockId id = GetBlock(wx, wy, wz);
    const BlockDef* def = GetBlockDef(id);
    if (!def || !def->isFluid) return false;

    std::uint16_t meta = GetBlockMeta(wx, wy, wz);
    const bool isWater = (def->fluidViscosity <= 1);
    const int maxSpread = isWater ? kWaterMaxSpread : ((m_currentDimension == -1) ? kLavaNetherMaxSpread : kLavaOverworldMaxSpread);
    bool changed = false;

    auto recordChange = [&](int x, int y, int z) {
        changed = true;
        if (outChanged) outChanged->emplace_back(x, y, z);
    };

    for (const auto& d : kDirs) {
        const int nx = wx + d[0], ny = wy + d[1], nz = wz + d[2];
        if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
        const BlockId nId = GetBlock(nx, ny, nz);
        const BlockDef* nDef = GetBlockDef(nId);
        if (nDef && nDef->isFluid && nDef->fluidViscosity != def->fluidViscosity) {
            const bool nIsLava = (nDef->fluidViscosity >= 2);
            const std::uint16_t nMeta = GetBlockMeta(nx, ny, nz);
            if (isWater && nIsLava) {
                const BlockId resultId = FluidIsSource(nMeta) ? 14 : 4;
                SetBlockState(nx, ny, nz, resultId, 0);
                recordChange(nx, ny, nz);
            } else if (!isWater && !nIsLava && d[1] == 1) {
                const BlockId resultId = FluidIsSource(meta) ? 14 : 4;
                SetBlockState(wx, wy, wz, resultId, 0);
                recordChange(wx, wy, wz);
                return true;
            }
        }
    }

    // 非源头格先校验上游支撑：无支撑则回退排空，等级变化则同步更新
    if (!FluidIsSource(meta)) {
        std::uint16_t expectedMeta = 0xFFFFu;
        if (wy + 1 < VoxelChunk::kSizeY && GetBlock(wx, wy + 1, wz) == id) {
            expectedMeta = MakeFluidMeta(0, true);
        } else {
            int minNeighborDist = 999;
            int sourceNeighbors = 0;
            for (const auto& hd : kHorizDirs) {
                const int nx = wx + hd[0];
                const int nz = wz + hd[1];
                if (GetBlock(nx, wy, nz) != id) continue;
                const std::uint16_t nMeta = GetBlockMeta(nx, wy, nz);
                if (FluidIsSource(nMeta)) ++sourceNeighbors;
                if (FluidIsFalling(nMeta)) {
                    // 半空中的瀑布柱不向侧方水平供水，仅当其下方紧邻实体或静水池时才允许侧向支撑
                    const BlockId nbId = (wy > 0) ? GetBlock(nx, wy - 1, nz) : kBlockAir;
                    const BlockDef* nbDef = GetBlockDef(nbId);
                    const bool nbResting = (nbDef && nbDef->solid)
                        || (nbId == id && !FluidIsFalling(GetBlockMeta(nx, wy - 1, nz)));
                    if (!nbResting) continue;
                }
                const int nDist = FluidIsFalling(nMeta) ? 0 : FluidDist(nMeta);
                if (nDist < minNeighborDist) minNeighborDist = nDist;
            }
            if (isWater && sourceNeighbors >= 2) {
                const BlockId bId = (wy > 0) ? GetBlock(wx, wy - 1, wz) : kBlockAir;
                const BlockDef* bDef = GetBlockDef(bId);
                if (bId == id || (bDef && bDef->solid)) {
                    expectedMeta = 0u;
                }
            }
            if (expectedMeta == 0xFFFFu && minNeighborDist < maxSpread) {
                expectedMeta = MakeFluidMeta(minNeighborDist + 1, false);
            }
        }
        if (expectedMeta == 0xFFFFu) {
            SetBlockState(wx, wy, wz, kBlockAir, 0);
            recordChange(wx, wy, wz);
            return true;
        }
        if (expectedMeta != meta) {
            const int oldDist = FluidDist(meta);
            const int newDist = FluidDist(expectedMeta);
            const bool lostFall = FluidIsFalling(meta) && !FluidIsFalling(expectedMeta);
            SetBlockMeta(wx, wy, wz, expectedMeta);
            recordChange(wx, wy, wz);
            if (newDist > oldDist || lostFall) {
                return true; // 水位下降（退水）时不再向刚清空的邻格回流
            }
            meta = expectedMeta;
        }
    }

    const int curDist = FluidIsFalling(meta) ? 0 : FluidDist(meta);

    if (wy > 0) {
        const BlockId belowId = GetBlock(wx, wy - 1, wz);
        const BlockDef* belowDef = GetBlockDef(belowId);
        const bool canFlowDown = (belowId == kBlockAir) || (belowDef && !belowDef->solid && !belowDef->isFluid);
        if (canFlowDown) {
            // 垂直下落重置水平扩散距离并置瀑布标志，从而实现下坡/悬崖无限向下流动
            SetBlockState(wx, wy - 1, wz, id, MakeFluidMeta(0, true));
            recordChange(wx, wy - 1, wz);
            return true;
        }
        // 半空中或正下方仍为下落瀑布柱时，禁止在半空水平炸开扩散
        if (belowId == id && FluidIsFalling(GetBlockMeta(wx, wy - 1, wz))) {
            return changed;
        }
        const bool resting = (belowDef && belowDef->solid)
            || (belowId == id && !FluidIsFalling(GetBlockMeta(wx, wy - 1, wz)));
        if (!resting) {
            return changed;
        }
    }

    if (curDist < maxSpread) {
        const int nextDist = curDist + 1;
        const std::uint16_t nextMeta = MakeFluidMeta(nextDist, false);
        for (const auto& hd : kHorizDirs) {
            const int nx = wx + hd[0];
            const int nz = wz + hd[1];
            const IVec2 ncc = WorldToChunk(nx, nz);
            if (!HasChunk(ncc.x, ncc.y)) continue; // 未加载区块边界禁止触发新建空区块

            const BlockId nId = GetBlock(nx, wy, nz);
            const BlockDef* nDef = GetBlockDef(nId);
            if (nId == kBlockAir || (nDef && !nDef->solid && !nDef->isFluid)) {
                std::uint16_t spawnMeta = nextMeta;
                if (isWater) {
                    int sourceNeighbors = 0;
                    for (const auto& hd2 : kHorizDirs) {
                        const BlockId adjId = GetBlock(nx + hd2[0], wy, nz + hd2[1]);
                        if (adjId == id && FluidIsSource(GetBlockMeta(nx + hd2[0], wy, nz + hd2[1]))) {
                            ++sourceNeighbors;
                        }
                    }
                    const BlockId bId = (wy > 0) ? GetBlock(nx, wy - 1, nz) : kBlockAir;
                    const BlockDef* bDef = GetBlockDef(bId);
                    if (sourceNeighbors >= 2 && (bId == id || (bDef && bDef->solid))) {
                        spawnMeta = 0u;
                    }
                }
                SetBlockState(nx, wy, nz, id, spawnMeta);
                recordChange(nx, wy, nz);
            } else if (nId == id) {
                const std::uint16_t nMeta = GetBlockMeta(nx, wy, nz);
                if (!FluidIsSource(nMeta) && !FluidIsFalling(nMeta) && FluidDist(nMeta) > nextDist) {
                    SetBlockMeta(nx, wy, nz, nextMeta);
                    recordChange(nx, wy, nz);
                }
            }
        }
    }

    return changed;
}

std::uint8_t VoxelWorld::GetRedstonePower(int wx, int wy, int wz) const {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return 0;
    const IVec2 cc = WorldToChunk(wx, wz);
    const VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch) return 0;
    return ch->GetRedstonePower(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ));
}

void VoxelWorld::UpdateRedstoneNetwork(int wx, int wy, int wz, std::vector<IVec3>* outChanged) {
    struct RsNode {
        int x = 0, y = 0, z = 0;
        std::uint8_t power = 0;
    };

    auto packPosKey = [](int x, int y, int z) noexcept -> std::uint64_t {
        const std::uint64_t ux = static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) & 0x3FFFFFFULL;
        const std::uint64_t uz = static_cast<std::uint64_t>(static_cast<std::uint32_t>(z)) & 0x3FFFFFFULL;
        const std::uint64_t uy = static_cast<std::uint64_t>(static_cast<std::uint32_t>(y)) & 0xFFFu;
        return (uy << 52) | (ux << 26) | uz;
    };

    // 1. 沿连通红石网络（线/导体/中继器/电源 + 相邻电源）做 BFS 重置，解除 24x8x24 硬边界截断
    std::vector<IVec3> bfsQ;
    std::unordered_set<std::uint64_t> visited;
    bfsQ.reserve(64);
    visited.reserve(128);
    auto enqueueSeed = [&](int x, int y, int z) {
        if (y < 0 || y >= VoxelChunk::kSizeY) return;
        const BlockDef* def = GetBlockDef(GetBlock(x, y, z));
        if (!def) return;
        if (IsRedstoneTrackedBlock(def) || GetRedstonePower(x, y, z) > 0) {
            if (visited.insert(packPosKey(x, y, z)).second) {
                bfsQ.emplace_back(x, y, z);
            }
        }
    };
    if (visited.insert(packPosKey(wx, wy, wz)).second) {
        bfsQ.emplace_back(wx, wy, wz);
    }
    for (const auto& d : kDirs) {
        enqueueSeed(wx + d[0], wy + d[1], wz + d[2]);
    }

    constexpr std::size_t kMaxRedstoneComponentNodes = 4096u;
    std::vector<RsNode> q;
    std::vector<IVec3> affected;
    q.reserve(64);
    affected.reserve(64);

    for (std::size_t head = 0; head < bfsQ.size() && bfsQ.size() < kMaxRedstoneComponentNodes; ++head) {
        const IVec3 p = bfsQ[head];
        const BlockId id = GetBlock(p.x, p.y, p.z);
        const BlockDef* def = GetBlockDef(id);
        const bool tracked = IsRedstoneTrackedBlock(def);
        if (tracked) {
            const IVec2 cc = WorldToChunk(p.x, p.z);
            if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
                const int lx = kFloorMod(p.x, VoxelChunk::kSizeX);
                const int lz = kFloorMod(p.z, VoxelChunk::kSizeZ);
                if (def->isRedstonePowerSource) {
                    const std::uint16_t m = ch->GetMeta(lx, p.y, lz);
                    const std::uint8_t emit = (m & 0x10u) ? 0 : 15;
                    if (ch->GetRedstonePower(lx, p.y, lz) != emit) {
                        ch->SetRedstonePower(lx, p.y, lz, emit);
                        ch->MarkSectionDirty(p.y);
                        if (outChanged) outChanged->push_back(p);
                    }
                    if (emit > 0) q.push_back({p.x, p.y, p.z, emit});
                } else {
                    if (ch->GetRedstonePower(lx, p.y, lz) != 0) {
                        ch->SetRedstonePower(lx, p.y, lz, 0);
                        affected.push_back(p);
                    }
                }
            }
        }
        if (tracked || (p.x == wx && p.y == wy && p.z == wz)) {
            for (const auto& d : kDirs) {
                enqueueSeed(p.x + d[0], p.y + d[1], p.z + d[2]);
            }
        }
    }

    auto setPower = [&](int x, int y, int z, std::uint8_t p) {
        const IVec2 cc = WorldToChunk(x, z);
        if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
            const int lx = kFloorMod(x, VoxelChunk::kSizeX);
            const int lz = kFloorMod(z, VoxelChunk::kSizeZ);
            ch->SetRedstonePower(lx, y, lz, p);
            ch->MarkSectionDirty(y);
            MarkChunkAndNeighborsDirty(x, z, false);
            if (outChanged) outChanged->emplace_back(x, y, z);
        }
    };

    for (std::size_t head = 0; head < q.size(); ++head) {
        const RsNode cur = q[head];
        if (cur.power <= 1) continue;

        const BlockDef* curDef = GetBlockDef(GetBlock(cur.x, cur.y, cur.z));
        if (curDef && curDef->isRedstoneRepeater) {
            const std::uint16_t m = GetBlockMeta(cur.x, cur.y, cur.z);
            const int facing = static_cast<int>(m & 0x03u);
            constexpr int kFwd[4][2] = {{0, 1}, {-1, 0}, {0, -1}, {1, 0}};
            const int dx = kFwd[facing][0];
            const int dz = kFwd[facing][1];
            const int fx = cur.x + dx;
            const int fz = cur.z + dz;
            const BlockDef* fDef = GetBlockDef(GetBlock(fx, cur.y, fz));
            if (fDef) {
                bool canReceive = (fDef->isRedstoneWire || fDef->isRedstoneConductor);
                if (fDef->isRedstoneRepeater) {
                    const int fFacing = static_cast<int>(GetBlockMeta(fx, cur.y, fz) & 0x03u);
                    canReceive = (dx == kFwd[fFacing][0] && dz == kFwd[fFacing][1]);
                }
                if (canReceive && GetRedstonePower(fx, cur.y, fz) < 15) {
                    setPower(fx, cur.y, fz, 15);
                    q.push_back({fx, cur.y, fz, 15});
                }
            }
            continue;
        }

        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const BlockDef* nd = GetBlockDef(GetBlock(nx, ny, nz));
            if (!nd) continue;

            if (nd->isRedstoneRepeater && d[1] == 0) {
                const std::uint16_t m = GetBlockMeta(nx, ny, nz);
                const int facing = static_cast<int>(m & 0x03u);
                constexpr int kFwd[4][2] = {{0, 1}, {-1, 0}, {0, -1}, {1, 0}};
                if (d[0] == kFwd[facing][0] && d[2] == kFwd[facing][1]) {
                    if (GetRedstonePower(nx, ny, nz) < 15) {
                        setPower(nx, ny, nz, 15);
                        q.push_back({nx, ny, nz, 15});
                    }
                }
            } else if (nd->isRedstoneWire || nd->isRedstoneConductor) {
                const std::uint8_t nextP = (curDef && curDef->isRedstonePowerSource)
                    ? cur.power
                    : static_cast<std::uint8_t>(cur.power - 1);
                if (GetRedstonePower(nx, ny, nz) < nextP) {
                    setPower(nx, ny, nz, nextP);
                    q.push_back({nx, ny, nz, nextP});
                }
            }
        }
    }

    for (const IVec3& p : affected) {
        if (GetRedstonePower(p.x, p.y, p.z) == 0) {
            const IVec2 cc = WorldToChunk(p.x, p.z);
            if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
                ch->MarkSectionDirty(p.y);
                MarkChunkAndNeighborsDirty(p.x, p.z, false);
            }
            if (outChanged) outChanged->push_back(p);
        }
    }
}

VoxelTickResult VoxelWorld::StepSimulationTickInternal(std::uint32_t randomTicksPerSection, bool collectRandomEvents) {
    ++m_currentTick;
    VoxelTickResult res;
    res.currentTick = m_currentTick;

    auto& dim = CurrentDim();
    auto cmp = [](const ScheduledTickEntry& a, const ScheduledTickEntry& b) noexcept {
        if (a.targetTick != b.targetTick) return a.targetTick > b.targetTick;
        return a.priority > b.priority;
    };

    int fluidProcessed = 0;
    constexpr int kMaxFluidStepsPerTick = 256;
    std::vector<ScheduledTickEntry> deferredFluids;

    while (!dim.scheduledTicks.empty() && dim.scheduledTicks.front().targetTick <= m_currentTick) {
        std::pop_heap(dim.scheduledTicks.begin(), dim.scheduledTicks.end(), cmp);
        ScheduledTickEntry entry = std::move(dim.scheduledTicks.back());
        dim.scheduledTicks.pop_back();

        if (entry.tag == "fluid" && fluidProcessed >= kMaxFluidStepsPerTick) {
            deferredFluids.push_back(std::move(entry));
            continue;
        }

        const BlockId id = GetBlock(entry.pos.x, entry.pos.y, entry.pos.z);
        const std::uint16_t meta = GetBlockMeta(entry.pos.x, entry.pos.y, entry.pos.z);
        res.scheduledEvents.push_back({entry.pos, id, meta, false, entry.tag});
        if (entry.tag == "fluid") {
            ++fluidProcessed;
            std::vector<IVec3> stepChanged;
            StepFluidAt(entry.pos.x, entry.pos.y, entry.pos.z, &stepChanged);
            for (const IVec3& cp : stepChanged) {
                res.fluidUpdated.push_back(cp);
                const BlockId cid = GetBlock(cp.x, cp.y, cp.z);
                const BlockDef* cdef = GetBlockDef(cid);
                if (cdef && cdef->isFluid) {
                    ScheduleBlockTick(cp, cdef->fluidViscosity >= 2 ? 3u : 1u, 0, "fluid");
                }
                static constexpr int kSixDirs[6][3] = {
                    {1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}
                };
                for (const auto& d : kSixDirs) {
                    const IVec3 np(cp.x + d[0], cp.y + d[1], cp.z + d[2]);
                    if (np.y < 0 || np.y >= VoxelChunk::kSizeY) continue;
                    const BlockDef* ndef = GetBlockDef(GetBlock(np.x, np.y, np.z));
                    if (ndef && ndef->isFluid) {
                        ScheduleBlockTick(np, ndef->fluidViscosity >= 2 ? 3u : 1u, 0, "fluid");
                    }
                }
            }
        } else if (entry.tag == "redstone") {
            UpdateRedstoneNetwork(entry.pos.x, entry.pos.y, entry.pos.z, &res.redstoneUpdated);
        }
    }

    for (const auto& df : deferredFluids) {
        ScheduleBlockTick(df.pos, 1u, df.priority, df.tag);
    }

    if (randomTicksPerSection > 0 && collectRandomEvents) {
        for (const auto& kv : dim.chunks) {
            const VoxelChunk& ch = *kv.second;
            const int baseX = ch.cx * VoxelChunk::kSizeX;
            const int baseZ = ch.cz * VoxelChunk::kSizeZ;
            for (int sec = 0; sec < VoxelChunk::kSectionCount; ++sec) {
                const auto& secPtr = ch.sections[static_cast<std::size_t>(sec)];
                if (!secPtr || secPtr->nonAirCount == 0) continue; // 跳过空子区块
                for (std::uint32_t k = 0; k < randomTicksPerSection; ++k) {
                    const std::uint32_t r = NextFastRand(m_randomState);
                    const int lx = static_cast<int>(r & 0x0Fu);
                    const int lz = static_cast<int>((r >> 4) & 0x0Fu);
                    const int sly = static_cast<int>((r >> 8) & 0x0Fu);
                    const BlockId id = secPtr->blocks[VoxelSection::LocalIndex(lx, sly, lz)];
                    if (id == kBlockAir) continue;
                    const int ly = sec * VoxelChunk::kSectionHeight + sly;
                    res.randomEvents.push_back({
                        IVec3(baseX + lx, ly, baseZ + lz),
                        id,
                        ch.GetMeta(lx, ly, lz),
                        true,
                        {}
                    });
                }
            }
        }
    }

    return res;
}

VoxelTickResult VoxelWorld::StepSimulationTick(std::uint32_t randomTicksPerSection) {
    return StepSimulationTickInternal(randomTicksPerSection, true);
}

VoxelStructure VoxelWorld::CaptureStructure(const IVec3& minPos, const IVec3& maxPos, const std::string& name) const {
    const IVec3 lo = glm::min(minPos, maxPos);
    const IVec3 hi = glm::max(minPos, maxPos);
    VoxelStructure st;
    st.name = name;
    st.size = (hi - lo) + IVec3(1, 1, 1);

    int curCx = std::numeric_limits<int>::max();
    int curCz = std::numeric_limits<int>::max();
    const VoxelChunk* curCh = nullptr;

    for (int y = lo.y; y <= hi.y; ++y) {
        if (y < 0 || y >= VoxelChunk::kSizeY) continue;
        for (int z = lo.z; z <= hi.z; ++z) {
            const int cz = kFloorDiv(z, VoxelChunk::kSizeZ);
            const int lz = kFloorMod(z, VoxelChunk::kSizeZ);
            for (int x = lo.x; x <= hi.x; ++x) {
                const int cx = kFloorDiv(x, VoxelChunk::kSizeX);
                if (cx != curCx || cz != curCz) {
                    curCx = cx;
                    curCz = cz;
                    curCh = GetChunk(cx, cz);
                }
                if (!curCh) continue;
                const int lx = kFloorMod(x, VoxelChunk::kSizeX);
                const BlockId id = curCh->GetBlock(lx, y, lz);
                const std::string be = curCh->blockEntities
                    ? curCh->FindBlockEntityData(static_cast<std::uint32_t>(VoxelChunk::Index(lx, y, lz)))
                    : std::string{};
                if (id == kBlockAir && be.empty()) continue;
                st.cells.push_back({IVec3(x - lo.x, y - lo.y, z - lo.z), id, curCh->GetMeta(lx, y, lz), be});
            }
        }
    }
    return st;
}

void VoxelWorld::StampStructure(
    const IVec3& origin,
    const VoxelStructure& structure,
    int rotSteps90,
    bool mirrorX,
    bool mirrorZ,
    bool skipAir
) {
    const int rot = ((rotSteps90 % 4) + 4) % 4;
    const int sx = std::max(1, structure.size.x);
    const int sz = std::max(1, structure.size.z);

    BeginBulkEdit();
    for (const auto& cell : structure.cells) {
        if (skipAir && cell.blockId == kBlockAir) continue;
        int x = mirrorX ? (sx - 1 - cell.offset.x) : cell.offset.x;
        int z = mirrorZ ? (sz - 1 - cell.offset.z) : cell.offset.z;
        int rx = x, rz = z;
        if (rot == 1) { rx = sz - 1 - z; rz = x; }
        else if (rot == 2) { rx = sx - 1 - x; rz = sz - 1 - z; }
        else if (rot == 3) { rx = z; rz = sx - 1 - x; }

        std::uint16_t rotatedMeta = cell.meta;
        const BlockDef* def = GetBlockDef(cell.blockId);
        auto transformDirXZ = [&](int vx, int vz) -> IVec2 {
            if (mirrorX) vx = -vx;
            if (mirrorZ) vz = -vz;
            if (rot == 1) return IVec2(-vz, vx);
            if (rot == 2) return IVec2(-vx, -vz);
            if (rot == 3) return IVec2(vz, -vx);
            return IVec2(vx, vz);
        };
        if (def && (def->shape == BlockShape::Stair || def->isRedstoneRepeater)) {
            constexpr int kFacingVec[4][2] = {{0, 1}, {-1, 0}, {0, -1}, {1, 0}};
            const int f = static_cast<int>(cell.meta & 0x03u);
            const IVec2 tv = transformDirXZ(kFacingVec[f][0], kFacingVec[f][1]);
            int newF = f;
            for (int cand = 0; cand < 4; ++cand) {
                if (tv.x == kFacingVec[cand][0] && tv.y == kFacingVec[cand][1]) {
                    newF = cand;
                    break;
                }
            }
            rotatedMeta = static_cast<std::uint16_t>((cell.meta & ~0x03u) | static_cast<std::uint16_t>(newF));
        } else if (def && def->shape == BlockShape::Torch && cell.meta >= 1u && cell.meta <= 4u) {
            constexpr int kTorchVec[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
            const IVec2 tv = transformDirXZ(kTorchVec[cell.meta - 1u][0], kTorchVec[cell.meta - 1u][1]);
            for (int cand = 0; cand < 4; ++cand) {
                if (tv.x == kTorchVec[cand][0] && tv.y == kTorchVec[cand][1]) {
                    rotatedMeta = static_cast<std::uint16_t>(cand + 1);
                    break;
                }
            }
        }

        const int wx = origin.x + rx;
        const int wy = origin.y + cell.offset.y;
        const int wz = origin.z + rz;
        SetBlockState(wx, wy, wz, cell.blockId, rotatedMeta);
        if (!cell.blockEntityJson.empty()) {
            SetBlockEntityData(wx, wy, wz, cell.blockEntityJson);
        }
    }
    EndBulkEdit(true);
}

std::vector<std::uint8_t> VoxelWorld::SerializeChunkRle(int cx, int cz) const {
    std::shared_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    const VoxelChunk* ch = GetChunk(cx, cz);
    if (!ch) return {};
    return SerializeChunkRleDirect(*ch);
}

std::vector<std::uint8_t> VoxelWorld::SerializeChunkRleDirect(const VoxelChunk& chVal) const {
    const VoxelChunk* ch = &chVal;
    const int cx = ch->cx;
    const int cz = ch->cz;

    std::vector<std::uint8_t> out;
    out.reserve(512);
    auto appendPod = [&](const auto& v) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        out.insert(out.end(), p, p + sizeof(v));
    };

    bool hasMeta = false;
    for (int sec = 0; sec < VoxelChunk::kSectionCount && !hasMeta; ++sec) {
        const auto& s = ch->sections[static_cast<std::size_t>(sec)];
        if (!s || !s->meta) continue;
        for (std::uint16_t m : *s->meta) {
            if (m != 0) { hasMeta = true; break; }
        }
    }
    bool uniformBiome = true;
    const std::uint8_t b0 = ch->biomes[0];
    for (std::uint8_t b : ch->biomes) {
        if (b != b0) { uniformBiome = false; break; }
    }
    const bool hasBlockEntities = (ch->blockEntities != nullptr && !ch->blockEntities->empty());
    // flags bit3 (0x08) 表示尾部附带 4 字节 CRC32 校验码
    const std::uint8_t flags = static_cast<std::uint8_t>(
        (hasMeta ? 1u : 0u) | (uniformBiome ? 2u : 0u) | (hasBlockEntities ? 4u : 0u) | 0x08u
    );

    appendPod(kChunkMagic);
    appendPod(kChunkVersionV2);
    appendPod(static_cast<std::int32_t>(cx));
    appendPod(static_cast<std::int32_t>(cz));
    appendPod(flags);

    // 稀疏 Section 直跳式 RLE 编码（空 Section 整段以 kBlockAir 4096 计入游程）
    BlockId curId = 0;
    std::uint32_t curRun = 0;
    bool hasRun = false;
    auto pushBlockSpan = [&](BlockId id, std::uint32_t count) {
        while (count > 0) {
            if (!hasRun) {
                curId = id;
                curRun = std::min<std::uint32_t>(count, 65535u);
                hasRun = true;
                count -= curRun;
            } else if (curId == id && curRun < 65535u) {
                const std::uint32_t take = std::min<std::uint32_t>(count, 65535u - curRun);
                curRun += take;
                count -= take;
            } else {
                appendPod(curId);
                appendPod(static_cast<std::uint16_t>(curRun));
                hasRun = false;
            }
        }
    };
    for (int sec = 0; sec < VoxelChunk::kSectionCount; ++sec) {
        const auto& s = ch->sections[static_cast<std::size_t>(sec)];
        if (!s || s->nonAirCount == 0) {
            pushBlockSpan(kBlockAir, static_cast<std::uint32_t>(VoxelSection::kVolume));
        } else {
            for (BlockId id : s->blocks) {
                pushBlockSpan(id, 1u);
            }
        }
    }
    if (hasRun) {
        appendPod(curId);
        appendPod(static_cast<std::uint16_t>(curRun));
    }

    if (hasMeta) {
        std::uint16_t curMeta = 0;
        std::uint32_t metaRun = 0;
        bool hasMetaRun = false;
        auto pushMetaSpan = [&](std::uint16_t mv, std::uint32_t count) {
            while (count > 0) {
                if (!hasMetaRun) {
                    curMeta = mv;
                    metaRun = std::min<std::uint32_t>(count, 65535u);
                    hasMetaRun = true;
                    count -= metaRun;
                } else if (curMeta == mv && metaRun < 65535u) {
                    const std::uint32_t take = std::min<std::uint32_t>(count, 65535u - metaRun);
                    metaRun += take;
                    count -= take;
                } else {
                    appendPod(curMeta);
                    appendPod(static_cast<std::uint16_t>(metaRun));
                    hasMetaRun = false;
                }
            }
        };
        for (int sec = 0; sec < VoxelChunk::kSectionCount; ++sec) {
            const auto& s = ch->sections[static_cast<std::size_t>(sec)];
            if (!s || !s->meta) {
                pushMetaSpan(0u, static_cast<std::uint32_t>(VoxelSection::kVolume));
            } else {
                for (std::uint16_t mv : *s->meta) {
                    pushMetaSpan(mv, 1u);
                }
            }
        }
        if (hasMetaRun) {
            appendPod(curMeta);
            appendPod(static_cast<std::uint16_t>(metaRun));
        }
    }

    if (uniformBiome) {
        appendPod(b0);
    } else {
        out.insert(out.end(), ch->biomes.begin(), ch->biomes.end());
    }

    if (hasBlockEntities) {
        appendPod(static_cast<std::uint32_t>(ch->blockEntities->size()));
        for (const auto& kv : *ch->blockEntities) {
            appendPod(kv.first);
            appendPod(static_cast<std::uint32_t>(kv.second.size()));
            out.insert(out.end(), kv.second.begin(), kv.second.end());
        }
    }

    const std::uint32_t crc = ComputeCrc32(out.data(), out.size());
    appendPod(crc);
    return out;
}

bool VoxelWorld::DeserializeChunkRle(
    const std::uint8_t* data,
    std::size_t size,
    int* outCx,
    int* outCz,
    bool deferLighting
) {
    std::unique_lock<std::shared_mutex> chunksLock(m_chunksMutex);
    return DeserializeChunkRleUnlocked(data, size, outCx, outCz, deferLighting, false);
}

bool VoxelWorld::DeserializeChunkRleUnlocked(
    const std::uint8_t* data,
    std::size_t size,
    int* outCx,
    int* outCz,
    bool deferLighting,
    bool markModified
) {
    if (!data || size < 14) return false;
    std::size_t offset = 0;
    std::size_t payloadEnd = size;

    auto readPod = [&](auto& v) -> bool {
        if (offset + sizeof(v) > payloadEnd) return false;
        std::memcpy(&v, data + offset, sizeof(v));
        offset += sizeof(v);
        return true;
    };

    std::uint32_t magic = 0;
    std::uint16_t ver = 0;
    std::int32_t cx = 0;
    std::int32_t cz = 0;
    if (!readPod(magic) || !readPod(ver) || !readPod(cx) || !readPod(cz)) return false;
    if (magic != kChunkMagic || (ver != kChunkVersionV1 && ver != kChunkVersionV2)) return false;

    std::uint8_t flags = 0;
    if (ver == kChunkVersionV2) {
        if (!readPod(flags)) return false;
        if (flags & 0x08u) {
            if (size < offset + 4) return false;
            payloadEnd = size - 4;
            std::uint32_t expectedCrc = 0;
            std::memcpy(&expectedCrc, data + payloadEnd, 4);
            if (ComputeCrc32(data, payloadEnd) != expectedCrc) {
                return false;
            }
        }
    }

    // 事务化解析：先在临时对象完整校验解码，成功后才替换世界中的数据
    auto tempChunk = std::make_unique<VoxelChunk>();
    tempChunk->cx = cx;
    tempChunk->cz = cz;
    tempChunk->biomes.fill(0);

    const std::size_t expectedVol = (ver == kChunkVersionV1) ? (16u * 128u * 16u) : VoxelChunk::kVolume;
    std::size_t writeIdx = 0;
    while (offset < payloadEnd && writeIdx < expectedVol) {
        BlockId id = 0;
        std::uint16_t run = 0;
        if (!readPod(id) || !readPod(run)) return false;
        if (run == 0 || writeIdx + run > expectedVol) return false;
        if (id == kBlockAir) {
            writeIdx += run;
            continue;
        }
        std::uint32_t remaining = run;
        while (remaining > 0) {
            const int secIdx = static_cast<int>(writeIdx / VoxelSection::kVolume);
            const std::size_t secOff = writeIdx % VoxelSection::kVolume;
            const std::uint32_t take = static_cast<std::uint32_t>(std::min<std::size_t>(remaining, VoxelSection::kVolume - secOff));
            VoxelSection& sec = tempChunk->EnsureSection(secIdx);
            std::fill_n(sec.blocks.begin() + static_cast<std::ptrdiff_t>(secOff), take, id);
            sec.nonAirCount = static_cast<std::uint16_t>(sec.nonAirCount + take);
            if (IsRedstoneTrackedBlock(GetBlockDef(id))) {
                for (std::uint32_t k = 0; k < take; ++k) {
                    tempChunk->redstoneCells.push_back(static_cast<std::uint32_t>(writeIdx + k));
                }
            }
            writeIdx += take;
            remaining -= take;
        }
    }
    if (writeIdx != expectedVol) return false;

    if (ver == kChunkVersionV2) {
        if (flags & 1u) {
            std::size_t mIdx = 0;
            while (offset < payloadEnd && mIdx < VoxelChunk::kVolume) {
                std::uint16_t mv = 0;
                std::uint16_t run = 0;
                if (!readPod(mv) || !readPod(run)) return false;
                if (run == 0 || mIdx + run > VoxelChunk::kVolume) return false;
                if (mv == 0) {
                    mIdx += run;
                    continue;
                }
                std::uint32_t remaining = run;
                while (remaining > 0) {
                    const int secIdx = static_cast<int>(mIdx / VoxelSection::kVolume);
                    const std::size_t secOff = mIdx % VoxelSection::kVolume;
                    const std::uint32_t take = static_cast<std::uint32_t>(std::min<std::size_t>(remaining, VoxelSection::kVolume - secOff));
                    VoxelSection& sec = tempChunk->EnsureSection(secIdx);
                    if (!sec.meta) {
                        sec.meta = std::make_unique<std::array<std::uint16_t, VoxelSection::kVolume>>();
                        sec.meta->fill(0);
                    }
                    std::fill_n(sec.meta->begin() + static_cast<std::ptrdiff_t>(secOff), take, mv);
                    mIdx += take;
                    remaining -= take;
                }
            }
            if (mIdx != VoxelChunk::kVolume) return false;
        }
        if (flags & 2u) {
            std::uint8_t b0 = 0;
            if (!readPod(b0)) return false;
            tempChunk->biomes.fill(b0);
        } else {
            if (offset + tempChunk->biomes.size() > payloadEnd) return false;
            std::memcpy(tempChunk->biomes.data(), data + offset, tempChunk->biomes.size());
            offset += tempChunk->biomes.size();
        }
        if (flags & 4u) {
            std::uint32_t beCount = 0;
            if (!readPod(beCount)) return false;
            if (beCount > (payloadEnd - offset) / 8u) return false;
            if (beCount > 0) {
                tempChunk->blockEntities = std::make_unique<std::unordered_map<std::uint32_t, std::string>>();
                tempChunk->blockEntities->reserve(beCount);
                for (std::uint32_t i = 0; i < beCount; ++i) {
                    std::uint32_t idx = 0;
                    std::uint32_t len = 0;
                    if (!readPod(idx) || !readPod(len)) return false;
                    if (idx >= VoxelChunk::kVolume || len > (payloadEnd - offset)) return false;
                    (*tempChunk->blockEntities)[idx] = std::string(reinterpret_cast<const char*>(data + offset), len);
                    offset += len;
                }
            }
        }
    }

    tempChunk->collisionDirty = true;
    tempChunk->modifiedByUser = markModified;
    tempChunk->MarkAllSectionsDirty();

    auto& dim = CurrentDim();
    const std::uint64_t key = PackChunkKey(cx, cz);
    if (auto it = dim.chunks.find(key); it != dim.chunks.end() && it->second) {
        tempChunk->opaqueEntity = it->second->opaqueEntity;
        tempChunk->cutoutEntity = it->second->cutoutEntity;
        tempChunk->liquidEntity = it->second->liquidEntity;
        tempChunk->emissiveEntity = it->second->emissiveEntity;
    }
    dim.chunks[key] = std::move(tempChunk);
    m_cacheEpoch = NextGlobalCacheEpoch();
    MarkChunkRingDirty(cx, cz);

    if (!deferLighting) {
        RecomputeLightingForBatchUnlocked({IVec2(cx, cz)});
    }
    if (outCx) *outCx = cx;
    if (outCz) *outCz = cz;
    return true;
}

} // namespace vipterra
