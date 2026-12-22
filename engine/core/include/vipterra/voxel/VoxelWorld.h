#pragma once
/**
 * @file VoxelWorld.h
 * @brief 生产级体素世界系统（支持 1:1 复刻 Minecraft 1.14.4 核心底座）
 * @details
 *  核心能力：
 *   - 16×256×16 分块（16 个 16³ Section）、方块状态 meta、2D 生物群系、方块实体 JSON 存储；
 *   - 8 种方块几何体（全立方体 / 十字植物 / 上下双半砖 / 4向楼梯 / 火把 / 薄层 / 自动连通栅栏 / 自定义盒体）；
 *   - 独立渲染网格（Opaque / Cutout / Liquid）与独立物理碰撞网格（修改方块即时失效重建 Jolt 碰撞）；
 *   - 双通道 6 邻域 BFS 光照传播/移除 + 跨区块边界标脏修复 + 动态昼夜天光倍率 + 局部流式光照；
 *   - 多维度隔离（主世界 0 / 下界 -1 / 末地 1）、计划刻与随机刻、流体扩散（含无限水与黑曜石/圆石反应）、红石 0..15 信号网、结构模板旋转镜像落盘；
 *   - Amanatides-Woo 3D DDA 精确射线拾取与 RLE V1/V2 兼容区块持久化。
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

/// 方块几何形状分类（支持 Minecraft 1.14.4 全部常规与非立方体方块）
enum class BlockShape : std::uint8_t {
    FullCube   = 0,
    CrossPlant = 1, // 花草/树苗/甘蔗等交叉双面片
    Slab       = 2, // 半砖（meta bit0: 0=下半砖, 1=上半砖, bit1=双层合体）
    Stair      = 3, // 楼梯（meta[1:0]=朝向 0:+Z,1:-X,2:-Z,3:+X；bit2=倒置）
    Torch      = 4, // 火把（meta=0 站立，1..4 附着墙面）
    FlatLayer  = 5, // 地毯/雪层/红石线/睡莲（meta[2:0]=层数 0..7 -> 1..8 层）
    FencePost  = 6, // 栅栏/石墙（自动连接相邻实心/同类方块）
    CustomBox  = 7  // 任意自定义 AABB 盒体（箱子/床/门/栅栏门/酿造台等）
};

/// 方块定义描述符（每个方块 6 个面的图集索引顺序：+X, -X, +Y, -Y, +Z, -Z）
struct BlockDef {
    std::string name;
    bool solid = true;              // 是否参与物理碰撞
    bool opaque = true;             // 是否遮挡邻面网格与光线传播
    bool liquid = false;            // 是否进入半透明水体子网格
    bool cutout = false;            // 树叶/玻璃/植物镂空标记
    std::uint8_t lightEmission = 0; // 自发光等级 0..15（火把=14, 荧光石/海晶灯=15）
    float hardness = 1.0f;
    std::array<std::uint16_t, 6> faceTiles{0, 0, 0, 0, 0, 0};
    Vec4 tint{1.0f, 1.0f, 1.0f, 1.0f};

    // 以下为 MC 1.14.4 扩展属性（追加于尾部以保持旧聚合初始化 100% 兼容）
    BlockShape shape = BlockShape::FullCube;
    AABB customBounds{Vec3(0.0f), Vec3(1.0f), true};
    std::uint8_t lightOpacity = 15; // 光线衰减值（空气/玻璃=0, 水/树叶=1..2, 实心=15）
    bool isFluid = false;
    std::uint8_t fluidViscosity = 1; // 1=水(扩散7), 2=岩浆(主世界3/下界7)
    bool isRedstonePowerSource = false;
    bool isRedstoneConductor = false;
    bool isRedstoneWire = false;
    bool isRedstoneRepeater = false;
    bool tintByBiome = false;
};

/// 单个 16×256×16 体素区块数据（划分为 16 个 16×16×16 Section）
struct VoxelChunk {
    static constexpr int kSizeX = 16;
    static constexpr int kSizeY = 256;
    static constexpr int kSizeZ = 16;
    static constexpr int kSectionHeight = 16;
    static constexpr int kSectionCount = kSizeY / kSectionHeight;
    static constexpr std::size_t kVolume = static_cast<std::size_t>(kSizeX) * kSizeY * kSizeZ;

    int cx = 0;
    int cz = 0;
    std::array<BlockId, kVolume> blocks{};
    std::array<std::uint16_t, kVolume> meta{};         // 方块状态/朝向/流体等级/红石能量/含水标记
    std::array<std::uint8_t, kVolume> light{};         // 高 4 位日光 (0..15)，低 4 位方块光源 (0..15)
    std::array<std::uint8_t, kVolume> redstonePower{}; // 红石充能等级 (0..15)
    std::array<std::uint8_t, kSizeX * kSizeZ> biomes{}; // 每列生物群系 ID
    std::unordered_map<std::uint32_t, std::string> blockEntities; // 局部索引 -> JSON 方块实体数据
    std::array<bool, kSectionCount> sectionDirty{};
    bool meshDirty = true;

    Entity opaqueEntity = Entity::Null();
    Entity cutoutEntity = Entity::Null();
    Entity liquidEntity = Entity::Null();

    static std::size_t Index(int lx, int ly, int lz) noexcept {
        return (static_cast<std::size_t>(ly) * kSizeZ + static_cast<std::size_t>(lz)) * kSizeX
             + static_cast<std::size_t>(lx);
    }

    static std::size_t ColumnIndex(int lx, int lz) noexcept {
        return static_cast<std::size_t>(lz) * kSizeX + static_cast<std::size_t>(lx);
    }

    BlockId GetBlock(int lx, int ly, int lz) const noexcept {
        return blocks[Index(lx, ly, lz)];
    }

    void SetBlock(int lx, int ly, int lz, BlockId id) noexcept {
        blocks[Index(lx, ly, lz)] = id;
    }

    std::uint16_t GetMeta(int lx, int ly, int lz) const noexcept {
        return meta[Index(lx, ly, lz)];
    }

    void SetMeta(int lx, int ly, int lz, std::uint16_t m) noexcept {
        meta[Index(lx, ly, lz)] = m;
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

    void MarkSectionDirty(int ly) noexcept {
        const int s = ly / kSectionHeight;
        if (s >= 0 && s < kSectionCount) {
            sectionDirty[static_cast<std::size_t>(s)] = true;
        }
        meshDirty = true;
    }
};

/// 精确体素 DDA 射线拾取结果
struct VoxelRaycastHit {
    bool hit = false;
    IVec3 blockPos{0, 0, 0};
    IVec3 placePos{0, 0, 0};
    IVec3 faceNormal{0, 0, 0};
    BlockId blockId = kBlockAir;
    std::uint16_t meta = 0;
    float distance = 0.0f;
    Vec3 hitPoint{0.0f};
};

/// 结构模板单元（村庄建筑 / 前哨站 / 树木 / 地牢预制结构）
struct VoxelStructureCell {
    IVec3 offset{0, 0, 0};
    BlockId blockId = kBlockAir;
    std::uint16_t meta = 0;
    std::string blockEntityJson;
};

struct VoxelStructure {
    std::string name;
    IVec3 size{0, 0, 0};
    std::vector<VoxelStructureCell> cells;
};

/// 计划刻与随机刻触发记录
struct VoxelTickEvent {
    IVec3 pos{0, 0, 0};
    BlockId blockId = kBlockAir;
    std::uint16_t meta = 0;
    bool isRandomTick = false;
    std::string tag;
};

struct VoxelTickResult {
    std::uint64_t currentTick = 0;
    std::vector<VoxelTickEvent> scheduledEvents;
    std::vector<VoxelTickEvent> randomEvents;
    std::vector<IVec3> fluidUpdated;
    std::vector<IVec3> redstoneUpdated;
};

class VoxelWorld {
public:
    VoxelWorld();

    /// 注册默认基础方块（0..12 向后兼容 + 13..24 流体/黑曜石/非立方体/红石基础方块）
    void RegisterDefaultBlocks();

    /// 注册或覆盖方块定义
    BlockId RegisterBlock(BlockId id, BlockDef def);
    const BlockDef* GetBlockDef(BlockId id) const;

    /// 配置图集路径与行列切分数
    void ConfigureAtlas(const std::string& textureKey, int cols, int rows);
    const std::string& GetAtlasTextureKey() const noexcept { return m_atlasTextureKey; }

    /// 生成内置默认 4×4 (64×64) 像素块图集并注册到 AssetManager
    void BuildDefaultAtlas(AssetManager& assets, SceneRenderer* renderer = nullptr);

    /// 多维度切换与清理（0=主世界, -1=下界, 1=末地）
    void SetDimension(int dimensionId, World* ecsWorld = nullptr);
    int GetDimension() const noexcept { return m_currentDimension; }
    void Clear(World* ecsWorld = nullptr);
    void ClearAllDimensions(World* ecsWorld = nullptr);

    /// 获取或创建当前维度区块（cx, cz）
    VoxelChunk* GetChunk(int cx, int cz);
    const VoxelChunk* GetChunk(int cx, int cz) const;
    VoxelChunk& GetOrCreateChunk(int cx, int cz);

    /// 按世界整型体素坐标读写方块、状态 meta、生物群系与方块实体
    bool SetBlock(int wx, int wy, int wz, BlockId id);
    bool SetBlockState(int wx, int wy, int wz, BlockId id, std::uint16_t meta);
    BlockId GetBlock(int wx, int wy, int wz) const;
    std::uint16_t GetBlockMeta(int wx, int wy, int wz) const;
    bool SetBlockMeta(int wx, int wy, int wz, std::uint16_t meta);

    void SetBiome(int wx, int wz, std::uint8_t biomeId);
    std::uint8_t GetBiome(int wx, int wz) const;

    void SetBlockEntityData(int wx, int wy, int wz, const std::string& json);
    std::string GetBlockEntityData(int wx, int wy, int wz) const;
    void RemoveBlockEntityData(int wx, int wy, int wz);

    std::uint8_t GetSunLight(int wx, int wy, int wz) const;
    std::uint8_t GetBlockLight(int wx, int wy, int wz) const;

    /// 动态天光倍率（昼夜/雷暴/维度环境光，范围 [0.05, 1.0]）
    void SetSkyLightMultiplier(float mult01);
    float GetSkyLightMultiplier() const noexcept { return m_skyLightMultiplier; }

    /// 生成程序化生物群系体素地形（山地 fBm + 3D 洞穴 + 矿脉 + 水体 + 树木）
    void GenerateChunkTerrain(int cx, int cz, std::uint32_t seed = 1337u);

    /// 全区块或局部边界重算双通道光照
    void RecomputeAllLighting();

    /// 按玩家位置动态流式加载/卸载周边区块
    void UpdateStreaming(
        const Vec3& viewerPos,
        int loadRadiusChunks,
        int unloadRadiusChunks,
        std::uint32_t seed = 1337u,
        World* ecsWorld = nullptr
    );

    /// 为单个区块重建渲染网格与物理碰撞网格（支持 Opaque / Cutout / Liquid 分离）
    void RebuildChunkMeshes(
        int cx,
        int cz,
        MeshData& outOpaque,
        MeshData& outLiquid,
        MeshData* outCutout,
        MeshData* outCollision = nullptr
    ) const;

    /// 向后兼容 4 参接口：未指定 outCutout 时将裁切网格并入 outOpaque
    void RebuildChunkMeshes(int cx, int cz, MeshData& outOpaque, MeshData& outLiquid) const;

    /// 将所有脏区块同步到 ECS 实体、AssetManager 网格缓存、SceneRenderer 与 Jolt 物理（含即时碰撞失效重建）
    void SyncToWorld(World& world, AssetManager& assets, SceneRenderer* renderer = nullptr, PhysicsWorld* physics = nullptr);

    /// Amanatides-Woo 3D 体素精确 DDA 射线检测
    VoxelRaycastHit Raycast(
        const Vec3& origin,
        const Vec3& direction,
        float maxDistance = 64.0f,
        bool hitLiquids = false
    ) const;

    /// 计划刻与游戏刻推进（20 TPS 调度队列、随机刻、流体扩散反应、红石中继）
    void ScheduleBlockTick(const IVec3& pos, std::uint32_t delayTicks, int priority = 0, const std::string& tag = {});
    VoxelTickResult StepSimulationTick(std::uint32_t randomTicksPerSection = 3);
    std::uint64_t GetSimulationTick() const noexcept { return m_currentTick; }

    /// 流体单步推演与红石信号网络解算
    bool StepFluidAt(int wx, int wy, int wz, std::vector<IVec3>* outChanged = nullptr);
    void UpdateRedstoneNetwork(int wx, int wy, int wz, std::vector<IVec3>* outChanged = nullptr);
    std::uint8_t GetRedstonePower(int wx, int wy, int wz) const;

    /// 结构模板抓取与旋转/镜像落盘
    VoxelStructure CaptureStructure(const IVec3& minPos, const IVec3& maxPos, const std::string& name = "Structure") const;
    void StampStructure(
        const IVec3& origin,
        const VoxelStructure& structure,
        int rotSteps90 = 0,
        bool mirrorX = false,
        bool mirrorZ = false,
        bool skipAir = true
    );

    /// 区块 RLE 游程压缩与解压（兼容 V1 与 V2：含方块/meta/生物群系/方块实体）
    std::vector<std::uint8_t> SerializeChunkRle(int cx, int cz) const;
    bool DeserializeChunkRle(const std::uint8_t* data, std::size_t size, int* outCx = nullptr, int* outCz = nullptr);

    std::size_t GetChunkCount() const noexcept;

    static IVec2 WorldToChunk(int wx, int wz) noexcept;

private:
    struct ScheduledTickEntry {
        IVec3 pos{0, 0, 0};
        std::uint64_t targetTick = 0;
        int priority = 0;
        std::string tag;
    };

    struct DimensionState {
        std::unordered_map<std::uint64_t, VoxelChunk> chunks;
        std::vector<ScheduledTickEntry> scheduledTicks;
    };

    DimensionState& CurrentDim();
    const DimensionState& CurrentDim() const;

    static std::uint64_t PackChunkKey(int cx, int cz) noexcept;
    bool IsSolidAt(int wx, int wy, int wz) const noexcept;
    bool IsOpaqueAt(int wx, int wy, int wz) const noexcept;
    std::uint8_t GetLightOpacityAt(int wx, int wy, int wz) const noexcept;
    void SetSunLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept;
    void SetBlockLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept;
    void MarkChunkAndNeighborsDirty(int wx, int wz) noexcept;
    void PropagateLightUpdate(int wx, int wy, int wz, BlockId oldId, BlockId newId);
    void RecomputeLightingForChunk(int cx, int cz);

    std::unordered_map<BlockId, BlockDef> m_registry;
    std::unordered_map<int, DimensionState> m_dimensions;
    int m_currentDimension = 0;
    float m_skyLightMultiplier = 1.0f;
    std::uint64_t m_currentTick = 0;
    std::uint32_t m_randomState = 0x12345678u;

    std::string m_atlasTextureKey = "voxel://default_atlas";
    int m_atlasCols = 4;
    int m_atlasRows = 4;
};

} // namespace vipterra
