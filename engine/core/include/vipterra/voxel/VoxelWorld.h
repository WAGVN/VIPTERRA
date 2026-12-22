#pragma once
/**
 * @file VoxelWorld.h
 * @brief 生产级体素世界系统（Minecraft 类沙盒游戏核心引擎底座）
 * @details
 *  核心能力：
 *   - 16×128×16 分块存储与方块注册表（支持实体/液体/镂空/光源属性与 6 面图集索引）；
 *   - 双通道 6 邻域 BFS 光照传播与移除（0..15 日光衰减 + 0..15 火把/荧光方块热光源传播）；
 *   - 隐藏面剔除 + 4 采样每顶点平滑体素 AO（带各向异性对角线翻转优化）；
 *   - 3D 整数空间 Amanatides-Woo DDA 精确射线拾取（同时返回命中方块与可放置邻接位）；
 *   - 区块级流式加载/卸载与游程编码（RLE）二进制序列化，支持网络同步与存档持久化。
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

class SceneRenderer;
class PhysicsWorld;

using BlockId = std::uint16_t;
constexpr BlockId kBlockAir = 0;

/// 方块定义描述符（每个方块 6 个面的图集索引顺序：+X, -X, +Y, -Y, +Z, -Z）
struct BlockDef {
    std::string name;
    bool solid = true;         // 是否参与物理碰撞
    bool opaque = true;        // 是否遮挡邻面网格与光线传播
    bool liquid = false;       // 是否进入半透明水体子网格
    bool cutout = false;       // 树叶/玻璃镂空标记
    std::uint8_t lightEmission = 0; // 自发光等级 0..15（火把=15）
    float hardness = 1.0f;
    std::array<std::uint16_t, 6> faceTiles{0, 0, 0, 0, 0, 0};
    Vec4 tint{1.0f, 1.0f, 1.0f, 1.0f};
};

/// 单个 16×128×16 体素区块数据
struct VoxelChunk {
    static constexpr int kSizeX = 16;
    static constexpr int kSizeY = 128;
    static constexpr int kSizeZ = 16;
    static constexpr std::size_t kVolume = static_cast<std::size_t>(kSizeX) * kSizeY * kSizeZ;

    int cx = 0;
    int cz = 0;
    std::array<BlockId, kVolume> blocks{};
    std::array<std::uint8_t, kVolume> light{}; // 高 4 位日光 (0..15)，低 4 位方块光源 (0..15)
    bool meshDirty = true;

    Entity opaqueEntity = Entity::Null();
    Entity liquidEntity = Entity::Null();

    static std::size_t Index(int lx, int ly, int lz) noexcept {
        return (static_cast<std::size_t>(ly) * kSizeZ + static_cast<std::size_t>(lz)) * kSizeX
             + static_cast<std::size_t>(lx);
    }

    BlockId GetBlock(int lx, int ly, int lz) const noexcept {
        return blocks[Index(lx, ly, lz)];
    }

    void SetBlock(int lx, int ly, int lz, BlockId id) noexcept {
        blocks[Index(lx, ly, lz)] = id;
    }

    std::uint8_t GetSunLight(int lx, int ly, int lz) const noexcept {
        return static_cast<std::uint8_t>((light[Index(lx, ly, lz)] >> 4) & 0x0Fu);
    }

    std::uint8_t GetBlockLight(int lx, int ly, int lz) const noexcept {
        return static_cast<std::uint8_t>(light[Index(lx, ly, lz)] & 0x0Fu);
    }

    void SetSunLight(int lx, int ly, int lz, std::uint8_t v) noexcept {
        auto& cell = light[Index(lx, ly, lz)];
        cell = static_cast<std::uint8_t>((cell & 0x0Fu) | ((v & 0x0Fu) << 4));
    }

    void SetBlockLight(int lx, int ly, int lz, std::uint8_t v) noexcept {
        auto& cell = light[Index(lx, ly, lz)];
        cell = static_cast<std::uint8_t>((cell & 0xF0u) | (v & 0x0Fu));
    }
};

/// 精确体素 DDA 射线拾取结果
struct VoxelRaycastHit {
    bool hit = false;
    IVec3 blockPos{0, 0, 0};
    IVec3 placePos{0, 0, 0};
    IVec3 faceNormal{0, 0, 0};
    BlockId blockId = kBlockAir;
    float distance = 0.0f;
    Vec3 hitPoint{0.0f};
};

class VoxelWorld {
public:
    VoxelWorld();

    /// 注册默认基础方块（0=Air..12=Glowstone/Torch）
    void RegisterDefaultBlocks();

    /// 注册或覆盖方块定义（返回分配或指定的 BlockId）
    BlockId RegisterBlock(BlockId id, BlockDef def);
    const BlockDef* GetBlockDef(BlockId id) const;

    /// 配置 Adobe 导出的像素块图集路径与行列切分数
    void ConfigureAtlas(const std::string& textureKey, int cols, int rows);
    const std::string& GetAtlasTextureKey() const noexcept { return m_atlasTextureKey; }

    /// 生成内置默认 4×4 (64×64) 像素块图集并注册到 AssetManager（方便快速验证）
    void BuildDefaultAtlas(AssetManager& assets, SceneRenderer* renderer = nullptr);

    /// 清空全部体素区块与待渲染实体引用
    void Clear(World* ecsWorld = nullptr);

    /// 获取或创建区块（cx, cz）
    VoxelChunk* GetChunk(int cx, int cz);
    const VoxelChunk* GetChunk(int cx, int cz) const;
    VoxelChunk& GetOrCreateChunk(int cx, int cz);

    /// 按世界整型体素坐标读写方块并自动传播双通道光照
    bool SetBlock(int wx, int wy, int wz, BlockId id);
    BlockId GetBlock(int wx, int wy, int wz) const;
    std::uint8_t GetSunLight(int wx, int wy, int wz) const;
    std::uint8_t GetBlockLight(int wx, int wy, int wz) const;

    /// 生成程序化生物群系体素地形（山地 fBm + 3D 洞穴 + 矿脉 + 水体 + 树木）
    void GenerateChunkTerrain(int cx, int cz, std::uint32_t seed = 1337u);

    /// 全区块重算天光与内置光源传播
    void RecomputeAllLighting();

    /// 按玩家位置动态流式加载/卸载周边区块
    void UpdateStreaming(
        const Vec3& viewerPos,
        int loadRadiusChunks,
        int unloadRadiusChunks,
        std::uint32_t seed = 1337u,
        World* ecsWorld = nullptr
    );

    /// 为单个区块重建不透明网格与水体透明网格（含隐藏面剔除与 4 采样平滑 AO）
    void RebuildChunkMeshes(int cx, int cz, MeshData& outOpaque, MeshData& outLiquid) const;

    /// 将所有脏区块同步到 ECS 实体、AssetManager 网格缓存、SceneRenderer 与 Jolt 物理
    void SyncToWorld(World& world, AssetManager& assets, SceneRenderer* renderer = nullptr, PhysicsWorld* physics = nullptr);

    /// Amanatides-Woo 3D 体素精确 DDA 射线检测
    VoxelRaycastHit Raycast(
        const Vec3& origin,
        const Vec3& direction,
        float maxDistance = 64.0f,
        bool hitLiquids = false
    ) const;

    /// 区块 RLE 游程压缩与解压（格式：'VCHK' + version + cx + cz + [uint16 blockId, uint16 count]...）
    std::vector<std::uint8_t> SerializeChunkRle(int cx, int cz) const;
    bool DeserializeChunkRle(const std::uint8_t* data, std::size_t size, int* outCx = nullptr, int* outCz = nullptr);

    std::size_t GetChunkCount() const noexcept { return m_chunks.size(); }

    static IVec2 WorldToChunk(int wx, int wz) noexcept;

private:
    static std::uint64_t PackChunkKey(int cx, int cz) noexcept;
    bool IsSolidAt(int wx, int wy, int wz) const noexcept;
    bool IsOpaqueAt(int wx, int wy, int wz) const noexcept;
    void SetSunLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept;
    void SetBlockLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept;
    void MarkChunkAndNeighborsDirty(int wx, int wz) noexcept;
    void PropagateLightUpdate(int wx, int wy, int wz, BlockId oldId, BlockId newId);

    std::unordered_map<BlockId, BlockDef> m_registry;
    std::unordered_map<std::uint64_t, VoxelChunk> m_chunks;

    std::string m_atlasTextureKey = "voxel://default_atlas";
    int m_atlasCols = 4;
    int m_atlasRows = 4;
};

} // namespace vipterra
