#pragma once
/**
 * @file VoxelWorld.h
 * @brief 生产级体素世界系统（支持 1:1 复刻 Minecraft 1.14.4 核心底座）
 * @details
 *  核心设计与性能优化：
 *   - 稀疏 16³ Section 分层存储（按需分配 meta / light / redstonePower 与延迟 blockEntities 映射，高空纯空气零内存开销）；
 *   - 512 项平滑方块定义直表 m_fastDefs + 32×32 区块指针缓存，消除体素热路径哈希开销；
 *   - 4×4×4 粗糙晶格 3D 洞穴噪声插值 + 区块 Section 网格缓存，局部编辑仅重网格化受影响切片；
 *   - 双通道 BFS 光照传播（含真实 lightOpacity 衰减、批量延迟光照、BeginBulkEdit/EndBulkEdit 批量编辑与边界邻块自动标脏）；
 *   - JobSystem 并行区块生成与网格/Jolt 物理碰撞形状预构建 + CRC32 校验 V2 RLE 事务化反序列化。
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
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

/// 单个 16×16×16 稀疏子区块，仅在写入非零数据时分配扩展通道
struct VoxelSection {
    static constexpr std::size_t kVolume = 16u * 16u * 16u;

    std::array<BlockId, kVolume> blocks{};
    std::unique_ptr<std::array<std::uint16_t, kVolume>> meta;
    std::unique_ptr<std::array<std::uint8_t, kVolume>> light;
    std::unique_ptr<std::array<std::uint8_t, kVolume>> redstonePower;
    std::uint16_t nonAirCount = 0;
    std::uint8_t uniformLight = 0xF0u; // 高 4 位日光，低 4 位方块光源

    static std::size_t LocalIndex(int lx, int sly, int lz) noexcept {
        return (static_cast<std::size_t>(sly) * 16u + static_cast<std::size_t>(lz)) * 16u
             + static_cast<std::size_t>(lx);
    }
};

/// 单个体素 Section 紧凑渲染顶点（32 字节，相比 80 字节通用 Vertex 节省 60% 常驻内存）
struct VoxelSectionVertex {
    float px = 0.0f, py = 0.0f, pz = 0.0f;
    std::int8_t nx = 0, ny = 0, nz = 0, _pad0 = 0;
    std::int8_t tx = 0, ty = 0, tz = 0, _pad1 = 0;
    std::uint16_t u = 0, v = 0;
    std::uint8_t r = 255, g = 255, b = 255, a = 255;
    std::uint8_t sun = 15, blk = 0, tintType = 0, _pad2 = 0;
};
static_assert(sizeof(VoxelSectionVertex) == 32, "VoxelSectionVertex must be 32 bytes");

/// 单个 16×16×16 Section 的缓存渲染网格切片（局部修改仅重建受影响切片）
struct SectionMeshSlice {
    std::vector<VoxelSectionVertex> opaqueVerts;
    std::vector<std::uint32_t> opaqueIndices;
    std::vector<VoxelSectionVertex> cutoutVerts;
    std::vector<std::uint32_t> cutoutIndices;
    std::vector<VoxelSectionVertex> liquidVerts;
    std::vector<std::uint32_t> liquidIndices;
    std::vector<VoxelSectionVertex> emissiveVerts;
    std::vector<std::uint32_t> emissiveIndices;
    std::vector<Vec3> collisionExtraVerts;
    std::vector<std::uint32_t> collisionExtraIndices;
    std::uint8_t minY = 255;
    std::uint8_t maxY = 0;
    bool hasAnyBlock = false;
    bool builtWithCutout = true;
    bool builtWithEmissive = true;
    bool valid = false;
};

/// 单个 16×256×16 体素区块数据（划分为 16 个稀疏 16³ Section）
struct VoxelChunk {
    static constexpr int kSizeX = 16;
    static constexpr int kSizeY = 256;
    static constexpr int kSizeZ = 16;
    static constexpr int kSectionHeight = 16;
    static constexpr int kSectionCount = kSizeY / kSectionHeight;
    static constexpr std::size_t kVolume = static_cast<std::size_t>(kSizeX) * kSizeY * kSizeZ;

    int cx = 0;
    int cz = 0;
    std::array<std::unique_ptr<VoxelSection>, kSectionCount> sections{};
    std::array<std::uint8_t, kSectionCount> emptySectionLight{
        0xF0u, 0xF0u, 0xF0u, 0xF0u, 0xF0u, 0xF0u, 0xF0u, 0xF0u,
        0xF0u, 0xF0u, 0xF0u, 0xF0u, 0xF0u, 0xF0u, 0xF0u, 0xF0u
    };
    std::array<std::uint8_t, kSizeX * kSizeZ> biomes{};
    std::unique_ptr<std::unordered_map<std::uint32_t, std::string>> blockEntities;
    std::vector<std::uint32_t> redstoneCells; // 本区块中含红石元件的局部索引，加速信号网局部扫描

    mutable std::array<SectionMeshSlice, kSectionCount> sectionCache{};
    mutable std::uint16_t sectionDirtyMask = 0xFFFFu;
    bool meshDirty = true;
    bool collisionDirty = true;
    bool hasCollision = false;
    bool lightInitialized = false;
    bool modifiedByUser = false; // 仅玩家/脚本编辑置位，程序化生成保持 false（流式卸载时仅脏块落盘）

    Entity opaqueEntity = Entity::Null();
    Entity cutoutEntity = Entity::Null();
    Entity liquidEntity = Entity::Null();
    Entity emissiveEntity = Entity::Null();

    static std::size_t Index(int lx, int ly, int lz) noexcept {
        return (static_cast<std::size_t>(ly) * kSizeZ + static_cast<std::size_t>(lz)) * kSizeX
             + static_cast<std::size_t>(lx);
    }

    static std::size_t ColumnIndex(int lx, int lz) noexcept {
        return static_cast<std::size_t>(lz) * kSizeX + static_cast<std::size_t>(lx);
    }

    VoxelSection& EnsureSection(int sec) {
        auto& ptr = sections[static_cast<std::size_t>(sec)];
        if (!ptr) {
            ptr = std::make_unique<VoxelSection>();
            ptr->uniformLight = emptySectionLight[static_cast<std::size_t>(sec)];
        }
        return *ptr;
    }

    BlockId GetBlock(int lx, int ly, int lz) const noexcept {
        const int sec = ly / kSectionHeight;
        const auto& s = sections[static_cast<std::size_t>(sec)];
        if (!s) return kBlockAir;
        return s->blocks[VoxelSection::LocalIndex(lx, ly & 15, lz)];
    }

    void SetBlock(int lx, int ly, int lz, BlockId id) noexcept {
        const int secIdx = ly / kSectionHeight;
        auto& sPtr = sections[static_cast<std::size_t>(secIdx)];
        if (!sPtr) {
            if (id == kBlockAir) return;
            EnsureSection(secIdx);
        }
        VoxelSection& s = *sPtr;
        const std::size_t li = VoxelSection::LocalIndex(lx, ly & 15, lz);
        const BlockId old = s.blocks[li];
        if (old == id) return;
        if (old == kBlockAir && id != kBlockAir) {
            ++s.nonAirCount;
        } else if (old != kBlockAir && id == kBlockAir && s.nonAirCount > 0) {
            --s.nonAirCount;
        }
        s.blocks[li] = id;
    }

    std::uint16_t GetMeta(int lx, int ly, int lz) const noexcept {
        const auto& s = sections[static_cast<std::size_t>(ly / kSectionHeight)];
        if (!s || !s->meta) return 0;
        return (*s->meta)[VoxelSection::LocalIndex(lx, ly & 15, lz)];
    }

    void SetMeta(int lx, int ly, int lz, std::uint16_t m) {
        const int secIdx = ly / kSectionHeight;
        auto& sPtr = sections[static_cast<std::size_t>(secIdx)];
        if (!sPtr) {
            if (m == 0) return;
            EnsureSection(secIdx);
        }
        if (!sPtr->meta) {
            if (m == 0) return;
            sPtr->meta = std::make_unique<std::array<std::uint16_t, VoxelSection::kVolume>>();
            sPtr->meta->fill(0);
        }
        (*sPtr->meta)[VoxelSection::LocalIndex(lx, ly & 15, lz)] = m;
    }

    std::uint8_t GetLightPacked(int lx, int ly, int lz) const noexcept {
        const int secIdx = ly / kSectionHeight;
        const auto& s = sections[static_cast<std::size_t>(secIdx)];
        if (!s) return emptySectionLight[static_cast<std::size_t>(secIdx)];
        if (!s->light) return s->uniformLight;
        return (*s->light)[VoxelSection::LocalIndex(lx, ly & 15, lz)];
    }

    std::uint8_t GetSunLight(int lx, int ly, int lz) const noexcept {
        return static_cast<std::uint8_t>((GetLightPacked(lx, ly, lz) >> 4) & 0x0Fu);
    }

    std::uint8_t GetBlockLight(int lx, int ly, int lz) const noexcept {
        return static_cast<std::uint8_t>(GetLightPacked(lx, ly, lz) & 0x0Fu);
    }

    void SetSunLight(int lx, int ly, int lz, std::uint8_t v) {
        const int secIdx = ly / kSectionHeight;
        const std::uint8_t clamped = static_cast<std::uint8_t>(v & 0x0Fu);
        auto& sPtr = sections[static_cast<std::size_t>(secIdx)];
        if (!sPtr) {
            const std::uint8_t u = emptySectionLight[static_cast<std::size_t>(secIdx)];
            if (((u >> 4) & 0x0Fu) == clamped) return;
            EnsureSection(secIdx);
        }
        if (!sPtr->light) {
            if (((sPtr->uniformLight >> 4) & 0x0Fu) == clamped) return;
            sPtr->light = std::make_unique<std::array<std::uint8_t, VoxelSection::kVolume>>();
            sPtr->light->fill(sPtr->uniformLight);
        }
        auto& cell = (*sPtr->light)[VoxelSection::LocalIndex(lx, ly & 15, lz)];
        cell = static_cast<std::uint8_t>((cell & 0x0Fu) | (clamped << 4));
    }

    void SetBlockLight(int lx, int ly, int lz, std::uint8_t v) {
        const int secIdx = ly / kSectionHeight;
        const std::uint8_t clamped = static_cast<std::uint8_t>(v & 0x0Fu);
        auto& sPtr = sections[static_cast<std::size_t>(secIdx)];
        if (!sPtr) {
            const std::uint8_t u = emptySectionLight[static_cast<std::size_t>(secIdx)];
            if ((u & 0x0Fu) == clamped) return;
            EnsureSection(secIdx);
        }
        if (!sPtr->light) {
            if ((sPtr->uniformLight & 0x0Fu) == clamped) return;
            sPtr->light = std::make_unique<std::array<std::uint8_t, VoxelSection::kVolume>>();
            sPtr->light->fill(sPtr->uniformLight);
        }
        auto& cell = (*sPtr->light)[VoxelSection::LocalIndex(lx, ly & 15, lz)];
        cell = static_cast<std::uint8_t>((cell & 0xF0u) | clamped);
    }

    std::uint8_t GetRedstonePower(int lx, int ly, int lz) const noexcept {
        const auto& s = sections[static_cast<std::size_t>(ly / kSectionHeight)];
        if (!s || !s->redstonePower) return 0;
        return (*s->redstonePower)[VoxelSection::LocalIndex(lx, ly & 15, lz)];
    }

    void SetRedstonePower(int lx, int ly, int lz, std::uint8_t p) {
        const int secIdx = ly / kSectionHeight;
        auto& sPtr = sections[static_cast<std::size_t>(secIdx)];
        if (!sPtr) {
            if (p == 0) return;
            EnsureSection(secIdx);
        }
        if (!sPtr->redstonePower) {
            if (p == 0) return;
            sPtr->redstonePower = std::make_unique<std::array<std::uint8_t, VoxelSection::kVolume>>();
            sPtr->redstonePower->fill(0);
        }
        (*sPtr->redstonePower)[VoxelSection::LocalIndex(lx, ly & 15, lz)] = p;
    }

    std::uint16_t GetSectionBlockCount(int sec) const noexcept {
        if (sec < 0 || sec >= kSectionCount) return 0;
        const auto& s = sections[static_cast<std::size_t>(sec)];
        return s ? s->nonAirCount : 0u;
    }

    void RecomputeSectionCounts() noexcept {
        for (int sec = 0; sec < kSectionCount; ++sec) {
            auto& s = sections[static_cast<std::size_t>(sec)];
            if (!s) continue;
            std::uint16_t cnt = 0;
            for (BlockId id : s->blocks) {
                if (id != kBlockAir) ++cnt;
            }
            s->nonAirCount = cnt;
        }
    }

    std::string FindBlockEntityData(std::uint32_t localIdx) const {
        if (!blockEntities) return {};
        auto it = blockEntities->find(localIdx);
        return (it != blockEntities->end()) ? it->second : std::string{};
    }

    bool EqualsBlocks(const VoxelChunk& other) const noexcept {
        for (int sec = 0; sec < kSectionCount; ++sec) {
            const auto& a = sections[static_cast<std::size_t>(sec)];
            const auto& b = other.sections[static_cast<std::size_t>(sec)];
            const std::uint16_t cntA = a ? a->nonAirCount : 0u;
            const std::uint16_t cntB = b ? b->nonAirCount : 0u;
            if (cntA != cntB) return false;
            if (cntA == 0) continue;
            if (a->blocks != b->blocks) return false;
        }
        return true;
    }

    void MarkSectionDirty(int ly) noexcept {
        if (ly < 0 || ly >= kSizeY) return;
        const int s = ly / kSectionHeight;
        const int sly = ly & (kSectionHeight - 1);
        sectionDirtyMask = static_cast<std::uint16_t>(sectionDirtyMask | (1u << s));
        // 竖直跨 Section 边界（sly == 0 或 15）会影响相邻 Section 暴露面与平滑 AO
        if (sly == 0 && s > 0) {
            sectionDirtyMask = static_cast<std::uint16_t>(sectionDirtyMask | (1u << (s - 1)));
        }
        if (sly == (kSectionHeight - 1) && (s + 1) < kSectionCount) {
            sectionDirtyMask = static_cast<std::uint16_t>(sectionDirtyMask | (1u << (s + 1)));
        }
        meshDirty = true;
    }

    void MarkAllSectionsDirty() noexcept {
        sectionDirtyMask = 0xFFFFu;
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

struct VoxelTerrainProfile {
    bool enabled = false;
    int seaLevel = 36;
    float baseHeight = 40.0f;
    float hillAmp = 14.0f;
    float ridgeAmp = 48.0f;
    float glacierStartZ = -18.0f;
    int spawnClearX = 0;
    int spawnClearZ = 12;
    int spawnClearY = 41;
    int spawnClearRadius = 3;

    BlockId bedrock = 32;
    BlockId stone = 3;
    BlockId dirt = 2;
    BlockId grass = 1;
    BlockId sand = 7;
    BlockId water = 8;
    BlockId lava = 13;
    BlockId obsidian = 14;
    BlockId coalOre = 10;
    BlockId ironOre = 11;
    BlockId oakLog = 5;
    BlockId oakLeaves = 6;
    BlockId spruceLeaves = 31;
    BlockId tallGrass = 19;
    BlockId redFlower = 25;
    BlockId yellowFlower = 26;
    BlockId snowLayer = 24;
    BlockId snowBlock = 29;
    BlockId glacierIce = 27;
    BlockId blueIce = 28;
    BlockId torch = 18;
};

class VoxelWorld {
public:
    VoxelWorld();
    ~VoxelWorld();

    /// 注册默认基础方块（0..12 向后兼容 + 13..24 流体/黑曜石/非立方体/红石基础方块）
    void RegisterDefaultBlocks();

    /// 注册或覆盖方块定义
    BlockId RegisterBlock(BlockId id, BlockDef def);
    const BlockDef* GetBlockDef(BlockId id) const noexcept;

    /// 配置图集路径与行列切分数
    void ConfigureAtlas(const std::string& textureKey, int cols, int rows);
    const std::string& GetAtlasTextureKey() const noexcept { return m_atlasTextureKey; }

    /// 配置体素块法线贴图与 PBR 粗糙度参数
    void SetAtlasPbr(const std::string& normalTextureKey, float roughness = 0.88f, float normalScale = 0.85f);

    /// 启用或关闭真实水面着色模式（结合 ShadingModel::Water 与动态波纹反射）
    void SetRealisticWater(bool enabled);
    bool IsRealisticWater() const noexcept { return m_realisticWater; }

    /// 设置全局草地与树叶季节染色倍率（仅对草方块顶面、树叶与草木植物生效）
    void SetFoliageTints(const Vec3& grassTint, const Vec3& leavesTint);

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
    bool HasChunk(int cx, int cz) const noexcept;
    VoxelChunk& GetOrCreateChunk(int cx, int cz);
    /// 尝试从持久化缓存或磁盘恢复已修改区块；若无存档返回 false
    bool TryRestoreChunk(int cx, int cz);
    /// 卸载超出半径的远距区块（保留修改区块持久化），返回卸载数量
    int UnloadDistantChunks(const Vec3& viewerPos, int unloadRadiusChunks, World* ecsWorld = nullptr);

    /// 按世界整型体素坐标读写方块、状态 meta、生物群系与方块实体
    bool SetBlock(int wx, int wy, int wz, BlockId id);
    bool SetBlockState(int wx, int wy, int wz, BlockId id, std::uint16_t meta);
    BlockId GetBlock(int wx, int wy, int wz) const;
    std::uint16_t GetBlockMeta(int wx, int wy, int wz) const;
    bool SetBlockMeta(int wx, int wy, int wz, std::uint16_t meta);

    /// 批量编辑模式：延后光照传播并在 EndBulkEdit 时统一重算受影响区块及其 1-ring 邻域
    void BeginBulkEdit();
    void EndBulkEdit(bool relightAll = true);
    bool FillColumn(int wx, int wz, int yMin, int yMax, BlockId id);
    int GetTopSolidY(int wx, int wz) const;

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

    /// 配置与查询 C++ 原生多群系地形生成器参数（供异步流式区块直接复用，零脚本 FFI 开销）
    void SetTerrainProfile(const VoxelTerrainProfile& profile);
    const VoxelTerrainProfile& GetTerrainProfile() const noexcept { return m_terrainProfile; }

    /// 生成程序化生物群系体素地形（山地 fBm + 4×4×4 晶格 3D 洞穴 + 矿脉 + 水体 + 树木）
    void GenerateChunkTerrain(int cx, int cz, std::uint32_t seed = 1337u);

    /// 全区块或指定区块/批次重算双通道光照
    void RecomputeAllLighting();
    void RecomputeLightingForChunk(int cx, int cz);
    void RecomputeLightingForBatch(const std::vector<IVec2>& coords);

    /// 按玩家位置动态流式加载/卸载周边区块（支持每帧生成预算与圆形/方形裁剪）
    void UpdateStreaming(
        const Vec3& viewerPos,
        int loadRadiusChunks,
        int unloadRadiusChunks,
        std::uint32_t seed = 1337u,
        World* ecsWorld = nullptr,
        int maxNewChunks = 0,
        bool strictCircle = false
    );

    /// 异步非阻塞流式加载/卸载：近身 1 环即时保底碰撞，外环后台 JobSystem 生成并在主线程每帧限额提交
    void UpdateStreamingAsync(
        const Vec3& viewerPos,
        int loadRadiusChunks,
        int unloadRadiusChunks,
        std::uint32_t seed = 1337u,
        World* ecsWorld = nullptr,
        int maxCommitPerFrame = 1,
        bool strictCircle = false
    );

    /// 配置体素区块持久化存档目录（留空则禁用卸载落盘；默认禁用）
    void SetPersistenceDirectory(const std::string& dirPath);
    const std::string& GetPersistenceDirectory() const noexcept { return m_persistenceDir; }

    /// 刷盘：等待异步写盘完成并将当前已修改区块写入持久化目录
    void FlushPersistence();
    std::size_t GetLastPersistenceBytes() const noexcept { return m_lastPersistenceBytes; }

    /// 为单个区块重建渲染网格与物理碰撞网格（支持 Opaque / Cutout / Liquid / Emissive 分离）
    void RebuildChunkMeshes(
        int cx,
        int cz,
        MeshData& outOpaque,
        MeshData& outLiquid,
        MeshData* outCutout,
        MeshData* outCollision = nullptr,
        MeshData* outEmissive = nullptr
    ) const;

    /// 向后兼容 4 参接口：未指定 outCutout 时将裁切网格并入 outOpaque
    void RebuildChunkMeshes(int cx, int cz, MeshData& outOpaque, MeshData& outLiquid) const;

    /// 将所有脏区块同步到 ECS 实体、AssetManager 网格缓存、SceneRenderer 与 Jolt 物理（含分帧预算与多线程并行重建）
    void SyncToWorld(
        World& world,
        AssetManager& assets,
        SceneRenderer* renderer = nullptr,
        PhysicsWorld* physics = nullptr,
        int maxChunksPerFrame = 0,
        const Vec3* priorityPos = nullptr
    );

    bool HasPhysicsCollisionSynced() const noexcept { return m_hasSyncedPhysicsCollision; }
    void SetWorldOriginOffset(const Vec3& offset, World* ecsWorld = nullptr);
    void SetWorldOriginOffsetD(const glm::dvec3& offset, World* ecsWorld = nullptr);
    const Vec3& GetWorldOriginOffset() const noexcept { return m_worldOriginOffsetF; }
    glm::dvec3 GetWorldOriginOffsetD() const noexcept { return m_worldOriginOffset; }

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

    /// 区块 RLE 游程压缩与解压（兼容 V1 与 V2，支持 CRC32 校验与批量延后重光照）
    std::vector<std::uint8_t> SerializeChunkRle(int cx, int cz) const;
    bool DeserializeChunkRle(
        const std::uint8_t* data,
        std::size_t size,
        int* outCx = nullptr,
        int* outCz = nullptr,
        bool deferLighting = false
    );

    std::size_t GetChunkCount() const noexcept;

    /// 获取区块结构共享读锁（供后台体素寻路等并发只读访问已加载区块）
    std::shared_lock<std::shared_mutex> LockChunksRead() const {
        return std::shared_lock<std::shared_mutex>(m_chunksMutex);
    }

    /// 注册资源管理器与渲染器，确保区块卸载或清空时同步释放 CPU/GPU 网格缓存
    void SetCleanupTargets(AssetManager* assets, SceneRenderer* renderer) noexcept {
        m_cleanupAssets = assets;
        m_cleanupRenderer = renderer;
    }

    static IVec2 WorldToChunk(int wx, int wz) noexcept;

private:
    struct ScheduledTickEntry {
        IVec3 pos{0, 0, 0};
        std::uint64_t targetTick = 0;
        int priority = 0;
        std::string tag;
    };

    struct DimensionState {
        std::unordered_map<std::uint64_t, std::unique_ptr<VoxelChunk>> chunks;
        std::vector<ScheduledTickEntry> scheduledTicks; // min-heap（targetTick 小优先）
    };

    DimensionState& CurrentDim() noexcept;
    const DimensionState& CurrentDim() const noexcept;

    static std::uint64_t PackChunkKey(int cx, int cz) noexcept;

    struct ChunkPersistKey {
        int dimension = 0;
        int cx = 0;
        int cz = 0;
        bool operator==(const ChunkPersistKey& o) const noexcept {
            return dimension == o.dimension && cx == o.cx && cz == o.cz;
        }
    };
    struct ChunkPersistKeyHash {
        std::size_t operator()(const ChunkPersistKey& k) const noexcept {
            std::uint64_t h = 14695981039346656037ULL;
            auto mix = [&](int v) noexcept {
                h ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(v)) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            };
            mix(k.dimension);
            mix(k.cx);
            mix(k.cz);
            return static_cast<std::size_t>(h);
        }
    };

    static void GenerateChunkTerrainWithProfile(VoxelChunk& ch, std::uint32_t seed, const VoxelTerrainProfile& profile);
    void GenerateChunkTerrainInto(VoxelChunk& ch, std::uint32_t seed) const;
    VoxelChunk& GetOrCreateChunkUnlocked(int cx, int cz);
    void ClearCurrentDimUnlocked(World* ecsWorld);
    void EndBulkEditUnlocked(bool relightAll);
    std::vector<std::uint8_t> SerializeChunkRleDirect(const VoxelChunk& ch) const;
    bool DeserializeChunkRleUnlocked(
        const std::uint8_t* data,
        std::size_t size,
        int* outCx,
        int* outCz,
        bool deferLighting,
        bool markModified
    );
    void EnqueueChunkAsyncSave(const ChunkPersistKey& cacheKey, const std::string& filePath, std::vector<std::uint8_t> bytes);
    void CancelAndDrainAsyncChunks();
    void DestroyChunkEntities(VoxelChunk& ch, World* ecsWorld);
    void MarkChunkRingDirty(int cx, int cz) noexcept;
    void UpdateRedstoneIndex(VoxelChunk& ch, std::uint32_t localIdx, BlockId oldId, BlockId newId);

    bool IsSolidAt(int wx, int wy, int wz) const noexcept;
    bool IsOpaqueAt(int wx, int wy, int wz) const noexcept;
    std::uint8_t GetLightOpacityAt(int wx, int wy, int wz) const noexcept;
    void SetSunLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept;
    void SetBlockLightRaw(int wx, int wy, int wz, std::uint8_t v) noexcept;
    void MarkChunkAndNeighborsDirty(int wx, int wz, bool markCollision = false) noexcept;
    void PropagateLightUpdateUnlocked(int wx, int wy, int wz, BlockId oldId, BlockId newId);
    void PropagateLightUpdate(int wx, int wy, int wz, BlockId oldId, BlockId newId);
    void RecomputeLightingForBatchUnlocked(const std::vector<IVec2>& coords);
    VoxelTickResult StepSimulationTickInternal(std::uint32_t randomTicksPerSection, bool collectRandomEvents);

    std::unordered_map<BlockId, BlockDef> m_registry;
    std::array<const BlockDef*, 512> m_fastDefs{};
    mutable std::unordered_map<int, DimensionState> m_dimensions;
    DimensionState* m_activeDim = nullptr;
    int m_currentDimension = 0;
    float m_skyLightMultiplier = 1.0f;
    std::uint64_t m_currentTick = 0;
    std::uint32_t m_randomState = 0x12345678u;

    int m_bulkEditDepth = 0;
    std::vector<std::uint64_t> m_bulkTouchedChunks;
    std::string m_persistenceDir;
    std::size_t m_lastPersistenceBytes = 0;
    struct PendingSavedChunk {
        std::vector<std::uint8_t> bytes;
        std::uint64_t seq = 0;
    };
    struct PersistState {
        std::mutex mutex;
        std::unordered_map<ChunkPersistKey, PendingSavedChunk, ChunkPersistKeyHash> pendingSavedChunks;
        std::unordered_map<ChunkPersistKey, std::shared_ptr<std::mutex>, ChunkPersistKeyHash> keyWriteMutexes;
        std::uint64_t nextSaveSeq = 1;
    };
    std::shared_ptr<PersistState> m_persistState = std::make_shared<PersistState>();
    std::vector<std::future<Result>> m_pendingSaveFutures;
    std::atomic<std::uint64_t> m_cacheEpoch{1};
    mutable std::shared_mutex m_chunksMutex;
    bool m_defaultAtlasBuilt = false;
    bool m_hasSyncedPhysicsCollision = false;
    glm::dvec3 m_worldOriginOffset{0.0};
    Vec3 m_worldOriginOffsetF{0.0f};

    std::string m_atlasTextureKey = "voxel://default_atlas";
    std::string m_atlasNormalKey;
    float m_atlasRoughness = 0.88f;
    float m_atlasNormalScale = 0.85f;
    bool m_realisticWater = false;
    Vec3 m_grassTint{1.0f, 1.0f, 1.0f};
    Vec3 m_leavesTint{1.0f, 1.0f, 1.0f};
    AssetManager* m_cleanupAssets = nullptr;
    SceneRenderer* m_cleanupRenderer = nullptr;
    int m_atlasCols = 4;
    int m_atlasRows = 4;

    VoxelTerrainProfile m_terrainProfile;
    struct AsyncReadyChunk {
        int dimension = 0;
        std::uint64_t generation = 0;
        std::unique_ptr<VoxelChunk> chunk;
    };
    mutable std::mutex m_asyncMutex;
    std::unordered_set<std::uint64_t> m_inFlightAsyncKeys;
    std::unordered_set<std::uint64_t> m_readyAsyncKeys;
    std::vector<AsyncReadyChunk> m_readyAsyncChunks;
    std::atomic<int> m_inFlightAsyncJobs{0};
    std::atomic<std::uint64_t> m_asyncGeneration{1};
};

} // namespace vipterra
