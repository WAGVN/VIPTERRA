#pragma once
/**
 * @file NavigationSystem.h
 * @brief 双模态导航寻路系统（3D 体素 A* 寻路 + 开放世界 2.5D 地形网格 A* 与路径平滑）
 * @details
 *  性能优化：
 *   - FindVoxelPath 使用 thread_local 连续节点池 + 世代戳开放寻址哈希表 + 16 槽区块指针缓存 + 512 项通行 LUT，消除 STL 节点碎片分配；
 *   - NavGrid 支持分帧延迟计算/直读 TerrainComponent 高度图，OBB/AABB 障碍仅光栅化投影重叠区、世代戳复用与 O(L) 前向路径拉直；
 *   - 支持预算受限的异步/分帧路径请求队列 RequestVoxelPath / CancelPathRequest，防止多 AI 同帧寻路卡顿。
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>

namespace vipterra {

class PhysicsWorld;

enum class VoxelMoveMode : std::uint8_t {
    Walk = 0, // 地面行走（支持 1 格爬升与可控安全跌落高度）
    Swim = 1, // 水下 3D 游泳
    Fly  = 2  // 空中 3D 飞行
};

struct VoxelPathParams {
    VoxelMoveMode mode = VoxelMoveMode::Walk;
    int agentHeightBlocks = 2;
    int maxDropHeight = 3;
    int maxExpansions = 4096;
    std::vector<BlockId> hazardBlocks{13}; // 默认避开岩浆 (ID 13)
};

/// 2.5D 开放世界地形可行走导航网格
class NavGrid {
public:
    bool BuildFromTerrain(
        const World& world,
        Entity terrainEntity,
        float cellSize = 2.0f,
        float maxSlopeDeg = 42.0f,
        const std::vector<AABB>& obstacles = {}
    );

    void InitEmpty(const Vec3& origin, int width, int height, float cellSize);
    void SetCellWalkable(int gx, int gz, bool walkable);
    bool IsCellWalkable(int gx, int gz) const noexcept;
    bool WorldToGrid(const Vec3& worldPos, int& outGx, int& outGz) const noexcept;
    Vec3 GridToWorld(int gx, int gz) const noexcept;

    std::vector<Vec3> FindPath(const Vec3& startWorld, const Vec3& goalWorld, bool smooth = true) const;
    void ShiftOrigin(const Vec3& shiftDelta) noexcept;

    int GetWidth() const noexcept { return m_width; }
    int GetHeight() const noexcept { return m_height; }
    float GetCellSize() const noexcept { return m_cellSize; }

private:
    bool HasLineOfSight(int x0, int z0, int x1, int z1) const noexcept;

    Vec3 m_origin{0.0f};
    int m_width = 0;
    int m_height = 0;
    float m_cellSize = 2.0f;
    std::vector<std::uint8_t> m_walkable;
    std::vector<float> m_heights;
};

/// ECS 导航代理组件
struct NavAgentComponent {
    float moveSpeed = 4.0f;
    float stoppingDistance = 0.5f;
    bool autoMove = true;
    std::vector<Vec3> waypoints;
    std::size_t currentWaypoint = 0;
    bool hasPath = false;
    bool pathPending = false;
};

class NavigationSystem {
public:
    /// 体素世界 3D A* 寻路（返回每个航点的世界中心坐标，线程安全）
    static std::vector<Vec3> FindVoxelPath(
        const VoxelWorld& voxels,
        const IVec3& start,
        const IVec3& goal,
        const VoxelPathParams& params = {}
    );

    /// 入队分帧预算体素寻路请求（按实体去重覆写），结果自动写回 NavAgentComponent
    void RequestVoxelPath(
        World& world,
        Entity agent,
        const VoxelWorld* voxels,
        const IVec3& start,
        const IVec3& goal,
        const VoxelPathParams& params = {}
    );

    /// 取消实体未完成的路径请求
    void CancelPathRequest(Entity agent);

    /// 每帧处理受预算限制的异步寻路队列并推进所有 NavAgentComponent 移动
    void Update(World& world, PhysicsWorld* physics, float deltaTime, int maxQueuedNodesPerFrame = 2048);

    /// 配合大世界浮点原点漂移同步平移全部代理航点与挂起请求坐标
    void ShiftOrigin(World& world, const Vec3& shiftDelta);

    void Clear();

private:
    struct QueuedVoxelRequest {
        Entity agent = Entity::Null();
        const VoxelWorld* voxels = nullptr;
        IVec3 start{0, 0, 0};
        IVec3 goal{0, 0, 0};
        VoxelPathParams params;
    };

    std::deque<QueuedVoxelRequest> m_pendingRequests;
};

} // namespace vipterra
