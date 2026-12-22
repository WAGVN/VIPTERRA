/**
 * @file VoxelWorld.cpp
 * @brief 生产级体素世界系统实现（256 高度、8 种几何、双通道光照、多维度、流体/红石/计划刻、结构模板与 RLE V1/V2）
 */

#include "vipterra/voxel/VoxelWorld.h"
#include "vipterra/math/Noise.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/renderer/SceneRenderer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <queue>
#include <unordered_set>

namespace vipterra {
namespace {

constexpr std::uint32_t kChunkMagic = 0x4B484356u; // 'VCHK'
constexpr std::uint16_t kChunkVersionV1 = 1;
constexpr std::uint16_t kChunkVersionV2 = 2;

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

inline void AppendVertexAOQuad(
    MeshData& mesh,
    const Vec3& p0, const Vec3& p1, const Vec3& p2, const Vec3& p3,
    const Vec3& normal, const Vec3& tangentDir,
    const Vec2& uvMin, const Vec2& uvMax,
    const Vec4& c0, const Vec4& c1, const Vec4& c2, const Vec4& c3,
    float lum0, float lum1, float lum2, float lum3
) {
    const std::uint32_t base = static_cast<std::uint32_t>(mesh.vertices.size());

    Vertex v0;
    v0.position = p0; v0.normal = normal; v0.texCoord = Vec2(uvMin.x, uvMax.y);
    v0.tangent = Vec4(tangentDir, 1.0f); v0.color = c0;

    Vertex v1;
    v1.position = p1; v1.normal = normal; v1.texCoord = Vec2(uvMax.x, uvMax.y);
    v1.tangent = Vec4(tangentDir, 1.0f); v1.color = c1;

    Vertex v2;
    v2.position = p2; v2.normal = normal; v2.texCoord = Vec2(uvMax.x, uvMin.y);
    v2.tangent = Vec4(tangentDir, 1.0f); v2.color = c2;

    Vertex v3;
    v3.position = p3; v3.normal = normal; v3.texCoord = Vec2(uvMin.x, uvMin.y);
    v3.tangent = Vec4(tangentDir, 1.0f); v3.color = c3;

    mesh.vertices.push_back(v0);
    mesh.vertices.push_back(v1);
    mesh.vertices.push_back(v2);
    mesh.vertices.push_back(v3);

    // 根据 AO/亮度对角线和选择最优剖分方向，消除四边体素面明暗各向异性折痕
    if (lum0 + lum2 >= lum1 + lum3) {
        mesh.indices.push_back(base + 0);
        mesh.indices.push_back(base + 1);
        mesh.indices.push_back(base + 2);
        mesh.indices.push_back(base + 0);
        mesh.indices.push_back(base + 2);
        mesh.indices.push_back(base + 3);
    } else {
        mesh.indices.push_back(base + 1);
        mesh.indices.push_back(base + 2);
        mesh.indices.push_back(base + 3);
        mesh.indices.push_back(base + 1);
        mesh.indices.push_back(base + 3);
        mesh.indices.push_back(base + 0);
    }
}

inline void AppendBoxSubmesh(
    MeshData& mesh,
    const Vec3& boxMin,
    const Vec3& boxMax,
    const std::array<std::uint16_t, 6>& faceTiles,
    int atlasCols,
    int atlasRows,
    const Vec4& color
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
    const BoxFace bf[6] = {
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
            mesh,
            fc - hr - hu,
            fc + hr - hu,
            fc + hr + hu,
            fc - hr + hu,
            f.n,
            f.r,
            uvMin,
            uvMax,
            fcCol, fcCol, fcCol, fcCol,
            1.0f, 1.0f, 1.0f, 1.0f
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

} // namespace

VoxelWorld::VoxelWorld() {
    RegisterDefaultBlocks();
}

VoxelWorld::DimensionState& VoxelWorld::CurrentDim() {
    return m_dimensions[m_currentDimension];
}

const VoxelWorld::DimensionState& VoxelWorld::CurrentDim() const {
    static const DimensionState kEmptyDim;
    auto it = m_dimensions.find(m_currentDimension);
    return (it != m_dimensions.end()) ? it->second : kEmptyDim;
}

std::size_t VoxelWorld::GetChunkCount() const noexcept {
    auto it = m_dimensions.find(m_currentDimension);
    return (it != m_dimensions.end()) ? it->second.chunks.size() : 0u;
}

void VoxelWorld::RegisterDefaultBlocks() {
    m_registry.clear();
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
    return id;
}

const BlockDef* VoxelWorld::GetBlockDef(BlockId id) const {
    if (auto it = m_registry.find(id); it != m_registry.end()) {
        return &it->second;
    }
    return nullptr;
}

void VoxelWorld::ConfigureAtlas(const std::string& textureKey, int cols, int rows) {
    m_atlasTextureKey = textureKey;
    m_atlasCols = std::max(1, cols);
    m_atlasRows = std::max(1, rows);
    for (auto& kv : CurrentDim().chunks) {
        kv.second.meshDirty = true;
        kv.second.sectionDirty.fill(true);
    }
}

void VoxelWorld::BuildDefaultAtlas(AssetManager& assets, SceneRenderer* renderer) {
    constexpr int kTileSize = 16;
    constexpr int kCols = 4;
    constexpr int kRows = 4;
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
}

IVec2 VoxelWorld::WorldToChunk(int wx, int wz) noexcept {
    return IVec2(kFloorDiv(wx, VoxelChunk::kSizeX), kFloorDiv(wz, VoxelChunk::kSizeZ));
}

std::uint64_t VoxelWorld::PackChunkKey(int cx, int cz) noexcept {
    const std::uint64_t ux = static_cast<std::uint32_t>(cx);
    const std::uint64_t uz = static_cast<std::uint32_t>(cz);
    return (ux << 32) | uz;
}

void VoxelWorld::SetDimension(int dimensionId, World* ecsWorld) {
    if (m_currentDimension == dimensionId) return;
    if (ecsWorld) {
        for (auto& kv : CurrentDim().chunks) {
            if (!kv.second.opaqueEntity.IsNull() && ecsWorld->IsAlive(kv.second.opaqueEntity)) {
                ecsWorld->DestroyEntity(kv.second.opaqueEntity);
            }
            if (!kv.second.cutoutEntity.IsNull() && ecsWorld->IsAlive(kv.second.cutoutEntity)) {
                ecsWorld->DestroyEntity(kv.second.cutoutEntity);
            }
            if (!kv.second.liquidEntity.IsNull() && ecsWorld->IsAlive(kv.second.liquidEntity)) {
                ecsWorld->DestroyEntity(kv.second.liquidEntity);
            }
            kv.second.opaqueEntity = Entity::Null();
            kv.second.cutoutEntity = Entity::Null();
            kv.second.liquidEntity = Entity::Null();
        }
    }
    m_currentDimension = dimensionId;
    for (auto& kv : CurrentDim().chunks) {
        kv.second.meshDirty = true;
        kv.second.sectionDirty.fill(true);
    }
}

void VoxelWorld::Clear(World* ecsWorld) {
    auto& dim = CurrentDim();
    if (ecsWorld) {
        for (auto& kv : dim.chunks) {
            if (!kv.second.opaqueEntity.IsNull() && ecsWorld->IsAlive(kv.second.opaqueEntity)) {
                ecsWorld->DestroyEntity(kv.second.opaqueEntity);
            }
            if (!kv.second.cutoutEntity.IsNull() && ecsWorld->IsAlive(kv.second.cutoutEntity)) {
                ecsWorld->DestroyEntity(kv.second.cutoutEntity);
            }
            if (!kv.second.liquidEntity.IsNull() && ecsWorld->IsAlive(kv.second.liquidEntity)) {
                ecsWorld->DestroyEntity(kv.second.liquidEntity);
            }
        }
    }
    dim.chunks.clear();
    dim.scheduledTicks.clear();
}

void VoxelWorld::ClearAllDimensions(World* ecsWorld) {
    const int saved = m_currentDimension;
    for (auto& kv : m_dimensions) {
        m_currentDimension = kv.first;
        Clear(ecsWorld);
    }
    m_dimensions.clear();
    m_currentDimension = saved;
    m_currentTick = 0;
}

VoxelChunk* VoxelWorld::GetChunk(int cx, int cz) {
    auto& chunks = CurrentDim().chunks;
    auto it = chunks.find(PackChunkKey(cx, cz));
    return (it != chunks.end()) ? &it->second : nullptr;
}

const VoxelChunk* VoxelWorld::GetChunk(int cx, int cz) const {
    const auto& chunks = CurrentDim().chunks;
    auto it = chunks.find(PackChunkKey(cx, cz));
    return (it != chunks.end()) ? &it->second : nullptr;
}

VoxelChunk& VoxelWorld::GetOrCreateChunk(int cx, int cz) {
    const std::uint64_t key = PackChunkKey(cx, cz);
    auto [it, inserted] = CurrentDim().chunks.try_emplace(key);
    if (inserted) {
        it->second.cx = cx;
        it->second.cz = cz;
        it->second.meshDirty = true;
        it->second.sectionDirty.fill(true);
    }
    return it->second;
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
    const IVec2 cc = WorldToChunk(wx, wz);
    VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch) return false;
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);
    if (ch->GetMeta(lx, wy, lz) == meta) return false;
    ch->SetMeta(lx, wy, lz, meta);
    ch->MarkSectionDirty(wy);
    MarkChunkAndNeighborsDirty(wx, wz);
    return true;
}

void VoxelWorld::SetBiome(int wx, int wz, std::uint8_t biomeId) {
    const IVec2 cc = WorldToChunk(wx, wz);
    VoxelChunk& ch = GetOrCreateChunk(cc.x, cc.y);
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);
    ch.biomes[VoxelChunk::ColumnIndex(lx, lz)] = biomeId;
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
    const IVec2 cc = WorldToChunk(wx, wz);
    VoxelChunk& ch = GetOrCreateChunk(cc.x, cc.y);
    const std::uint32_t idx = static_cast<std::uint32_t>(
        VoxelChunk::Index(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ))
    );
    if (json.empty()) ch.blockEntities.erase(idx);
    else ch.blockEntities[idx] = json;
}

std::string VoxelWorld::GetBlockEntityData(int wx, int wy, int wz) const {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return {};
    const IVec2 cc = WorldToChunk(wx, wz);
    const VoxelChunk* ch = GetChunk(cc.x, cc.y);
    if (!ch) return {};
    const std::uint32_t idx = static_cast<std::uint32_t>(
        VoxelChunk::Index(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ))
    );
    auto it = ch->blockEntities.find(idx);
    return (it != ch->blockEntities.end()) ? it->second : std::string{};
}

void VoxelWorld::RemoveBlockEntityData(int wx, int wy, int wz) {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return;
    const IVec2 cc = WorldToChunk(wx, wz);
    if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
        const std::uint32_t idx = static_cast<std::uint32_t>(
            VoxelChunk::Index(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ))
        );
        ch->blockEntities.erase(idx);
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
    const float clamped = std::clamp(mult01, 0.05f, 1.0f);
    if (std::fabs(clamped - m_skyLightMultiplier) < 1e-4f) return;
    m_skyLightMultiplier = clamped;
    for (auto& kv : CurrentDim().chunks) {
        kv.second.meshDirty = true;
        kv.second.sectionDirty.fill(true);
    }
}

void VoxelWorld::SetSunLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return;
    const IVec2 cc = WorldToChunk(wx, wz);
    if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
        ch->SetSunLight(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ), v);
        ch->MarkSectionDirty(wy);
        MarkChunkAndNeighborsDirty(wx, wz);
    }
}

void VoxelWorld::SetBlockLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return;
    const IVec2 cc = WorldToChunk(wx, wz);
    if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
        ch->SetBlockLight(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ), v);
        ch->MarkSectionDirty(wy);
        MarkChunkAndNeighborsDirty(wx, wz);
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

void VoxelWorld::MarkChunkAndNeighborsDirty(int wx, int wz) noexcept {
    const IVec2 cc = WorldToChunk(wx, wz);
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);
    if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) ch->meshDirty = true;
    if (lx == 0) {
        if (VoxelChunk* ch = GetChunk(cc.x - 1, cc.y)) ch->meshDirty = true;
    } else if (lx == VoxelChunk::kSizeX - 1) {
        if (VoxelChunk* ch = GetChunk(cc.x + 1, cc.y)) ch->meshDirty = true;
    }
    if (lz == 0) {
        if (VoxelChunk* ch = GetChunk(cc.x, cc.y - 1)) ch->meshDirty = true;
    } else if (lz == VoxelChunk::kSizeZ - 1) {
        if (VoxelChunk* ch = GetChunk(cc.x, cc.y + 1)) ch->meshDirty = true;
    }
}

bool VoxelWorld::SetBlock(int wx, int wy, int wz, BlockId id) {
    return SetBlockState(wx, wy, wz, id, 0);
}

bool VoxelWorld::SetBlockState(int wx, int wy, int wz, BlockId id, std::uint16_t meta) {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return false;
    const IVec2 cc = WorldToChunk(wx, wz);
    VoxelChunk& ch = GetOrCreateChunk(cc.x, cc.y);
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);
    const BlockId oldId = ch.GetBlock(lx, wy, lz);
    const std::uint16_t oldMeta = ch.GetMeta(lx, wy, lz);
    if (oldId == id && oldMeta == meta) return false;

    ch.SetBlock(lx, wy, lz, id);
    ch.SetMeta(lx, wy, lz, meta);
    ch.MarkSectionDirty(wy);
    if (oldId != id) {
        const std::uint32_t idx = static_cast<std::uint32_t>(VoxelChunk::Index(lx, wy, lz));
        ch.blockEntities.erase(idx);
    }
    MarkChunkAndNeighborsDirty(wx, wz);
    if (oldId != id) {
        PropagateLightUpdate(wx, wy, wz, oldId, id);
    }
    return true;
}

void VoxelWorld::PropagateLightUpdate(int wx, int wy, int wz, BlockId oldId, BlockId newId) {
    const BlockDef* oldDef = GetBlockDef(oldId);
    const BlockDef* newDef = GetBlockDef(newId);
    const std::uint8_t oldEmit = oldDef ? oldDef->lightEmission : 0;
    const std::uint8_t newEmit = newDef ? newDef->lightEmission : 0;
    const bool newOpaque = newDef && newDef->opaque;

    // 1. 方块自发光（火把/荧光石/岩浆）双阶段 BFS 移除与重播
    std::queue<LightRemoveNode> blockRmQ;
    std::queue<LightNode> blockAddQ;
    const std::uint8_t curBlockLight = GetBlockLight(wx, wy, wz);
    if (newOpaque || oldEmit > newEmit) {
        if (curBlockLight > 0) {
            blockRmQ.push({wx, wy, wz, curBlockLight});
            SetBlockLightRaw(wx, wy, wz, 0);
        }
    }
    if (newEmit > 0) {
        SetBlockLightRaw(wx, wy, wz, newEmit);
        blockAddQ.push({wx, wy, wz});
    }

    while (!blockRmQ.empty()) {
        const auto cur = blockRmQ.front();
        blockRmQ.pop();
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const std::uint8_t nVal = GetBlockLight(nx, ny, nz);
            if (nVal == 0) continue;
            const BlockDef* nd = GetBlockDef(GetBlock(nx, ny, nz));
            const std::uint8_t nEmit = nd ? nd->lightEmission : 0;
            if (nVal < cur.val && nEmit < nVal) {
                SetBlockLightRaw(nx, ny, nz, 0);
                blockRmQ.push({nx, ny, nz, nVal});
            } else if (nVal >= cur.val || nEmit > 0) {
                blockAddQ.push({nx, ny, nz});
            }
        }
    }

    while (!blockAddQ.empty()) {
        const auto cur = blockAddQ.front();
        blockAddQ.pop();
        const std::uint8_t curVal = GetBlockLight(cur.x, cur.y, cur.z);
        if (curVal <= 1) continue;
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            if (IsOpaqueAt(nx, ny, nz)) continue;
            if (GetBlockLight(nx, ny, nz) + 1 < curVal) {
                SetBlockLightRaw(nx, ny, nz, static_cast<std::uint8_t>(curVal - 1));
                blockAddQ.push({nx, ny, nz});
            }
        }
    }

    // 2. 日光通道列传播 + BFS 移除与扩散
    std::queue<LightRemoveNode> sunRmQ;
    std::queue<LightNode> sunAddQ;
    const std::uint8_t oldSun = GetSunLight(wx, wy, wz);
    const std::uint8_t aboveSun = (wy + 1 < VoxelChunk::kSizeY) ? GetSunLight(wx, wy + 1, wz) : 15;

    if (newOpaque) {
        if (oldSun > 0) {
            sunRmQ.push({wx, wy, wz, oldSun});
            SetSunLightRaw(wx, wy, wz, 0);
            if (oldSun == 15) {
                for (int yy = wy - 1; yy >= 0; --yy) {
                    if (IsOpaqueAt(wx, yy, wz)) break;
                    const std::uint8_t colSun = GetSunLight(wx, yy, wz);
                    if (colSun == 0) break;
                    sunRmQ.push({wx, yy, wz, colSun});
                    SetSunLightRaw(wx, yy, wz, 0);
                }
            }
        }
    } else {
        if (aboveSun == 15) {
            for (int yy = wy; yy >= 0; --yy) {
                if (IsOpaqueAt(wx, yy, wz)) break;
                SetSunLightRaw(wx, yy, wz, 15);
                sunAddQ.push({wx, yy, wz});
            }
        } else {
            for (const auto& d : kDirs) {
                const int nx = wx + d[0];
                const int ny = wy + d[1];
                const int nz = wz + d[2];
                if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
                if (GetSunLight(nx, ny, nz) > 1) {
                    sunAddQ.push({nx, ny, nz});
                }
            }
        }
    }

    while (!sunRmQ.empty()) {
        const auto cur = sunRmQ.front();
        sunRmQ.pop();
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const std::uint8_t nVal = GetSunLight(nx, ny, nz);
            if (nVal == 0) continue;
            if (nVal < cur.val || (d[1] == -1 && cur.val == 15 && nVal == 15)) {
                SetSunLightRaw(nx, ny, nz, 0);
                sunRmQ.push({nx, ny, nz, nVal});
            } else {
                sunAddQ.push({nx, ny, nz});
            }
        }
    }

    while (!sunAddQ.empty()) {
        const auto cur = sunAddQ.front();
        sunAddQ.pop();
        const std::uint8_t curVal = GetSunLight(cur.x, cur.y, cur.z);
        if (curVal <= 1) continue;
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            if (IsOpaqueAt(nx, ny, nz)) continue;
            const std::uint8_t nextVal = (d[1] == -1 && curVal == 15) ? 15 : static_cast<std::uint8_t>(curVal - 1);
            if (GetSunLight(nx, ny, nz) < nextVal) {
                SetSunLightRaw(nx, ny, nz, nextVal);
                sunAddQ.push({nx, ny, nz});
            }
        }
    }
}

void VoxelWorld::RecomputeLightingForChunk(int cx, int cz) {
    VoxelChunk* ch = GetChunk(cx, cz);
    if (!ch) return;
    ch->light.fill(0);

    std::queue<LightNode> sunQ;
    std::queue<LightNode> blockQ;
    const int baseX = ch->cx * VoxelChunk::kSizeX;
    const int baseZ = ch->cz * VoxelChunk::kSizeZ;

    for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
        for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
            bool blocked = false;
            for (int ly = VoxelChunk::kSizeY - 1; ly >= 0; --ly) {
                const BlockId id = ch->GetBlock(lx, ly, lz);
                const BlockDef* def = GetBlockDef(id);
                const bool opaque = def && def->opaque;
                if (def && def->lightEmission > 0) {
                    ch->SetBlockLight(lx, ly, lz, def->lightEmission);
                    blockQ.push({baseX + lx, ly, baseZ + lz});
                }
                if (!blocked && !opaque) {
                    ch->SetSunLight(lx, ly, lz, 15);
                    sunQ.push({baseX + lx, ly, baseZ + lz});
                } else {
                    blocked = true;
                }
            }
        }
    }

    // 从邻接已加载区块边缘引入交叉光照种子，保证流式边界平滑衔接
    for (int ly = 0; ly < VoxelChunk::kSizeY; ++ly) {
        for (int i = 0; i < VoxelChunk::kSizeX; ++i) {
            const int edgeCoords[4][2] = {
                {baseX - 1, baseZ + i}, {baseX + 16, baseZ + i},
                {baseX + i, baseZ - 1}, {baseX + i, baseZ + 16}
            };
            for (const auto& ec : edgeCoords) {
                if (GetSunLight(ec[0], ly, ec[1]) > 1) sunQ.push({ec[0], ly, ec[1]});
                if (GetBlockLight(ec[0], ly, ec[1]) > 1) blockQ.push({ec[0], ly, ec[1]});
            }
        }
    }

    while (!sunQ.empty()) {
        const auto cur = sunQ.front();
        sunQ.pop();
        const std::uint8_t curVal = GetSunLight(cur.x, cur.y, cur.z);
        if (curVal <= 1) continue;
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const IVec2 ncc = WorldToChunk(nx, nz);
            if (!GetChunk(ncc.x, ncc.y)) continue;
            if (IsOpaqueAt(nx, ny, nz)) continue;
            const std::uint8_t nv = (d[1] == -1 && curVal == 15) ? 15 : static_cast<std::uint8_t>(curVal - 1);
            if (GetSunLight(nx, ny, nz) < nv) {
                SetSunLightRaw(nx, ny, nz, nv);
                sunQ.push({nx, ny, nz});
            }
        }
    }

    while (!blockQ.empty()) {
        const auto cur = blockQ.front();
        blockQ.pop();
        const std::uint8_t curVal = GetBlockLight(cur.x, cur.y, cur.z);
        if (curVal <= 1) continue;
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const IVec2 ncc = WorldToChunk(nx, nz);
            if (!GetChunk(ncc.x, ncc.y)) continue;
            if (IsOpaqueAt(nx, ny, nz)) continue;
            if (GetBlockLight(nx, ny, nz) + 1 < curVal) {
                SetBlockLightRaw(nx, ny, nz, static_cast<std::uint8_t>(curVal - 1));
                blockQ.push({nx, ny, nz});
            }
        }
    }
    ch->meshDirty = true;
}

void VoxelWorld::RecomputeAllLighting() {
    std::queue<LightNode> sunQ;
    std::queue<LightNode> blockQ;

    for (auto& kv : CurrentDim().chunks) {
        VoxelChunk& ch = kv.second;
        ch.light.fill(0);
        const int baseX = ch.cx * VoxelChunk::kSizeX;
        const int baseZ = ch.cz * VoxelChunk::kSizeZ;
        for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
            for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
                bool blocked = false;
                for (int ly = VoxelChunk::kSizeY - 1; ly >= 0; --ly) {
                    const BlockId id = ch.GetBlock(lx, ly, lz);
                    const BlockDef* def = GetBlockDef(id);
                    const bool opaque = def && def->opaque;
                    if (def && def->lightEmission > 0) {
                        ch.SetBlockLight(lx, ly, lz, def->lightEmission);
                        blockQ.push({baseX + lx, ly, baseZ + lz});
                    }
                    if (!blocked && !opaque) {
                        ch.SetSunLight(lx, ly, lz, 15);
                        sunQ.push({baseX + lx, ly, baseZ + lz});
                    } else {
                        blocked = true;
                    }
                }
            }
        }
        ch.meshDirty = true;
        ch.sectionDirty.fill(true);
    }

    while (!sunQ.empty()) {
        const auto cur = sunQ.front();
        sunQ.pop();
        const std::uint8_t curVal = GetSunLight(cur.x, cur.y, cur.z);
        if (curVal <= 1) continue;
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const IVec2 ncc = WorldToChunk(nx, nz);
            if (!GetChunk(ncc.x, ncc.y)) continue;
            if (IsOpaqueAt(nx, ny, nz)) continue;
            const std::uint8_t nv = (d[1] == -1 && curVal == 15) ? 15 : static_cast<std::uint8_t>(curVal - 1);
            if (GetSunLight(nx, ny, nz) < nv) {
                SetSunLightRaw(nx, ny, nz, nv);
                sunQ.push({nx, ny, nz});
            }
        }
    }

    while (!blockQ.empty()) {
        const auto cur = blockQ.front();
        blockQ.pop();
        const std::uint8_t curVal = GetBlockLight(cur.x, cur.y, cur.z);
        if (curVal <= 1) continue;
        for (const auto& d : kDirs) {
            const int nx = cur.x + d[0];
            const int ny = cur.y + d[1];
            const int nz = cur.z + d[2];
            if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
            const IVec2 ncc = WorldToChunk(nx, nz);
            if (!GetChunk(ncc.x, ncc.y)) continue;
            if (IsOpaqueAt(nx, ny, nz)) continue;
            if (GetBlockLight(nx, ny, nz) + 1 < curVal) {
                SetBlockLightRaw(nx, ny, nz, static_cast<std::uint8_t>(curVal - 1));
                blockQ.push({nx, ny, nz});
            }
        }
    }
}

void VoxelWorld::GenerateChunkTerrain(int cx, int cz, std::uint32_t seed) {
    VoxelChunk& ch = GetOrCreateChunk(cx, cz);
    ch.blocks.fill(kBlockAir);
    ch.meta.fill(0);
    ch.redstonePower.fill(0);
    const int baseX = cx * VoxelChunk::kSizeX;
    const int baseZ = cz * VoxelChunk::kSizeZ;
    constexpr int kSeaLevel = 34;

    for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
        for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
            const int wx = baseX + lx;
            const int wz = baseZ + lz;
            const float cont = Noise::Fbm2D(static_cast<float>(wx) * 0.008f, static_cast<float>(wz) * 0.008f, 4, 2.0f, 0.5f, seed);
            const float detail = Noise::Fbm2D(static_cast<float>(wx) * 0.032f, static_cast<float>(wz) * 0.032f, 3, 2.0f, 0.5f, seed + 17u);
            const int surfaceH = std::clamp(38 + static_cast<int>(cont * 20.0f + detail * 6.0f), 8, VoxelChunk::kSizeY - 24);

            for (int ly = 0; ly <= std::max(surfaceH, kSeaLevel); ++ly) {
                if (ly > surfaceH) {
                    ch.SetBlock(lx, ly, lz, 8); // Water
                    continue;
                }
                if (ly > 4 && ly < surfaceH - 2) {
                    const float cave = Noise::Fbm3D(static_cast<float>(wx) * 0.045f, static_cast<float>(ly) * 0.055f, static_cast<float>(wz) * 0.045f, 3, 2.0f, 0.5f, seed + 99u);
                    if (cave > 0.36f) continue;
                }

                BlockId id = 3; // Stone
                if (ly == surfaceH) {
                    id = (surfaceH <= kSeaLevel + 1) ? 7 : 1; // Sand near water, Grass above
                } else if (ly >= surfaceH - 3) {
                    id = (surfaceH <= kSeaLevel + 1) ? 7 : 2; // Sand / Dirt
                } else {
                    const float ore = Noise::Perlin3D(static_cast<float>(wx) * 0.22f, static_cast<float>(ly) * 0.22f, static_cast<float>(wz) * 0.22f, seed + 501u);
                    if (ore > 0.45f) id = (ly < 24) ? 11 : 10; // Iron / Coal
                }
                ch.SetBlock(lx, ly, lz, id);
            }

            if (surfaceH > kSeaLevel + 2 && lx >= 2 && lx <= 13 && lz >= 2 && lz <= 13 && surfaceH + 6 < VoxelChunk::kSizeY) {
                const float treeProb = Noise::Cellular2D(static_cast<float>(wx) * 0.19f, static_cast<float>(wz) * 0.19f, seed + 777u);
                if (treeProb < 0.08f) {
                    for (int ty = 1; ty <= 4; ++ty) {
                        ch.SetBlock(lx, surfaceH + ty, lz, 5); // OakWood
                    }
                    for (int dy = 3; dy <= 5; ++dy) {
                        const int rad = (dy == 5) ? 1 : 2;
                        for (int dz = -rad; dz <= rad; ++dz) {
                            for (int dx = -rad; dx <= rad; ++dx) {
                                if (dx == 0 && dz == 0 && dy <= 4) continue;
                                if (std::abs(dx) == 2 && std::abs(dz) == 2 && dy == 4) continue;
                                ch.SetBlock(lx + dx, surfaceH + dy, lz + dz, 6); // OakLeaves
                            }
                        }
                    }
                }
            }
        }
    }
    ch.meshDirty = true;
    ch.sectionDirty.fill(true);
}

void VoxelWorld::UpdateStreaming(
    const Vec3& viewerPos,
    int loadRadiusChunks,
    int unloadRadiusChunks,
    std::uint32_t seed,
    World* ecsWorld
) {
    const IVec2 center = WorldToChunk(static_cast<int>(std::floor(viewerPos.x)), static_cast<int>(std::floor(viewerPos.z)));
    unloadRadiusChunks = std::max(loadRadiusChunks + 1, unloadRadiusChunks);
    auto& chunks = CurrentDim().chunks;

    for (auto it = chunks.begin(); it != chunks.end();) {
        const int dx = std::abs(it->second.cx - center.x);
        const int dz = std::abs(it->second.cz - center.y);
        if (dx > unloadRadiusChunks || dz > unloadRadiusChunks) {
            if (ecsWorld) {
                if (!it->second.opaqueEntity.IsNull() && ecsWorld->IsAlive(it->second.opaqueEntity)) {
                    ecsWorld->DestroyEntity(it->second.opaqueEntity);
                }
                if (!it->second.cutoutEntity.IsNull() && ecsWorld->IsAlive(it->second.cutoutEntity)) {
                    ecsWorld->DestroyEntity(it->second.cutoutEntity);
                }
                if (!it->second.liquidEntity.IsNull() && ecsWorld->IsAlive(it->second.liquidEntity)) {
                    ecsWorld->DestroyEntity(it->second.liquidEntity);
                }
            }
            it = chunks.erase(it);
        } else {
            ++it;
        }
    }

    std::vector<IVec2> newlyLoaded;
    for (int dz = -loadRadiusChunks; dz <= loadRadiusChunks; ++dz) {
        for (int dx = -loadRadiusChunks; dx <= loadRadiusChunks; ++dx) {
            const int cx = center.x + dx;
            const int cz = center.y + dz;
            if (!GetChunk(cx, cz)) {
                GenerateChunkTerrain(cx, cz, seed);
                newlyLoaded.emplace_back(cx, cz);
            }
        }
    }
    for (const IVec2& cc : newlyLoaded) {
        RecomputeLightingForChunk(cc.x, cc.y);
    }
}

void VoxelWorld::RebuildChunkMeshes(int cx, int cz, MeshData& outOpaque, MeshData& outLiquid) const {
    RebuildChunkMeshes(cx, cz, outOpaque, outLiquid, nullptr, nullptr);
}

void VoxelWorld::RebuildChunkMeshes(
    int cx,
    int cz,
    MeshData& outOpaque,
    MeshData& outLiquid,
    MeshData* outCutout,
    MeshData* outCollision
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

    const VoxelChunk* ch = GetChunk(cx, cz);
    if (!ch) return;

    const int baseX = cx * VoxelChunk::kSizeX;
    const int baseZ = cz * VoxelChunk::kSizeZ;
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
    const FaceBasis faces[6] = {
        { { 1, 0, 0}, { 0, 0,-1}, {0, 1, 0}, { 1, 0, 0}, { 0, 0,-1}, {0, 1, 0}, 0.86f }, // +X
        { {-1, 0, 0}, { 0, 0, 1}, {0, 1, 0}, {-1, 0, 0}, { 0, 0, 1}, {0, 1, 0}, 0.86f }, // -X
        { { 0, 1, 0}, { 1, 0, 0}, {0, 0,-1}, { 0, 1, 0}, { 1, 0, 0}, {0, 0,-1}, 1.00f }, // +Y
        { { 0,-1, 0}, { 1, 0, 0}, {0, 0, 1}, { 0,-1, 0}, { 1, 0, 0}, {0, 0, 1}, 0.62f }, // -Y
        { { 0, 0, 1}, { 1, 0, 0}, {0, 1, 0}, { 0, 0, 1}, { 1, 0, 0}, {0, 1, 0}, 0.92f }, // +Z
        { { 0, 0,-1}, {-1, 0, 0}, {0, 1, 0}, { 0, 0,-1}, {-1, 0, 0}, {0, 1, 0}, 0.92f }, // -Z
    };

    auto sampleAoAndLight = [&](int wx, int wy, int wz, const FaceBasis& fb, int sR, int sU, float& outLum) -> Vec4 {
        const IVec3 airPos(wx + fb.iNormal.x, wy + fb.iNormal.y, wz + fb.iNormal.z);
        const int occS1 = IsOpaqueAt(airPos.x + fb.iRight.x * sR, airPos.y + fb.iRight.y * sR, airPos.z + fb.iRight.z * sR) ? 1 : 0;
        const int occS2 = IsOpaqueAt(airPos.x + fb.iUp.x * sU,    airPos.y + fb.iUp.y * sU,    airPos.z + fb.iUp.z * sU) ? 1 : 0;
        const int occCn = IsOpaqueAt(airPos.x + fb.iRight.x * sR + fb.iUp.x * sU,
                                     airPos.y + fb.iRight.y * sR + fb.iUp.y * sU,
                                     airPos.z + fb.iRight.z * sR + fb.iUp.z * sU) ? 1 : 0;
        const int aoLevel = (occS1 && occS2) ? 0 : (3 - (occS1 + occS2 + occCn));
        constexpr float kAoTable[4] = {0.42f, 0.62f, 0.80f, 1.00f};
        const float ao = kAoTable[aoLevel];

        const float sun = (static_cast<float>(GetSunLight(airPos.x, airPos.y, airPos.z)) / 15.0f) * m_skyLightMultiplier;
        const float blk = static_cast<float>(GetBlockLight(airPos.x, airPos.y, airPos.z)) / 15.0f;

        const float sunTerm = 0.16f + 0.84f * sun;
        const Vec3 sunRgb(sunTerm, sunTerm, std::min(1.0f, sunTerm * 1.03f));
        const Vec3 torchRgb = Vec3(1.0f, 0.78f, 0.45f) * (blk * 1.15f);
        const Vec3 lightRgb = glm::max(sunRgb, torchRgb) * (ao * fb.shade);
        outLum = ao * std::max(sunTerm, blk);
        return Vec4(glm::clamp(lightRgb, Vec3(0.05f), Vec3(1.15f)), 1.0f);
    };

    auto sampleCellLight = [&](int wx, int wy, int wz) -> Vec4 {
        const float sun = (static_cast<float>(GetSunLight(wx, wy, wz)) / 15.0f) * m_skyLightMultiplier;
        const float blk = static_cast<float>(GetBlockLight(wx, wy, wz)) / 15.0f;
        const float sunTerm = 0.16f + 0.84f * sun;
        const Vec3 sunRgb(sunTerm, sunTerm, std::min(1.0f, sunTerm * 1.03f));
        const Vec3 torchRgb = Vec3(1.0f, 0.78f, 0.45f) * (blk * 1.15f);
        return Vec4(glm::clamp(glm::max(sunRgb, torchRgb), Vec3(0.08f), Vec3(1.15f)), 1.0f);
    };

    for (int ly = 0; ly < VoxelChunk::kSizeY; ++ly) {
        for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
            for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
                const BlockId id = ch->GetBlock(lx, ly, lz);
                if (id == kBlockAir) continue;
                const BlockDef* def = GetBlockDef(id);
                if (!def) continue;

                const int wx = baseX + lx;
                const int wz = baseZ + lz;
                const std::uint16_t meta = ch->GetMeta(lx, ly, lz);
                const Vec3 blockOrigin(static_cast<float>(lx), static_cast<float>(ly), static_cast<float>(lz));
                const Vec3 blockCenter = blockOrigin + Vec3(0.5f);

                MeshData& cutoutTarget = (outCutout && def->cutout) ? *outCutout : (def->liquid ? outLiquid : outOpaque);

                // 非立方体特殊几何体处理
                if (def->shape != BlockShape::FullCube) {
                    Vec4 litColor = (def->lightEmission > 0)
                        ? Vec4(1.0f, 0.92f, 0.72f, 1.0f)
                        : (sampleCellLight(wx, ly, wz) * def->tint);
                    if (def->isRedstoneWire) {
                        const std::uint8_t pwr = ch->redstonePower[VoxelChunk::Index(lx, ly, lz)];
                        const float k = 0.25f + 0.75f * (static_cast<float>(pwr) / 15.0f);
                        litColor = Vec4(k, 0.05f, 0.05f, 1.0f);
                    }

                    auto emitBox = [&](const Vec3& bMin, const Vec3& bMax) {
                        AppendBoxSubmesh(cutoutTarget, blockOrigin + bMin, blockOrigin + bMax,
                                         def->faceTiles, m_atlasCols, m_atlasRows, litColor);
                        if (outCollision && def->solid) {
                            AppendBoxSubmesh(*outCollision, blockOrigin + bMin, blockOrigin + bMax,
                                             def->faceTiles, m_atlasCols, m_atlasRows, Vec4(1.0f));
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
                            AppendVertexAOQuad(cutoutTarget, a0, a1, a2, a3, glm::normalize(Vec3(-1, 0, 1)), glm::normalize(Vec3(1, 0, 1)), uvMin, uvMax, litColor, litColor, litColor, litColor, 1, 1, 1, 1);
                            AppendVertexAOQuad(cutoutTarget, b0, b1, b2, b3, glm::normalize(Vec3(1, 0, 1)), glm::normalize(Vec3(1, 0, -1)), uvMin, uvMax, litColor, litColor, litColor, litColor, 1, 1, 1, 1);
                            if (!outCutout) {
                                AppendVertexAOQuad(cutoutTarget, a1, a0, a3, a2, glm::normalize(Vec3(1, 0, -1)), glm::normalize(Vec3(-1, 0, -1)), uvMin, uvMax, litColor, litColor, litColor, litColor, 1, 1, 1, 1);
                                AppendVertexAOQuad(cutoutTarget, b1, b0, b3, b2, glm::normalize(Vec3(-1, 0, -1)), glm::normalize(Vec3(-1, 0, 1)), uvMin, uvMax, litColor, litColor, litColor, litColor, 1, 1, 1, 1);
                            }
                            break;
                        }
                        case BlockShape::Slab: {
                            if ((meta & 0x02u) != 0) {
                                emitBox(Vec3(0.0f, 0.0f, 0.0f), Vec3(1.0f, 1.0f, 1.0f));
                            } else if ((meta & 0x01u) != 0) {
                                emitBox(Vec3(0.0f, 0.5f, 0.0f), Vec3(1.0f, 1.0f, 1.0f));
                            } else {
                                emitBox(Vec3(0.0f, 0.0f, 0.0f), Vec3(1.0f, 0.5f, 1.0f));
                            }
                            break;
                        }
                        case BlockShape::Stair: {
                            const bool upsideDown = (meta & 0x04u) != 0;
                            const std::uint16_t facing = meta & 0x03u; // 0:+Z, 1:-X, 2:-Z, 3:+X
                            if (upsideDown) {
                                emitBox(Vec3(0.0f, 0.5f, 0.0f), Vec3(1.0f, 1.0f, 1.0f));
                            } else {
                                emitBox(Vec3(0.0f, 0.0f, 0.0f), Vec3(1.0f, 0.5f, 1.0f));
                            }
                            const float y0 = upsideDown ? 0.0f : 0.5f;
                            const float y1 = upsideDown ? 0.5f : 1.0f;
                            if (facing == 0) emitBox(Vec3(0.0f, y0, 0.5f), Vec3(1.0f, y1, 1.0f));
                            else if (facing == 1) emitBox(Vec3(0.0f, y0, 0.0f), Vec3(0.5f, y1, 1.0f));
                            else if (facing == 2) emitBox(Vec3(0.0f, y0, 0.0f), Vec3(1.0f, y1, 0.5f));
                            else emitBox(Vec3(0.5f, y0, 0.0f), Vec3(1.0f, y1, 1.0f));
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
                            auto connects = [&](int nx, int ny, int nz) {
                                const BlockDef* nd = GetBlockDef(GetBlock(nx, ny, nz));
                                return nd && (nd->opaque || nd->shape == BlockShape::FencePost);
                            };
                            if (connects(wx + 1, ly, wz)) emitBox(Vec3(0.625f, 0.375f, 0.4375f), Vec3(1.0f, 0.875f, 0.5625f));
                            if (connects(wx - 1, ly, wz)) emitBox(Vec3(0.0f, 0.375f, 0.4375f), Vec3(0.375f, 0.875f, 0.5625f));
                            if (connects(wx, ly, wz + 1)) emitBox(Vec3(0.4375f, 0.375f, 0.625f), Vec3(0.5625f, 0.875f, 1.0f));
                            if (connects(wx, ly, wz - 1)) emitBox(Vec3(0.4375f, 0.375f, 0.0f), Vec3(0.5625f, 0.875f, 0.375f));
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

                // 标准全立方体：隐藏面剔除 + 4 采样平滑 AO + 独立裁切/物理目标
                for (int fi = 0; fi < 6; ++fi) {
                    const FaceBasis& fb = faces[fi];
                    const int nwx = wx + fb.iNormal.x;
                    const int nwy = ly + fb.iNormal.y;
                    const int nwz = wz + fb.iNormal.z;
                    const BlockId nId = GetBlock(nwx, nwy, nwz);
                    const BlockDef* nDef = GetBlockDef(nId);

                    if (def->liquid) {
                        if (nId == id || (nDef && nDef->opaque)) continue;
                    } else {
                        if (nDef && nDef->opaque) continue;
                        if (nId == id && !def->opaque) continue;
                    }

                    const std::uint16_t tile = def->faceTiles[static_cast<std::size_t>(fi)];
                    const int col = static_cast<int>(tile) % m_atlasCols;
                    const int row = static_cast<int>(tile) / m_atlasCols;
                    const Vec2 uvMin(col * invCols + padU, row * invRows + padV);
                    const Vec2 uvMax((col + 1) * invCols - padU, (row + 1) * invRows - padV);

                    float topDrop = 0.0f;
                    if (def->liquid && (meta & 0x07u) > 0 && (meta & 0x08u) == 0 && fi == 2) {
                        topDrop = std::min(0.85f, static_cast<float>(meta & 0x07u) * 0.11f);
                    }
                    const Vec3 faceCenter = blockCenter + fb.normal * 0.5f - Vec3(0.0f, topDrop, 0.0f);
                    const Vec3 hr = fb.right * 0.5f;
                    const Vec3 hu = fb.up * 0.5f;

                    float l0 = 1.0f, l1 = 1.0f, l2 = 1.0f, l3 = 1.0f;
                    Vec4 c0 = sampleAoAndLight(wx, ly, wz, fb, -1, -1, l0) * def->tint;
                    Vec4 c1 = sampleAoAndLight(wx, ly, wz, fb,  1, -1, l1) * def->tint;
                    Vec4 c2 = sampleAoAndLight(wx, ly, wz, fb,  1,  1, l2) * def->tint;
                    Vec4 c3 = sampleAoAndLight(wx, ly, wz, fb, -1,  1, l3) * def->tint;

                    if (def->lightEmission > 0) {
                        c0 = c1 = c2 = c3 = Vec4(1.0f, 0.92f, 0.72f, 1.0f);
                    }

                    AppendVertexAOQuad(
                        cutoutTarget,
                        faceCenter - hr - hu,
                        faceCenter + hr - hu,
                        faceCenter + hr + hu,
                        faceCenter - hr + hu,
                        fb.normal,
                        fb.right,
                        uvMin,
                        uvMax,
                        c0, c1, c2, c3,
                        l0, l1, l2, l3
                    );

                    if (outCollision && def->solid) {
                        AppendVertexAOQuad(
                            *outCollision,
                            faceCenter - hr - hu,
                            faceCenter + hr - hu,
                            faceCenter + hr + hu,
                            faceCenter - hr + hu,
                            fb.normal,
                            fb.right,
                            uvMin,
                            uvMax,
                            Vec4(1.0f), Vec4(1.0f), Vec4(1.0f), Vec4(1.0f),
                            1, 1, 1, 1
                        );
                    }
                }
            }
        }
    }

    outOpaque.RecomputeBounds();
    outLiquid.RecomputeBounds();
    if (outCutout) outCutout->RecomputeBounds();
    if (outCollision) outCollision->RecomputeBounds();
}

void VoxelWorld::SyncToWorld(World& world, AssetManager& assets, SceneRenderer* renderer, PhysicsWorld* physics) {
    for (auto& kv : CurrentDim().chunks) {
        VoxelChunk& ch = kv.second;
        if (!ch.meshDirty) continue;

        MeshData opaqueMesh;
        MeshData liquidMesh;
        MeshData cutoutMesh;
        MeshData collisionMesh;
        RebuildChunkMeshes(ch.cx, ch.cz, opaqueMesh, liquidMesh, &cutoutMesh, &collisionMesh);

        const std::string tagBase = std::to_string(m_currentDimension) + "_" + std::to_string(ch.cx) + "_" + std::to_string(ch.cz);
        const std::string opaqueKey = "voxel_chunk://" + tagBase + "_opaque";
        const std::string cutoutKey = "voxel_chunk://" + tagBase + "_cutout";
        const std::string liquidKey = "voxel_chunk://" + tagBase + "_liquid";
        const std::string collisionKey = "voxel_chunk://" + tagBase + "_collision";
        const Vec3 chunkOrigin(static_cast<float>(ch.cx * VoxelChunk::kSizeX), 0.0f, static_cast<float>(ch.cz * VoxelChunk::kSizeZ));

        auto setupMaterial = [&](PbrMaterialData& mat, bool isLiquid, bool isCutout) {
            mat.name = isLiquid ? "VoxelWaterMat" : (isCutout ? "VoxelCutoutMat" : "VoxelOpaqueMat");
            mat.baseColorTexture = m_atlasTextureKey;
            mat.nearestFilter = true;
            mat.metallicFactor = 0.0f;
            mat.roughnessFactor = isLiquid ? 0.15f : 0.92f;
            mat.alphaMode = isLiquid ? AlphaMode::Blend : AlphaMode::Mask;
            mat.alphaCutoff = 0.5f;
            mat.doubleSided = isCutout;
        };

        const bool hasRenderOpaque = !opaqueMesh.indices.empty();
        const bool hasCollision = !collisionMesh.indices.empty();
        if (hasCollision) {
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
                auto& rb = world.AddComponent<RigidBodyComponent>(ch.opaqueEntity);
                rb.motionType = BodyMotionType::Static;
                world.AddComponent<ColliderComponent>(ch.opaqueEntity);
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
            if (auto* col = world.GetComponent<ColliderComponent>(ch.opaqueEntity)) {
                col->shapeType = ColliderShapeType::Mesh;
                col->meshAssetKey = hasCollision ? collisionKey : std::string{};
            }
            // 修复体素修改后 Jolt 碰撞体不刷新的 Bug：立即使该实体刚体失效以便重建
            if (physics) {
                physics->InvalidateBody(ch.opaqueEntity);
            }
        } else if (!ch.opaqueEntity.IsNull() && world.IsAlive(ch.opaqueEntity)) {
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.opaqueEntity)) {
                mr->visible = false;
            }
            if (physics) {
                physics->InvalidateBody(ch.opaqueEntity);
            }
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

        ch.meshDirty = false;
        ch.sectionDirty.fill(false);
    }
    if (physics) {
        physics->SyncBodies(world);
    }
}

VoxelRaycastHit VoxelWorld::Raycast(const Vec3& origin, const Vec3& direction, float maxDistance, bool hitLiquids) const {
    VoxelRaycastHit hit;
    const float dirLen = glm::length(direction);
    if (dirLen < 1e-6f || maxDistance <= 0.0f) return hit;
    const Vec3 dir = direction / dirLen;

    int x = static_cast<int>(std::floor(origin.x));
    int y = static_cast<int>(std::floor(origin.y));
    int z = static_cast<int>(std::floor(origin.z));

    const int stepX = (dir.x > 0.0f) ? 1 : ((dir.x < 0.0f) ? -1 : 0);
    const int stepY = (dir.y > 0.0f) ? 1 : ((dir.y < 0.0f) ? -1 : 0);
    const int stepZ = (dir.z > 0.0f) ? 1 : ((dir.z < 0.0f) ? -1 : 0);

    constexpr float kInf = std::numeric_limits<float>::max();
    const float tDeltaX = (stepX != 0) ? std::fabs(1.0f / dir.x) : kInf;
    const float tDeltaY = (stepY != 0) ? std::fabs(1.0f / dir.y) : kInf;
    const float tDeltaZ = (stepZ != 0) ? std::fabs(1.0f / dir.z) : kInf;

    auto initialTMax = [](float orig, float d, int cell, int step) -> float {
        if (step == 0) return kInf;
        const float nextBoundary = static_cast<float>(cell + ((step > 0) ? 1 : 0));
        return (nextBoundary - orig) / d;
    };

    float tMaxX = initialTMax(origin.x, dir.x, x, stepX);
    float tMaxY = initialTMax(origin.y, dir.y, y, stepY);
    float tMaxZ = initialTMax(origin.z, dir.z, z, stepZ);

    float dist = 0.0f;
    IVec3 normal(0, 0, 0);

    for (int iter = 0; iter < 1024; ++iter) {
        if (y >= 0 && y < VoxelChunk::kSizeY) {
            const BlockId id = GetBlock(x, y, z);
            if (id != kBlockAir) {
                const BlockDef* def = GetBlockDef(id);
                if (def && (def->solid || (hitLiquids && def->liquid) || def->shape == BlockShape::Torch || def->shape == BlockShape::CrossPlant)) {
                    hit.hit = true;
                    hit.blockPos = IVec3(x, y, z);
                    hit.faceNormal = normal;
                    hit.placePos = hit.blockPos + normal;
                    hit.blockId = id;
                    hit.meta = GetBlockMeta(x, y, z);
                    hit.distance = dist;
                    hit.hitPoint = origin + dir * dist;
                    return hit;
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
    ticks.push_back({pos, m_currentTick + static_cast<std::uint64_t>(std::max<std::uint32_t>(1u, delayTicks)), priority, tag});
}

bool VoxelWorld::StepFluidAt(int wx, int wy, int wz, std::vector<IVec3>* outChanged) {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return false;
    const BlockId id = GetBlock(wx, wy, wz);
    const BlockDef* def = GetBlockDef(id);
    if (!def || !def->isFluid) return false;

    const std::uint16_t meta = GetBlockMeta(wx, wy, wz);
    const int level = static_cast<int>(meta & 0x07u);
    const bool isWater = (def->fluidViscosity <= 1);
    const int maxSpread = isWater ? 7 : ((m_currentDimension == -1) ? 7 : 3);
    bool changed = false;

    auto recordChange = [&](int x, int y, int z) {
        changed = true;
        if (outChanged) outChanged->emplace_back(x, y, z);
    };

    // 检查水与岩浆接触产生黑曜石/圆石
    for (const auto& d : kDirs) {
        const int nx = wx + d[0], ny = wy + d[1], nz = wz + d[2];
        if (ny < 0 || ny >= VoxelChunk::kSizeY) continue;
        const BlockId nId = GetBlock(nx, ny, nz);
        const BlockDef* nDef = GetBlockDef(nId);
        if (nDef && nDef->isFluid && nDef->fluidViscosity != def->fluidViscosity) {
            const bool nIsLava = (nDef->fluidViscosity >= 2);
            const std::uint16_t nMeta = GetBlockMeta(nx, ny, nz);
            if (isWater && nIsLava) {
                const BlockId resultId = ((nMeta & 0x07u) == 0) ? 14 : 4; // 黑曜石 / 圆石
                SetBlockState(nx, ny, nz, resultId, 0);
                recordChange(nx, ny, nz);
            } else if (!isWater && !nIsLava && d[1] == 1) {
                const BlockId resultId = (level == 0) ? 14 : 4;
                SetBlockState(wx, wy, wz, resultId, 0);
                recordChange(wx, wy, wz);
                return true;
            }
        }
    }

    // 1. 优先向正下方流动
    if (wy > 0) {
        const BlockId belowId = GetBlock(wx, wy - 1, wz);
        const BlockDef* belowDef = GetBlockDef(belowId);
        const bool canFlowDown = (belowId == kBlockAir) || (belowDef && !belowDef->solid && !belowDef->isFluid);
        if (canFlowDown) {
            SetBlockState(wx, wy - 1, wz, id, 0x08u);
            recordChange(wx, wy - 1, wz);
            return true;
        }
    }

    // 2. 水平 4 邻域扩散（满足无限水生成条件）
    if (level < maxSpread) {
        const std::uint16_t nextLevel = static_cast<std::uint16_t>(level + 1);
        for (const auto& hd : kHorizDirs) {
            const int nx = wx + hd[0];
            const int nz = wz + hd[1];
            const BlockId nId = GetBlock(nx, wy, nz);
            const BlockDef* nDef = GetBlockDef(nId);
            if (nId == kBlockAir || (nDef && !nDef->solid && !nDef->isFluid)) {
                // 检查 MC 无限水源规则：>=2 个正交邻接水源 + 下方实心或水源
                std::uint16_t spawnMeta = nextLevel;
                if (isWater) {
                    int sourceNeighbors = 0;
                    for (const auto& hd2 : kHorizDirs) {
                        const BlockId adjId = GetBlock(nx + hd2[0], wy, nz + hd2[1]);
                        if (adjId == id && (GetBlockMeta(nx + hd2[0], wy, nz + hd2[1]) & 0x0Fu) == 0) {
                            ++sourceNeighbors;
                        }
                    }
                    const BlockId bId = GetBlock(nx, wy - 1, nz);
                    const BlockDef* bDef = GetBlockDef(bId);
                    if (sourceNeighbors >= 2 && (bId == id || (bDef && bDef->solid))) {
                        spawnMeta = 0;
                    }
                }
                SetBlockState(nx, wy, nz, id, spawnMeta);
                recordChange(nx, wy, nz);
            } else if (nId == id) {
                const int nLvl = static_cast<int>(GetBlockMeta(nx, wy, nz) & 0x07u);
                if (nLvl > static_cast<int>(nextLevel)) {
                    SetBlockMeta(nx, wy, nz, nextLevel);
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
    return ch->redstonePower[VoxelChunk::Index(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ))];
}

void VoxelWorld::UpdateRedstoneNetwork(int wx, int wy, int wz, std::vector<IVec3>* outChanged) {
    struct RsNode {
        int x = 0, y = 0, z = 0;
        std::uint8_t power = 0;
    };

    // 在起点周围局部半径 24 格内收集信号源并执行 BFS 充能传播
    constexpr int kRadius = 24;
    std::queue<RsNode> q;
    std::vector<IVec3> affected;

    for (int dy = -8; dy <= 8; ++dy) {
        const int yy = wy + dy;
        if (yy < 0 || yy >= VoxelChunk::kSizeY) continue;
        for (int dz = -kRadius; dz <= kRadius; ++dz) {
            for (int dx = -kRadius; dx <= kRadius; ++dx) {
                const int xx = wx + dx, zz = wz + dz;
                const IVec2 cc = WorldToChunk(xx, zz);
                VoxelChunk* ch = GetChunk(cc.x, cc.y);
                if (!ch) continue;
                const int lx = kFloorMod(xx, VoxelChunk::kSizeX);
                const int lz = kFloorMod(zz, VoxelChunk::kSizeZ);
                const std::size_t idx = VoxelChunk::Index(lx, yy, lz);
                const BlockDef* def = GetBlockDef(ch->GetBlock(lx, yy, lz));
                if (!def) continue;

                if (def->isRedstonePowerSource) {
                    const std::uint16_t m = ch->GetMeta(lx, yy, lz);
                    const std::uint8_t emit = (m & 0x10u) ? 0 : 15; // bit4=1 表示熄灭/关闭
                    if (ch->redstonePower[idx] != emit) {
                        ch->redstonePower[idx] = emit;
                        ch->MarkSectionDirty(yy);
                        if (outChanged) outChanged->emplace_back(xx, yy, zz);
                    }
                    if (emit > 0) q.push({xx, yy, zz, emit});
                } else if (def->isRedstoneWire || def->isRedstoneConductor || def->isRedstoneRepeater) {
                    if (ch->redstonePower[idx] != 0) {
                        ch->redstonePower[idx] = 0;
                        affected.emplace_back(xx, yy, zz);
                    }
                }
            }
        }
    }

    auto setPower = [&](int x, int y, int z, std::uint8_t p) {
        const IVec2 cc = WorldToChunk(x, z);
        if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
            const int lx = kFloorMod(x, VoxelChunk::kSizeX);
            const int lz = kFloorMod(z, VoxelChunk::kSizeZ);
            ch->redstonePower[VoxelChunk::Index(lx, y, lz)] = p;
            ch->MarkSectionDirty(y);
            MarkChunkAndNeighborsDirty(x, z);
            if (outChanged) outChanged->emplace_back(x, y, z);
        }
    };

    while (!q.empty()) {
        const RsNode cur = q.front();
        q.pop();
        if (cur.power <= 1) continue;

        const BlockDef* curDef = GetBlockDef(GetBlock(cur.x, cur.y, cur.z));
        if (curDef && curDef->isRedstoneRepeater) {
            const std::uint16_t m = GetBlockMeta(cur.x, cur.y, cur.z);
            const int facing = static_cast<int>(m & 0x03u); // 0:+Z,1:-X,2:-Z,3:+X
            constexpr int kFwd[4][2] = {{0, 1}, {-1, 0}, {0, -1}, {1, 0}};
            const int fx = cur.x + kFwd[facing][0];
            const int fz = cur.z + kFwd[facing][1];
            const BlockDef* fDef = GetBlockDef(GetBlock(fx, cur.y, fz));
            if (fDef && (fDef->isRedstoneWire || fDef->isRedstoneConductor || fDef->isRedstoneRepeater)) {
                if (GetRedstonePower(fx, cur.y, fz) < 15) {
                    setPower(fx, cur.y, fz, 15);
                    q.push({fx, cur.y, fz, 15});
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
                // 从中继器背面输入
                if (d[0] == kFwd[facing][0] && d[2] == kFwd[facing][1]) {
                    if (GetRedstonePower(nx, ny, nz) < 15) {
                        setPower(nx, ny, nz, 15);
                        q.push({nx, ny, nz, 15});
                    }
                }
            } else if (nd->isRedstoneWire || nd->isRedstoneConductor) {
                const std::uint8_t nextP = (curDef && curDef->isRedstonePowerSource)
                    ? cur.power
                    : static_cast<std::uint8_t>(cur.power - 1);
                if (GetRedstonePower(nx, ny, nz) < nextP) {
                    setPower(nx, ny, nz, nextP);
                    q.push({nx, ny, nz, nextP});
                }
            }
        }
    }

    for (const IVec3& p : affected) {
        if (GetRedstonePower(p.x, p.y, p.z) == 0) {
            const IVec2 cc = WorldToChunk(p.x, p.z);
            if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
                ch->MarkSectionDirty(p.y);
                MarkChunkAndNeighborsDirty(p.x, p.z);
            }
            if (outChanged) outChanged->push_back(p);
        }
    }
}

VoxelTickResult VoxelWorld::StepSimulationTick(std::uint32_t randomTicksPerSection) {
    ++m_currentTick;
    VoxelTickResult res;
    res.currentTick = m_currentTick;

    auto& dim = CurrentDim();

    // 1. 取出并排序本刻到期的计划刻
    std::vector<ScheduledTickEntry> due;
    for (auto it = dim.scheduledTicks.begin(); it != dim.scheduledTicks.end(); ) {
        if (it->targetTick <= m_currentTick) {
            due.push_back(std::move(*it));
            it = dim.scheduledTicks.erase(it);
        } else {
            ++it;
        }
    }
    std::sort(due.begin(), due.end(), [](const ScheduledTickEntry& a, const ScheduledTickEntry& b) {
        return a.priority < b.priority;
    });

    for (const auto& entry : due) {
        const BlockId id = GetBlock(entry.pos.x, entry.pos.y, entry.pos.z);
        const std::uint16_t meta = GetBlockMeta(entry.pos.x, entry.pos.y, entry.pos.z);
        res.scheduledEvents.push_back({entry.pos, id, meta, false, entry.tag});
        if (entry.tag == "fluid") {
            StepFluidAt(entry.pos.x, entry.pos.y, entry.pos.z, &res.fluidUpdated);
        } else if (entry.tag == "redstone") {
            UpdateRedstoneNetwork(entry.pos.x, entry.pos.y, entry.pos.z, &res.redstoneUpdated);
        }
    }

    // 2. 每个加载区块每个 Section 执行固定数量的确定性随机刻（作物生长/树叶衰减/草蔓延）
    if (randomTicksPerSection > 0) {
        for (const auto& kv : dim.chunks) {
            const VoxelChunk& ch = kv.second;
            const int baseX = ch.cx * VoxelChunk::kSizeX;
            const int baseZ = ch.cz * VoxelChunk::kSizeZ;
            for (int sec = 0; sec < VoxelChunk::kSectionCount; ++sec) {
                for (std::uint32_t k = 0; k < randomTicksPerSection; ++k) {
                    const std::uint32_t r = NextFastRand(m_randomState);
                    const int lx = static_cast<int>(r & 0x0Fu);
                    const int lz = static_cast<int>((r >> 4) & 0x0Fu);
                    const int ly = sec * VoxelChunk::kSectionHeight + static_cast<int>((r >> 8) & 0x0Fu);
                    const BlockId id = ch.GetBlock(lx, ly, lz);
                    if (id == kBlockAir) continue;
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

VoxelStructure VoxelWorld::CaptureStructure(const IVec3& minPos, const IVec3& maxPos, const std::string& name) const {
    const IVec3 lo = glm::min(minPos, maxPos);
    const IVec3 hi = glm::max(minPos, maxPos);
    VoxelStructure st;
    st.name = name;
    st.size = (hi - lo) + IVec3(1, 1, 1);
    for (int y = lo.y; y <= hi.y; ++y) {
        for (int z = lo.z; z <= hi.z; ++z) {
            for (int x = lo.x; x <= hi.x; ++x) {
                const BlockId id = GetBlock(x, y, z);
                const std::uint16_t meta = GetBlockMeta(x, y, z);
                const std::string be = GetBlockEntityData(x, y, z);
                if (id == kBlockAir && be.empty()) continue;
                st.cells.push_back({IVec3(x - lo.x, y - lo.y, z - lo.z), id, meta, be});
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
        if (def && def->shape == BlockShape::Stair) {
            rotatedMeta = static_cast<std::uint16_t>((cell.meta & ~0x03u) | ((cell.meta + rot) & 0x03u));
        }

        const int wx = origin.x + rx;
        const int wy = origin.y + cell.offset.y;
        const int wz = origin.z + rz;
        SetBlockState(wx, wy, wz, cell.blockId, rotatedMeta);
        if (!cell.blockEntityJson.empty()) {
            SetBlockEntityData(wx, wy, wz, cell.blockEntityJson);
        }
    }
}

std::vector<std::uint8_t> VoxelWorld::SerializeChunkRle(int cx, int cz) const {
    const VoxelChunk* ch = GetChunk(cx, cz);
    if (!ch) return {};

    std::vector<std::uint8_t> out;
    out.reserve(512);
    auto appendPod = [&](const auto& v) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        out.insert(out.end(), p, p + sizeof(v));
    };

    bool hasMeta = false;
    for (std::uint16_t m : ch->meta) {
        if (m != 0) { hasMeta = true; break; }
    }
    bool uniformBiome = true;
    const std::uint8_t b0 = ch->biomes[0];
    for (std::uint8_t b : ch->biomes) {
        if (b != b0) { uniformBiome = false; break; }
    }
    const bool hasBlockEntities = !ch->blockEntities.empty();
    const std::uint8_t flags = static_cast<std::uint8_t>(
        (hasMeta ? 1u : 0u) | (uniformBiome ? 2u : 0u) | (hasBlockEntities ? 4u : 0u)
    );

    appendPod(kChunkMagic);
    appendPod(kChunkVersionV2);
    appendPod(static_cast<std::int32_t>(cx));
    appendPod(static_cast<std::int32_t>(cz));
    appendPod(flags);

    std::size_t i = 0;
    while (i < VoxelChunk::kVolume) {
        const BlockId id = ch->blocks[i];
        std::uint16_t run = 1;
        while (i + run < VoxelChunk::kVolume && ch->blocks[i + run] == id && run < 65535u) {
            ++run;
        }
        appendPod(id);
        appendPod(run);
        i += run;
    }

    if (hasMeta) {
        std::size_t mi = 0;
        while (mi < VoxelChunk::kVolume) {
            const std::uint16_t mv = ch->meta[mi];
            std::uint16_t run = 1;
            while (mi + run < VoxelChunk::kVolume && ch->meta[mi + run] == mv && run < 65535u) {
                ++run;
            }
            appendPod(mv);
            appendPod(run);
            mi += run;
        }
    }

    if (uniformBiome) {
        appendPod(b0);
    } else {
        out.insert(out.end(), ch->biomes.begin(), ch->biomes.end());
    }

    if (hasBlockEntities) {
        appendPod(static_cast<std::uint32_t>(ch->blockEntities.size()));
        for (const auto& kv : ch->blockEntities) {
            appendPod(kv.first);
            appendPod(static_cast<std::uint32_t>(kv.second.size()));
            out.insert(out.end(), kv.second.begin(), kv.second.end());
        }
    }
    return out;
}

bool VoxelWorld::DeserializeChunkRle(const std::uint8_t* data, std::size_t size, int* outCx, int* outCz) {
    if (!data || size < 14) return false;
    std::size_t offset = 0;
    auto readPod = [&](auto& v) -> bool {
        if (offset + sizeof(v) > size) return false;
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
    }

    VoxelChunk& ch = GetOrCreateChunk(cx, cz);
    ch.blocks.fill(kBlockAir);
    ch.meta.fill(0);
    ch.biomes.fill(0);
    ch.blockEntities.clear();

    const std::size_t expectedVol = (ver == kChunkVersionV1) ? (16u * 128u * 16u) : VoxelChunk::kVolume;
    std::size_t writeIdx = 0;
    while (offset < size && writeIdx < expectedVol) {
        BlockId id = 0;
        std::uint16_t run = 0;
        if (!readPod(id) || !readPod(run)) return false;
        if (writeIdx + run > expectedVol) return false;
        std::fill_n(ch.blocks.begin() + static_cast<std::ptrdiff_t>(writeIdx), run, id);
        writeIdx += run;
    }
    if (writeIdx != expectedVol) return false;

    if (ver == kChunkVersionV2) {
        if (flags & 1u) {
            std::size_t mIdx = 0;
            while (offset < size && mIdx < VoxelChunk::kVolume) {
                std::uint16_t mv = 0;
                std::uint16_t run = 0;
                if (!readPod(mv) || !readPod(run)) return false;
                if (mIdx + run > VoxelChunk::kVolume) return false;
                std::fill_n(ch.meta.begin() + static_cast<std::ptrdiff_t>(mIdx), run, mv);
                mIdx += run;
            }
            if (mIdx != VoxelChunk::kVolume) return false;
        }
        if (flags & 2u) {
            std::uint8_t b0 = 0;
            if (!readPod(b0)) return false;
            ch.biomes.fill(b0);
        } else {
            if (offset + ch.biomes.size() > size) return false;
            std::memcpy(ch.biomes.data(), data + offset, ch.biomes.size());
            offset += ch.biomes.size();
        }
        if (flags & 4u) {
            std::uint32_t beCount = 0;
            if (!readPod(beCount)) return false;
            for (std::uint32_t i = 0; i < beCount; ++i) {
                std::uint32_t idx = 0;
                std::uint32_t len = 0;
                if (!readPod(idx) || !readPod(len)) return false;
                if (offset + len > size) return false;
                ch.blockEntities[idx] = std::string(reinterpret_cast<const char*>(data + offset), len);
                offset += len;
            }
        }
    }

    ch.meshDirty = true;
    ch.sectionDirty.fill(true);
    RecomputeLightingForChunk(cx, cz);
    if (outCx) *outCx = cx;
    if (outCz) *outCz = cz;
    return true;
}

} // namespace vipterra
