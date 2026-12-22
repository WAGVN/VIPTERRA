/**
 * @file VoxelWorld.cpp
 * @brief 生产级体素世界系统实现（双通道 BFS 光照、隐藏面剔除+平滑 AO、DDA 拾取与 RLE 压缩）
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

namespace vipterra {
namespace {

constexpr std::uint32_t kChunkMagic = 0x4B484356u; // 'VCHK'
constexpr std::uint16_t kChunkVersion = 1;

constexpr int kFloorDiv(int a, int b) noexcept {
    return (a >= 0) ? (a / b) : ((a - b + 1) / b);
}

constexpr int kFloorMod(int a, int b) noexcept {
    const int r = a % b;
    return (r < 0) ? (r + b) : r;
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

} // namespace

VoxelWorld::VoxelWorld() {
    RegisterDefaultBlocks();
}

void VoxelWorld::RegisterDefaultBlocks() {
    m_registry.clear();
    // 面序：+X, -X, +Y, -Y, +Z, -Z
    RegisterBlock(0, BlockDef{"Air", false, false, false, false, 0, 0.0f, {0,0,0,0,0,0}});
    RegisterBlock(1, BlockDef{"Grass", true, true, false, false, 0, 0.6f, {1, 1, 0, 2, 1, 1}});
    RegisterBlock(2, BlockDef{"Dirt", true, true, false, false, 0, 0.5f, {2, 2, 2, 2, 2, 2}});
    RegisterBlock(3, BlockDef{"Stone", true, true, false, false, 0, 1.5f, {3, 3, 3, 3, 3, 3}});
    RegisterBlock(4, BlockDef{"Cobblestone", true, true, false, false, 0, 2.0f, {4, 4, 4, 4, 4, 4}});
    RegisterBlock(5, BlockDef{"OakWood", true, true, false, false, 0, 2.0f, {6, 6, 5, 5, 6, 6}});
    RegisterBlock(6, BlockDef{"OakLeaves", true, false, false, true, 0, 0.2f, {7, 7, 7, 7, 7, 7}});
    RegisterBlock(7, BlockDef{"Sand", true, true, false, false, 0, 0.5f, {8, 8, 8, 8, 8, 8}});
    RegisterBlock(8, BlockDef{"Water", false, false, true, false, 0, 100.0f, {9, 9, 9, 9, 9, 9}, Vec4(0.32f, 0.64f, 0.96f, 0.72f)});
    RegisterBlock(9, BlockDef{"Glass", true, false, false, true, 0, 0.3f, {10, 10, 10, 10, 10, 10}});
    RegisterBlock(10, BlockDef{"CoalOre", true, true, false, false, 0, 3.0f, {11, 11, 11, 11, 11, 11}});
    RegisterBlock(11, BlockDef{"IronOre", true, true, false, false, 0, 3.0f, {12, 12, 12, 12, 12, 12}});
    RegisterBlock(12, BlockDef{"Glowstone", true, true, false, false, 15, 0.3f, {13, 13, 13, 13, 13, 13}});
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
    for (auto& kv : m_chunks) {
        kv.second.meshDirty = true;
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

    // 0: 草方块顶面（绿色像素纹理）
    paintTile(0, [](int, int, float j) { return Vec4(92 + j, 158 + j, 62 + j * 0.6f, 255); });
    // 1: 草方块侧面（顶部草边 + 下方泥土）
    paintTile(1, [](int, int y, float j) {
        if (y < 4) return Vec4(92 + j, 158 + j, 62 + j * 0.6f, 255);
        return Vec4(122 + j, 85 + j * 0.7f, 56 + j * 0.5f, 255);
    });
    // 2: 泥土
    paintTile(2, [](int, int, float j) { return Vec4(122 + j, 85 + j * 0.7f, 56 + j * 0.5f, 255); });
    // 3: 石头
    paintTile(3, [](int, int, float j) { return Vec4(132 + j, 134 + j, 136 + j, 255); });
    // 4: 圆石（带砌缝线）
    paintTile(4, [](int x, int y, float j) {
        const bool seam = (y % 8 == 0) || ((x + (y / 8) * 4) % 8 == 0);
        const float mul = seam ? 0.68f : 1.0f;
        return Vec4((125 + j) * mul, (125 + j) * mul, (128 + j) * mul, 255);
    });
    // 5: 木头顶/底年轮
    paintTile(5, [](int x, int y, float j) {
        const int r = std::max(std::abs(x - 7), std::abs(y - 7));
        return (r % 2 == 0) ? Vec4(180 + j * 0.5f, 144 + j * 0.5f, 92 + j * 0.4f, 255)
                            : Vec4(142 + j * 0.5f, 108 + j * 0.5f, 68 + j * 0.4f, 255);
    });
    // 6: 木头树皮纹
    paintTile(6, [](int x, int, float j) {
        const float stripe = (x % 3 == 0) ? -14.0f : 6.0f;
        return Vec4(104 + j + stripe, 78 + j + stripe * 0.8f, 48 + j * 0.5f, 255);
    });
    // 7: 树叶
    paintTile(7, [](int x, int y, float j) {
        const bool gap = ((x + y * 3) % 7 == 0);
        return gap ? Vec4(44, 88, 34, 255) : Vec4(68 + j, 132 + j, 52 + j * 0.6f, 255);
    });
    // 8: 沙子
    paintTile(8, [](int, int, float j) { return Vec4(219 + j * 0.7f, 206 + j * 0.7f, 152 + j * 0.6f, 255); });
    // 9: 水面
    paintTile(9, [](int x, int y, float j) {
        const float wave = ((x + y) % 5 == 0) ? 18.0f : 0.0f;
        return Vec4(58 + j * 0.4f + wave, 128 + j * 0.4f + wave, 224 + j * 0.4f, 192);
    });
    // 10: 玻璃
    paintTile(10, [](int x, int y, float) {
        const bool edge = (x == 0 || y == 0 || x == 15 || y == 15 || (x + y == 10));
        return edge ? Vec4(220, 240, 248, 240) : Vec4(180, 220, 235, 110);
    });
    // 11: 煤矿石
    paintTile(11, [](int x, int y, float j) {
        const bool ore = (x >= 4 && x <= 11 && y >= 4 && y <= 11 && ((x * 3 + y) % 4 == 0));
        return ore ? Vec4(36, 36, 40, 255) : Vec4(130 + j, 132 + j, 135 + j, 255);
    });
    // 12: 铁矿石
    paintTile(12, [](int x, int y, float j) {
        const bool ore = (x >= 3 && x <= 12 && y >= 3 && y <= 12 && ((x * 5 + y * 2) % 5 == 0));
        return ore ? Vec4(208, 174, 144, 255) : Vec4(130 + j, 132 + j, 135 + j, 255);
    });
    // 13: 荧光石/火把亮块
    paintTile(13, [](int x, int y, float j) {
        const int d = std::abs(x - 7) + std::abs(y - 7);
        const float glow = (d < 6) ? 250.0f : 210.0f;
        return Vec4(glow, std::min(255.0f, glow - 22.0f + j * 0.4f), 118 + j, 255);
    });
    // 14..15: 备用砖/网格块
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

void VoxelWorld::Clear(World* ecsWorld) {
    if (ecsWorld) {
        for (auto& kv : m_chunks) {
            if (!kv.second.opaqueEntity.IsNull() && ecsWorld->IsAlive(kv.second.opaqueEntity)) {
                ecsWorld->DestroyEntity(kv.second.opaqueEntity);
            }
            if (!kv.second.liquidEntity.IsNull() && ecsWorld->IsAlive(kv.second.liquidEntity)) {
                ecsWorld->DestroyEntity(kv.second.liquidEntity);
            }
        }
    }
    m_chunks.clear();
}

VoxelChunk* VoxelWorld::GetChunk(int cx, int cz) {
    auto it = m_chunks.find(PackChunkKey(cx, cz));
    return (it != m_chunks.end()) ? &it->second : nullptr;
}

const VoxelChunk* VoxelWorld::GetChunk(int cx, int cz) const {
    auto it = m_chunks.find(PackChunkKey(cx, cz));
    return (it != m_chunks.end()) ? &it->second : nullptr;
}

VoxelChunk& VoxelWorld::GetOrCreateChunk(int cx, int cz) {
    const std::uint64_t key = PackChunkKey(cx, cz);
    auto [it, inserted] = m_chunks.try_emplace(key);
    if (inserted) {
        it->second.cx = cx;
        it->second.cz = cz;
        it->second.meshDirty = true;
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

void VoxelWorld::SetSunLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return;
    const IVec2 cc = WorldToChunk(wx, wz);
    if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
        ch->SetSunLight(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ), v);
        ch->meshDirty = true;
    }
}

void VoxelWorld::SetBlockLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept {
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return;
    const IVec2 cc = WorldToChunk(wx, wz);
    if (VoxelChunk* ch = GetChunk(cc.x, cc.y)) {
        ch->SetBlockLight(kFloorMod(wx, VoxelChunk::kSizeX), wy, kFloorMod(wz, VoxelChunk::kSizeZ), v);
        ch->meshDirty = true;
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
    if (wy < 0 || wy >= VoxelChunk::kSizeY) return false;
    const IVec2 cc = WorldToChunk(wx, wz);
    VoxelChunk& ch = GetOrCreateChunk(cc.x, cc.y);
    const int lx = kFloorMod(wx, VoxelChunk::kSizeX);
    const int lz = kFloorMod(wz, VoxelChunk::kSizeZ);
    const BlockId oldId = ch.GetBlock(lx, wy, lz);
    if (oldId == id) return false;

    ch.SetBlock(lx, wy, lz, id);
    MarkChunkAndNeighborsDirty(wx, wz);
    PropagateLightUpdate(wx, wy, wz, oldId, id);
    return true;
}

void VoxelWorld::PropagateLightUpdate(int wx, int wy, int wz, BlockId oldId, BlockId newId) {
    const BlockDef* oldDef = GetBlockDef(oldId);
    const BlockDef* newDef = GetBlockDef(newId);
    const std::uint8_t oldEmit = oldDef ? oldDef->lightEmission : 0;
    const std::uint8_t newEmit = newDef ? newDef->lightEmission : 0;
    const bool newOpaque = newDef && newDef->opaque;

    // 1. 方块自发光（火把/荧光石）双阶段 BFS 移除与重播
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

void VoxelWorld::RecomputeAllLighting() {
    std::queue<LightNode> sunQ;
    std::queue<LightNode> blockQ;

    for (auto& kv : m_chunks) {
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
    const int baseX = cx * VoxelChunk::kSizeX;
    const int baseZ = cz * VoxelChunk::kSizeZ;
    constexpr int kSeaLevel = 34;

    for (int lz = 0; lz < VoxelChunk::kSizeZ; ++lz) {
        for (int lx = 0; lx < VoxelChunk::kSizeX; ++lx) {
            const int wx = baseX + lx;
            const int wz = baseZ + lz;
            const float cont = Noise::Fbm2D(static_cast<float>(wx) * 0.008f, static_cast<float>(wz) * 0.008f, 4, 2.0f, 0.5f, seed);
            const float detail = Noise::Fbm2D(static_cast<float>(wx) * 0.032f, static_cast<float>(wz) * 0.032f, 3, 2.0f, 0.5f, seed + 17u);
            const int surfaceH = std::clamp(38 + static_cast<int>(cont * 20.0f + detail * 6.0f), 8, VoxelChunk::kSizeY - 12);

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

            // 程序化简易橡树（保持在区块内部 lx/lz ∈ [2, 13] 避免截断）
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

    for (auto it = m_chunks.begin(); it != m_chunks.end();) {
        const int dx = std::abs(it->second.cx - center.x);
        const int dz = std::abs(it->second.cz - center.y);
        if (dx > unloadRadiusChunks || dz > unloadRadiusChunks) {
            if (ecsWorld) {
                if (!it->second.opaqueEntity.IsNull() && ecsWorld->IsAlive(it->second.opaqueEntity)) {
                    ecsWorld->DestroyEntity(it->second.opaqueEntity);
                }
                if (!it->second.liquidEntity.IsNull() && ecsWorld->IsAlive(it->second.liquidEntity)) {
                    ecsWorld->DestroyEntity(it->second.liquidEntity);
                }
            }
            it = m_chunks.erase(it);
        } else {
            ++it;
        }
    }

    bool loadedAny = false;
    for (int dz = -loadRadiusChunks; dz <= loadRadiusChunks; ++dz) {
        for (int dx = -loadRadiusChunks; dx <= loadRadiusChunks; ++dx) {
            const int cx = center.x + dx;
            const int cz = center.y + dz;
            if (!GetChunk(cx, cz)) {
                GenerateChunkTerrain(cx, cz, seed);
                loadedAny = true;
            }
        }
    }
    if (loadedAny) {
        RecomputeAllLighting();
    }
}

void VoxelWorld::RebuildChunkMeshes(int cx, int cz, MeshData& outOpaque, MeshData& outLiquid) const {
    outOpaque = MeshData{};
    outOpaque.name = "VoxelChunkOpaque_" + std::to_string(cx) + "_" + std::to_string(cz);
    outLiquid = MeshData{};
    outLiquid.name = "VoxelChunkLiquid_" + std::to_string(cx) + "_" + std::to_string(cz);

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

        const float sun = static_cast<float>(GetSunLight(airPos.x, airPos.y, airPos.z)) / 15.0f;
        const float blk = static_cast<float>(GetBlockLight(airPos.x, airPos.y, airPos.z)) / 15.0f;

        // 组合日光与温暖火把光（保证完全处于地下暗洞时依然保持可辨识最小环境底光）
        const float sunTerm = 0.16f + 0.84f * sun;
        const Vec3 sunRgb(sunTerm, sunTerm, std::min(1.0f, sunTerm * 1.03f));
        const Vec3 torchRgb = Vec3(1.0f, 0.78f, 0.45f) * (blk * 1.15f);
        const Vec3 lightRgb = glm::max(sunRgb, torchRgb) * (ao * fb.shade);
        outLum = ao * std::max(sunTerm, blk);
        return Vec4(glm::clamp(lightRgb, Vec3(0.05f), Vec3(1.15f)), 1.0f);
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
                // 区块内部局部坐标围绕 [0..16] 生成，区块实体定位在 (cx*16, 0, cz*16)
                const Vec3 blockCenter(static_cast<float>(lx) + 0.5f, static_cast<float>(ly) + 0.5f, static_cast<float>(lz) + 0.5f);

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

                    const Vec3 faceCenter = blockCenter + fb.normal * 0.5f;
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

                    MeshData& target = def->liquid ? outLiquid : outOpaque;
                    AppendVertexAOQuad(
                        target,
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
                }
            }
        }
    }

    outOpaque.RecomputeBounds();
    outLiquid.RecomputeBounds();
}

void VoxelWorld::SyncToWorld(World& world, AssetManager& assets, SceneRenderer* renderer, PhysicsWorld* physics) {
    for (auto& kv : m_chunks) {
        VoxelChunk& ch = kv.second;
        if (!ch.meshDirty) continue;

        MeshData opaqueMesh;
        MeshData liquidMesh;
        RebuildChunkMeshes(ch.cx, ch.cz, opaqueMesh, liquidMesh);

        const std::string tagBase = std::to_string(ch.cx) + "_" + std::to_string(ch.cz);
        const std::string opaqueKey = "voxel_chunk://" + tagBase + "_opaque";
        const std::string liquidKey = "voxel_chunk://" + tagBase + "_liquid";
        const Vec3 chunkOrigin(static_cast<float>(ch.cx * VoxelChunk::kSizeX), 0.0f, static_cast<float>(ch.cz * VoxelChunk::kSizeZ));

        auto setupMaterial = [&](PbrMaterialData& mat, bool isLiquid) {
            mat.name = isLiquid ? "VoxelWaterMat" : "VoxelOpaqueMat";
            mat.baseColorTexture = m_atlasTextureKey;
            mat.nearestFilter = true;
            mat.metallicFactor = 0.0f;
            mat.roughnessFactor = isLiquid ? 0.15f : 0.92f;
            mat.alphaMode = isLiquid ? AlphaMode::Blend : AlphaMode::Mask;
            mat.alphaCutoff = 0.5f;
        };

        if (!opaqueMesh.indices.empty()) {
            assets.RegisterMesh(opaqueKey, std::move(opaqueMesh));
            if (renderer) renderer->InvalidateMesh(opaqueKey);

            if (ch.opaqueEntity.IsNull() || !world.IsAlive(ch.opaqueEntity)) {
                ch.opaqueEntity = world.CreateEntity("VoxelChunk_" + tagBase);
                if (auto* tag = world.GetComponent<TagComponent>(ch.opaqueEntity)) tag->tag = "Voxel";
                auto& mr = world.AddComponent<MeshRendererComponent>(ch.opaqueEntity);
                mr.meshPath = opaqueKey;
                setupMaterial(mr.material, false);
                auto& rb = world.AddComponent<RigidBodyComponent>(ch.opaqueEntity);
                rb.motionType = BodyMotionType::Static;
                auto& col = world.AddComponent<ColliderComponent>(ch.opaqueEntity);
                col.shapeType = ColliderShapeType::Mesh;
                col.meshAssetKey = opaqueKey;
            }
            if (auto* tf = world.GetComponent<TransformComponent>(ch.opaqueEntity)) {
                tf->position = chunkOrigin;
                tf->dirty = true;
            }
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.opaqueEntity)) {
                mr->meshPath = opaqueKey;
                mr->visible = true;
                setupMaterial(mr->material, false);
            }
            if (auto* col = world.GetComponent<ColliderComponent>(ch.opaqueEntity)) {
                col->shapeType = ColliderShapeType::Mesh;
                col->meshAssetKey = opaqueKey;
            }
        } else if (!ch.opaqueEntity.IsNull() && world.IsAlive(ch.opaqueEntity)) {
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.opaqueEntity)) {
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
                mr.meshPath = liquidKey;
                mr.castShadows = false;
                setupMaterial(mr.material, true);
            }
            if (auto* tf = world.GetComponent<TransformComponent>(ch.liquidEntity)) {
                tf->position = chunkOrigin;
                tf->dirty = true;
            }
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.liquidEntity)) {
                mr->meshPath = liquidKey;
                mr->visible = true;
                setupMaterial(mr->material, true);
            }
        } else if (!ch.liquidEntity.IsNull() && world.IsAlive(ch.liquidEntity)) {
            if (auto* mr = world.GetComponent<MeshRendererComponent>(ch.liquidEntity)) {
                mr->visible = false;
            }
        }

        ch.meshDirty = false;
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
                if (def && (def->solid || (hitLiquids && def->liquid))) {
                    hit.hit = true;
                    hit.blockPos = IVec3(x, y, z);
                    hit.faceNormal = normal;
                    hit.placePos = hit.blockPos + normal;
                    hit.blockId = id;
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

std::vector<std::uint8_t> VoxelWorld::SerializeChunkRle(int cx, int cz) const {
    const VoxelChunk* ch = GetChunk(cx, cz);
    if (!ch) return {};

    std::vector<std::uint8_t> out;
    out.reserve(512);
    auto appendPod = [&](const auto& v) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        out.insert(out.end(), p, p + sizeof(v));
    };

    appendPod(kChunkMagic);
    appendPod(kChunkVersion);
    appendPod(static_cast<std::int32_t>(cx));
    appendPod(static_cast<std::int32_t>(cz));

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
    if (magic != kChunkMagic || ver != kChunkVersion) return false;

    VoxelChunk& ch = GetOrCreateChunk(cx, cz);
    std::size_t writeIdx = 0;
    while (offset < size && writeIdx < VoxelChunk::kVolume) {
        BlockId id = 0;
        std::uint16_t run = 0;
        if (!readPod(id) || !readPod(run)) return false;
        if (writeIdx + run > VoxelChunk::kVolume) return false;
        std::fill_n(ch.blocks.begin() + static_cast<std::ptrdiff_t>(writeIdx), run, id);
        writeIdx += run;
    }
    if (writeIdx != VoxelChunk::kVolume) return false;

    ch.meshDirty = true;
    RecomputeAllLighting();
    if (outCx) *outCx = cx;
    if (outCz) *outCz = cz;
    return true;
}

} // namespace vipterra
