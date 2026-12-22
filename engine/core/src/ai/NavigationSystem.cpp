/**
 * @file NavigationSystem.cpp
 * @brief 双模态导航寻路系统实现（3D 体素 A* 与 2.5D 地形网格 A* + String-Pulling 平滑）
 */

#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/terrain/TerrainSystem.h"

#include <algorithm>
#include <cmath>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace vipterra {
namespace {

struct IVec3Hash {
    std::size_t operator()(const IVec3& v) const noexcept {
        std::size_t h = std::hash<int>{}(v.x);
        h ^= std::hash<int>{}(v.y) + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= std::hash<int>{}(v.z) + 0x9e3779b9u + (h << 6) + (h >> 2);
        return h;
    }
};

struct AStarNode {
    IVec3 pos;
    float f = 0.0f;
    bool operator>(const AStarNode& o) const noexcept { return f > o.f; }
};

struct GridNode {
    int idx = 0;
    float f = 0.0f;
    bool operator>(const GridNode& o) const noexcept { return f > o.f; }
};

} // namespace

std::vector<Vec3> NavigationSystem::FindVoxelPath(
    const VoxelWorld& voxels,
    const IVec3& start,
    const IVec3& goal,
    const VoxelPathParams& params
) {
    if (start == goal) {
        return { Vec3(start.x + 0.5f, static_cast<float>(start.y), start.z + 0.5f) };
    }

    auto isHazard = [&](BlockId id) {
        return std::find(params.hazardBlocks.begin(), params.hazardBlocks.end(), id) != params.hazardBlocks.end();
    };
    auto isSolid = [&](int x, int y, int z) {
        const BlockDef* def = voxels.GetBlockDef(voxels.GetBlock(x, y, z));
        return def && def->solid;
    };
    auto hasClearance = [&](int x, int y, int z) -> bool {
        if (y < 0 || y + params.agentHeightBlocks > VoxelChunk::kSizeY) return false;
        for (int dy = 0; dy < params.agentHeightBlocks; ++dy) {
            const BlockId id = voxels.GetBlock(x, y + dy, z);
            if (isHazard(id)) return false;
            const BlockDef* def = voxels.GetBlockDef(id);
            if (def && def->solid) return false;
            if (params.mode == VoxelMoveMode::Swim && (!def || !def->isFluid)) return false;
        }
        return true;
    };

    auto heuristic = [&](const IVec3& p) -> float {
        const IVec3 d = glm::abs(goal - p);
        return static_cast<float>(d.x + d.y + d.z);
    };

    std::priority_queue<AStarNode, std::vector<AStarNode>, std::greater<AStarNode>> open;
    std::unordered_map<IVec3, float, IVec3Hash> gScore;
    std::unordered_map<IVec3, IVec3, IVec3Hash> cameFrom;
    std::unordered_set<IVec3, IVec3Hash> closed;

    gScore[start] = 0.0f;
    open.push({start, heuristic(start)});

    constexpr int kCardinals[4][2] = {{1,0}, {-1,0}, {0,1}, {0,-1}};
    constexpr int kDirs3D[6][3] = {{1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0}, {0,0,1}, {0,0,-1}};

    int expansions = 0;
    bool found = false;
    IVec3 bestNode = start;

    while (!open.empty() && expansions < params.maxExpansions) {
        const AStarNode cur = open.top();
        open.pop();
        if (cur.pos == goal) {
            found = true;
            bestNode = cur.pos;
            break;
        }
        if (!closed.insert(cur.pos).second) {
            continue;
        }
        ++expansions;

        auto pushNeighbor = [&](const IVec3& nxt, float stepCost) {
            const float tentative = gScore[cur.pos] + stepCost;
            auto it = gScore.find(nxt);
            if (it == gScore.end() || tentative < it->second) {
                cameFrom[nxt] = cur.pos;
                gScore[nxt] = tentative;
                open.push({nxt, tentative + heuristic(nxt)});
            }
        };

        if (params.mode == VoxelMoveMode::Walk) {
            for (const auto& d : kCardinals) {
                const int nx = cur.pos.x + d[0];
                const int nz = cur.pos.z + d[1];
                // 检查同高度、爬升 1 格、或安全落差内下降
                if (hasClearance(nx, cur.pos.y, nz) && isSolid(nx, cur.pos.y - 1, nz)) {
                    pushNeighbor(IVec3(nx, cur.pos.y, nz), 1.0f);
                } else if (hasClearance(nx, cur.pos.y + 1, nz) && isSolid(nx, cur.pos.y, nz) &&
                           hasClearance(cur.pos.x, cur.pos.y + 1, cur.pos.z)) {
                    pushNeighbor(IVec3(nx, cur.pos.y + 1, nz), 1.4f);
                } else {
                    for (int drop = 1; drop <= params.maxDropHeight; ++drop) {
                        const int ny = cur.pos.y - drop;
                        if (ny < 1) break;
                        if (!hasClearance(nx, ny, nz)) break;
                        if (isSolid(nx, ny - 1, nz)) {
                            pushNeighbor(IVec3(nx, ny, nz), 1.0f + 0.35f * static_cast<float>(drop));
                            break;
                        }
                    }
                }
            }
        } else {
            for (const auto& d : kDirs3D) {
                const IVec3 nxt(cur.pos.x + d[0], cur.pos.y + d[1], cur.pos.z + d[2]);
                if (hasClearance(nxt.x, nxt.y, nxt.z)) {
                    pushNeighbor(nxt, 1.0f);
                }
            }
        }
    }

    if (!found) return {};
    std::vector<Vec3> path;
    IVec3 cur = bestNode;
    while (true) {
        path.emplace_back(static_cast<float>(cur.x) + 0.5f, static_cast<float>(cur.y), static_cast<float>(cur.z) + 0.5f);
        if (cur == start) break;
        auto it = cameFrom.find(cur);
        if (it == cameFrom.end()) break;
        cur = it->second;
    }
    std::reverse(path.begin(), path.end());
    return path;
}

void NavGrid::InitEmpty(const Vec3& origin, int width, int height, float cellSize) {
    m_origin = origin;
    m_width = std::max(1, width);
    m_height = std::max(1, height);
    m_cellSize = std::max(0.25f, cellSize);
    const std::size_t n = static_cast<std::size_t>(m_width) * m_height;
    m_walkable.assign(n, 1u);
    m_heights.assign(n, origin.y);
}

bool NavGrid::BuildFromTerrain(
    const World& world,
    Entity terrainEntity,
    float cellSize,
    float maxSlopeDeg,
    const std::vector<AABB>& obstacles
) {
    const auto* tc = world.GetComponent<TerrainComponent>(terrainEntity);
    const auto* tf = world.GetComponent<TransformComponent>(terrainEntity);
    if (!tc || !tf) return false;

    const Vec3 origin = tf->GetWorldPosition();
    m_cellSize = std::max(0.25f, cellSize);
    m_origin = origin;
    m_width = std::max(2, static_cast<int>(std::ceil(tc->sizeX / m_cellSize)));
    m_height = std::max(2, static_cast<int>(std::ceil(tc->sizeZ / m_cellSize)));
    const std::size_t total = static_cast<std::size_t>(m_width) * m_height;
    m_walkable.assign(total, 1u);
    m_heights.assign(total, origin.y);

    const float minNormalY = std::cos(glm::radians(std::clamp(maxSlopeDeg, 5.0f, 89.0f)));
    for (int gz = 0; gz < m_height; ++gz) {
        for (int gx = 0; gx < m_width; ++gx) {
            const float wx = origin.x + (static_cast<float>(gx) + 0.5f) * m_cellSize;
            const float wz = origin.z + (static_cast<float>(gz) + 0.5f) * m_cellSize;
            const float wy = TerrainSystem::SampleHeight(world, terrainEntity, wx, wz);
            const Vec3 nrm = TerrainSystem::SampleNormal(world, terrainEntity, wx, wz);
            const std::size_t idx = static_cast<std::size_t>(gz) * m_width + gx;
            m_heights[idx] = wy;
            bool ok = (nrm.y >= minNormalY);
            if (ok) {
                for (const auto& box : obstacles) {
                    if (!box.valid) continue;
                    if (wx >= box.min.x && wx <= box.max.x && wz >= box.min.z && wz <= box.max.z &&
                        wy >= box.min.y - 1.0f && wy <= box.max.y + 0.5f) {
                        ok = false;
                        break;
                    }
                }
            }
            m_walkable[idx] = ok ? 1u : 0u;
        }
    }
    return true;
}

void NavGrid::SetCellWalkable(int gx, int gz, bool walkable) {
    if (gx < 0 || gx >= m_width || gz < 0 || gz >= m_height) return;
    m_walkable[static_cast<std::size_t>(gz) * m_width + gx] = walkable ? 1u : 0u;
}

bool NavGrid::IsCellWalkable(int gx, int gz) const noexcept {
    if (gx < 0 || gx >= m_width || gz < 0 || gz >= m_height) return false;
    return m_walkable[static_cast<std::size_t>(gz) * m_width + gx] != 0;
}

bool NavGrid::WorldToGrid(const Vec3& worldPos, int& outGx, int& outGz) const noexcept {
    if (m_width <= 0 || m_height <= 0) return false;
    outGx = std::clamp(static_cast<int>(std::floor((worldPos.x - m_origin.x) / m_cellSize)), 0, m_width - 1);
    outGz = std::clamp(static_cast<int>(std::floor((worldPos.z - m_origin.z) / m_cellSize)), 0, m_height - 1);
    return true;
}

Vec3 NavGrid::GridToWorld(int gx, int gz) const noexcept {
    const int cx = std::clamp(gx, 0, std::max(0, m_width - 1));
    const int cz = std::clamp(gz, 0, std::max(0, m_height - 1));
    const float h = m_heights.empty() ? m_origin.y : m_heights[static_cast<std::size_t>(cz) * m_width + cx];
    return Vec3(
        m_origin.x + (static_cast<float>(cx) + 0.5f) * m_cellSize,
        h,
        m_origin.z + (static_cast<float>(cz) + 0.5f) * m_cellSize
    );
}

bool NavGrid::HasLineOfSight(int x0, int z0, int x1, int z1) const noexcept {
    int dx = std::abs(x1 - x0);
    int dz = std::abs(z1 - z0);
    int sx = (x0 < x1) ? 1 : -1;
    int sz = (z0 < z1) ? 1 : -1;
    int err = dx - dz;
    int x = x0, z = z0;
    while (true) {
        if (!IsCellWalkable(x, z)) return false;
        if (x == x1 && z == z1) break;
        const int e2 = 2 * err;
        if (e2 > -dz) { err -= dz; x += sx; }
        if (e2 < dx)  { err += dx; z += sz; }
    }
    return true;
}

std::vector<Vec3> NavGrid::FindPath(const Vec3& startWorld, const Vec3& goalWorld, bool smooth) const {
    int sx = 0, sz = 0, gx = 0, gz = 0;
    if (!WorldToGrid(startWorld, sx, sz) || !WorldToGrid(goalWorld, gx, gz)) return {};
    if (!IsCellWalkable(sx, sz) || !IsCellWalkable(gx, gz)) return {};

    const int startIdx = sz * m_width + sx;
    const int goalIdx = gz * m_width + gx;
    const std::size_t n = static_cast<std::size_t>(m_width) * m_height;

    std::vector<float> gScore(n, 1e30f);
    std::vector<int> cameFrom(n, -1);
    std::vector<std::uint8_t> closed(n, 0);
    std::priority_queue<GridNode, std::vector<GridNode>, std::greater<GridNode>> open;

    auto heuristic = [&](int x, int z) {
        const float dx = static_cast<float>(gx - x);
        const float dz = static_cast<float>(gz - z);
        return std::sqrt(dx * dx + dz * dz);
    };

    gScore[static_cast<std::size_t>(startIdx)] = 0.0f;
    open.push({startIdx, heuristic(sx, sz)});

    constexpr int kNbrs[8][2] = {{1,0}, {-1,0}, {0,1}, {0,-1}, {1,1}, {1,-1}, {-1,1}, {-1,-1}};
    bool found = false;

    while (!open.empty()) {
        const int cur = open.top().idx;
        open.pop();
        if (cur == goalIdx) { found = true; break; }
        if (closed[static_cast<std::size_t>(cur)]) continue;
        closed[static_cast<std::size_t>(cur)] = 1;

        const int cx = cur % m_width;
        const int cz = cur / m_width;
        for (const auto& nb : kNbrs) {
            const int nx = cx + nb[0];
            const int nz = cz + nb[1];
            if (!IsCellWalkable(nx, nz)) continue;
            // 对角线防穿角检测
            if (nb[0] != 0 && nb[1] != 0 && (!IsCellWalkable(cx + nb[0], cz) || !IsCellWalkable(cx, cz + nb[1]))) {
                continue;
            }
            const int nIdx = nz * m_width + nx;
            const float stepCost = (nb[0] != 0 && nb[1] != 0) ? 1.41421356f : 1.0f;
            const float tent = gScore[static_cast<std::size_t>(cur)] + stepCost;
            if (tent < gScore[static_cast<std::size_t>(nIdx)]) {
                cameFrom[static_cast<std::size_t>(nIdx)] = cur;
                gScore[static_cast<std::size_t>(nIdx)] = tent;
                open.push({nIdx, tent + heuristic(nx, nz)});
            }
        }
    }

    if (!found) return {};
    std::vector<IVec2> cells;
    int cur = goalIdx;
    while (cur != -1) {
        cells.emplace_back(cur % m_width, cur / m_width);
        if (cur == startIdx) break;
        cur = cameFrom[static_cast<std::size_t>(cur)];
    }
    std::reverse(cells.begin(), cells.end());

    if (smooth && cells.size() > 2) {
        std::vector<IVec2> smoothed;
        smoothed.push_back(cells.front());
        std::size_t anchor = 0;
        while (anchor + 1 < cells.size()) {
            std::size_t furthest = anchor + 1;
            for (std::size_t j = cells.size() - 1; j > anchor + 1; --j) {
                if (HasLineOfSight(cells[anchor].x, cells[anchor].y, cells[j].x, cells[j].y)) {
                    furthest = j;
                    break;
                }
            }
            smoothed.push_back(cells[furthest]);
            anchor = furthest;
        }
        cells = std::move(smoothed);
    }

    std::vector<Vec3> out;
    out.reserve(cells.size());
    for (const auto& c : cells) {
        out.push_back(GridToWorld(c.x, c.y));
    }
    return out;
}

void NavigationSystem::Update(World& world, PhysicsWorld* physics, float deltaTime) {
    if (deltaTime <= 0.0f) return;

    for (Entity e : world.View<TransformComponent, NavAgentComponent>()) {
        auto* tf = world.GetComponent<TransformComponent>(e);
        auto* nav = world.GetComponent<NavAgentComponent>(e);
        if (!nav->autoMove || !nav->hasPath || nav->currentWaypoint >= nav->waypoints.size()) {
            if (physics && world.HasComponent<CharacterControllerComponent>(e)) {
                physics->MoveCharacter(world, e, Vec3(0.0f), false);
            }
            continue;
        }

        const Vec3 target = nav->waypoints[nav->currentWaypoint];
        const Vec3 toTarget = target - tf->position;
        const Vec3 flatDelta(toTarget.x, 0.0f, toTarget.z);
        const float dist = glm::length(flatDelta);

        if (dist <= std::max(0.05f, nav->stoppingDistance)) {
            ++nav->currentWaypoint;
            if (nav->currentWaypoint >= nav->waypoints.size()) {
                nav->hasPath = false;
                if (physics && world.HasComponent<CharacterControllerComponent>(e)) {
                    physics->MoveCharacter(world, e, Vec3(0.0f), false);
                }
            }
            continue;
        }

        const Vec3 dir = flatDelta / dist;
        // 面向移动方向（-Z 为角色前向）
        const float targetYaw = std::atan2(-dir.x, -dir.z);
        tf->rotation = glm::slerp(tf->rotation, glm::angleAxis(targetYaw, Vec3(0.0f, 1.0f, 0.0f)), std::min(1.0f, deltaTime * 10.0f));
        tf->dirty = true;

        if (physics && world.HasComponent<CharacterControllerComponent>(e)) {
            physics->MoveCharacter(world, e, dir * nav->moveSpeed, false);
        } else {
            const float step = std::min(dist, nav->moveSpeed * deltaTime);
            tf->position += dir * step;
            tf->position.y = glm::mix(tf->position.y, target.y, std::min(1.0f, deltaTime * 8.0f));
        }
    }
    TransformSystem::UpdateAll(world);
}

} // namespace vipterra
