/**
 * @file NavigationSystem.cpp
 * @brief 双模态导航寻路系统实现（thread_local 扁平节点池 3D 体素 A* + 分帧预算队列 + O(L) 2.5D 地形 NavGrid）
 */

#include "vipterra/ai/NavigationSystem.h"
#include "vipterra/core/JobSystem.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/physics/PhysicsWorld.h"
#include "vipterra/terrain/TerrainSystem.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <vector>

namespace vipterra {
namespace {

constexpr int kVoxelFloorDiv(int a, int b) noexcept {
    return (a >= 0) ? (a / b) : ((a - b + 1) / b);
}

constexpr int kVoxelFloorMod(int a, int b) noexcept {
    const int r = a % b;
    return (r < 0) ? (r + b) : r;
}

inline std::uint64_t HashIVec3(const IVec3& v) noexcept {
    std::uint64_t h = static_cast<std::uint64_t>(static_cast<std::uint32_t>(v.x)) * 73856093ull;
    h ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(v.y)) * 19349663ull;
    h ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(v.z)) * 83492791ull;
    h ^= (h >> 30);
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= (h >> 27);
    h *= 0x94d049bb133111ebull;
    h ^= (h >> 31);
    return h;
}

struct VoxelNodeRecord {
    IVec3 pos{0, 0, 0};
    float g = 0.0f;
    float f = 0.0f;
    int parentIdx = -1;
    std::uint8_t closed = 0;
};

struct VoxelHashSlot {
    IVec3 pos{0, 0, 0};
    int nodeIdx = -1;
    std::uint32_t stamp = 0;
};

struct HeapItem {
    int nodeIdx = -1;
    float f = 0.0f;
};

struct VoxelAStarWorkspace {
    std::vector<VoxelNodeRecord> nodes;
    std::vector<VoxelHashSlot> table;
    std::vector<HeapItem> heap;
    std::uint32_t generation = 1;

    struct ChunkSlot {
        int cx = std::numeric_limits<int>::max();
        int cz = std::numeric_limits<int>::max();
        const VoxelChunk* ptr = nullptr;
    };
    std::array<ChunkSlot, 16> chunkCache{};

    void Reset(int maxExpansions) {
        nodes.clear();
        heap.clear();
        chunkCache.fill(ChunkSlot{});

        std::size_t desired = 16384u;
        const std::size_t minNeeded = static_cast<std::size_t>(std::max(1024, maxExpansions)) * 8u;
        while (desired < minNeeded && desired < (1u << 21)) {
            desired <<= 1;
        }
        if (table.size() < desired) {
            table.assign(desired, VoxelHashSlot{});
            generation = 1;
        } else {
            ++generation;
            if (generation == 0) {
                for (auto& s : table) s.stamp = 0;
                generation = 1;
            }
        }
    }

    int FindNode(const IVec3& pos) const noexcept {
        const std::size_t mask = table.size() - 1;
        std::size_t idx = static_cast<std::size_t>(HashIVec3(pos)) & mask;
        while (true) {
            const VoxelHashSlot& s = table[idx];
            if (s.stamp != generation) return -1;
            if (s.pos == pos) return s.nodeIdx;
            idx = (idx + 1) & mask;
        }
    }

    void RehashDouble() {
        const std::size_t newSize = table.size() * 2;
        std::vector<VoxelHashSlot> next(newSize);
        const std::size_t mask = newSize - 1;
        for (const auto& old : table) {
            if (old.stamp != generation) continue;
            std::size_t idx = static_cast<std::size_t>(HashIVec3(old.pos)) & mask;
            while (next[idx].stamp == generation) idx = (idx + 1) & mask;
            next[idx] = old;
        }
        table = std::move(next);
    }

    int GetOrCreateNode(const IVec3& pos, bool& outCreated) {
        if ((nodes.size() + 1) * 2 >= table.size()) {
            RehashDouble();
        }
        const std::size_t mask = table.size() - 1;
        std::size_t idx = static_cast<std::size_t>(HashIVec3(pos)) & mask;
        while (true) {
            VoxelHashSlot& s = table[idx];
            if (s.stamp != generation) {
                const int newIdx = static_cast<int>(nodes.size());
                nodes.push_back({pos, 1e30f, 1e30f, -1, 0});
                s.pos = pos;
                s.nodeIdx = newIdx;
                s.stamp = generation;
                outCreated = true;
                return newIdx;
            }
            if (s.pos == pos) {
                outCreated = false;
                return s.nodeIdx;
            }
            idx = (idx + 1) & mask;
        }
    }

    BlockId GetBlockCached(const VoxelWorld& voxels, int x, int y, int z) noexcept {
        if (y < 0 || y >= VoxelChunk::kSizeY) return kBlockAir;
        const int cx = kVoxelFloorDiv(x, VoxelChunk::kSizeX);
        const int cz = kVoxelFloorDiv(z, VoxelChunk::kSizeZ);
        const std::size_t slotIdx = (static_cast<std::size_t>(cx) & 3u) | ((static_cast<std::size_t>(cz) & 3u) << 2);
        ChunkSlot& cs = chunkCache[slotIdx];
        if (cs.cx != cx || cs.cz != cz) {
            cs.cx = cx;
            cs.cz = cz;
            cs.ptr = voxels.GetChunk(cx, cz);
        }
        if (!cs.ptr) return kBlockAir;
        return cs.ptr->GetBlock(kVoxelFloorMod(x, VoxelChunk::kSizeX), y, kVoxelFloorMod(z, VoxelChunk::kSizeZ));
    }
};

struct NavGridScratch {
    std::vector<float> gScore;
    std::vector<int> cameFrom;
    std::vector<std::uint8_t> closed;
    std::vector<std::uint32_t> stamp;
    std::uint32_t gen = 1;
    std::vector<HeapItem> heap;

    void BeginQuery(std::size_t n) {
        heap.clear();
        if (gScore.size() < n) {
            gScore.assign(n, 1e30f);
            cameFrom.assign(n, -1);
            closed.assign(n, 0);
            stamp.assign(n, 0);
            gen = 1;
        } else {
            ++gen;
            if (gen == 0) {
                std::fill(stamp.begin(), stamp.end(), 0u);
                gen = 1;
            }
        }
    }
};

} // namespace

std::vector<Vec3> NavigationSystem::FindVoxelPath(
    const VoxelWorld& voxels,
    const IVec3& start,
    const IVec3& goal,
    const VoxelPathParams& params,
    int* outExpansions
) {
    if (outExpansions) *outExpansions = 0;
    const auto chunkReadLock = voxels.LockChunksRead();
    if (start == goal) {
        const glm::dvec3 voxelOriginOff = voxels.GetWorldOriginOffsetD();
        return { Vec3(
            static_cast<float>(static_cast<double>(start.x) + 0.5 - voxelOriginOff.x),
            static_cast<float>(static_cast<double>(start.y) - voxelOriginOff.y),
            static_cast<float>(static_cast<double>(start.z) + 0.5 - voxelOriginOff.z)
        ) };
    }

    thread_local VoxelAStarWorkspace ws;
    ws.Reset(params.maxExpansions);

    // 预构建 512 项通行查找表：bit0=solid, bit1=hazard, bit2=fluid
    std::array<std::uint8_t, 512> passLut{};
    for (BlockId id = 0; id < 512; ++id) {
        const BlockDef* def = voxels.GetBlockDef(id);
        std::uint8_t flags = 0;
        if (def && def->solid) flags |= 0x01u;
        if (def && def->isFluid) flags |= 0x04u;
        if (std::find(params.hazardBlocks.begin(), params.hazardBlocks.end(), id) != params.hazardBlocks.end()) {
            flags |= 0x02u;
        }
        passLut[id] = flags;
    }

    auto classifyBlock = [&](BlockId id) noexcept -> std::uint8_t {
        if (id < passLut.size()) return passLut[id];
        const BlockDef* def = voxels.GetBlockDef(id);
        std::uint8_t flags = 0;
        if (def && def->solid) flags |= 0x01u;
        if (def && def->isFluid) flags |= 0x04u;
        if (std::find(params.hazardBlocks.begin(), params.hazardBlocks.end(), id) != params.hazardBlocks.end()) {
            flags |= 0x02u;
        }
        return flags;
    };

    auto isSolid = [&](int x, int y, int z) noexcept -> bool {
        return (classifyBlock(ws.GetBlockCached(voxels, x, y, z)) & 0x01u) != 0;
    };

    auto hasClearance = [&](int x, int y, int z) noexcept -> bool {
        if (y < 0 || y + params.agentHeightBlocks > VoxelChunk::kSizeY) return false;
        for (int dy = 0; dy < params.agentHeightBlocks; ++dy) {
            const std::uint8_t f = classifyBlock(ws.GetBlockCached(voxels, x, y + dy, z));
            if (f & (0x01u | 0x02u)) return false; // solid or hazard
            if (params.mode == VoxelMoveMode::Swim && ((f & 0x04u) == 0)) return false;
        }
        return true;
    };

    auto heuristic = [&](const IVec3& p) noexcept -> float {
        const IVec3 d = glm::abs(goal - p);
        if (params.mode == VoxelMoveMode::Walk) {
            const float vCost = (goal.y > p.y)
                ? (0.4f * static_cast<float>(goal.y - p.y))
                : (0.35f * static_cast<float>(p.y - goal.y));
            return static_cast<float>(d.x + d.z) + vCost;
        }
        return static_cast<float>(d.x + d.y + d.z);
    };

    auto heapCmp = [](const HeapItem& a, const HeapItem& b) noexcept {
        return a.f > b.f;
    };

    bool dummyCreated = false;
    const int startIdx = ws.GetOrCreateNode(start, dummyCreated);
    ws.nodes[static_cast<std::size_t>(startIdx)].g = 0.0f;
    ws.nodes[static_cast<std::size_t>(startIdx)].f = heuristic(start);
    ws.heap.push_back({startIdx, ws.nodes[static_cast<std::size_t>(startIdx)].f});

    constexpr int kCardinals[4][2] = {{1,0}, {-1,0}, {0,1}, {0,-1}};
    constexpr int kDirs3D[6][3] = {{1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0}, {0,0,1}, {0,0,-1}};

    int expansions = 0;
    int goalNodeIdx = -1;

    while (!ws.heap.empty() && expansions < params.maxExpansions) {
        std::pop_heap(ws.heap.begin(), ws.heap.end(), heapCmp);
        const HeapItem top = ws.heap.back();
        ws.heap.pop_back();

        VoxelNodeRecord& curRec = ws.nodes[static_cast<std::size_t>(top.nodeIdx)];
        if (curRec.closed || top.f > curRec.f + 1e-5f) {
            continue;
        }
        if (curRec.pos == goal) {
            goalNodeIdx = top.nodeIdx;
            break;
        }
        curRec.closed = 1;
        ++expansions;

        const IVec3 curPos = curRec.pos;
        const float curG = curRec.g;

        auto pushNeighbor = [&](const IVec3& nxt, float stepCost) {
            bool created = false;
            const int nIdx = ws.GetOrCreateNode(nxt, created);
            VoxelNodeRecord& nRec = ws.nodes[static_cast<std::size_t>(nIdx)];
            if (nRec.closed) return;
            const float tentative = curG + stepCost;
            if (created || tentative < nRec.g) {
                nRec.parentIdx = top.nodeIdx;
                nRec.g = tentative;
                nRec.f = tentative + heuristic(nxt);
                ws.heap.push_back({nIdx, nRec.f});
                std::push_heap(ws.heap.begin(), ws.heap.end(), heapCmp);
            }
        };

        if (params.mode == VoxelMoveMode::Walk) {
            for (const auto& d : kCardinals) {
                const int nx = curPos.x + d[0];
                const int nz = curPos.z + d[1];
                if (hasClearance(nx, curPos.y, nz) && isSolid(nx, curPos.y - 1, nz)) {
                    pushNeighbor(IVec3(nx, curPos.y, nz), 1.0f);
                } else if (hasClearance(nx, curPos.y + 1, nz) && isSolid(nx, curPos.y, nz) &&
                           hasClearance(curPos.x, curPos.y + 1, curPos.z)) {
                    pushNeighbor(IVec3(nx, curPos.y + 1, nz), 1.4f);
                } else if (hasClearance(nx, curPos.y, nz)) {
                    for (int drop = 1; drop <= params.maxDropHeight; ++drop) {
                        const int ny = curPos.y - drop;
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
                const IVec3 nxt(curPos.x + d[0], curPos.y + d[1], curPos.z + d[2]);
                if (hasClearance(nxt.x, nxt.y, nxt.z)) {
                    pushNeighbor(nxt, 1.0f);
                }
            }
        }
    }

    if (outExpansions) *outExpansions = expansions;
    if (goalNodeIdx < 0) return {};
    const glm::dvec3 voxelOriginOff = voxels.GetWorldOriginOffsetD();
    std::vector<Vec3> path;
    int trace = goalNodeIdx;
    while (trace >= 0) {
        const auto& rec = ws.nodes[static_cast<std::size_t>(trace)];
        path.emplace_back(
            static_cast<float>(static_cast<double>(rec.pos.x) + 0.5 - voxelOriginOff.x),
            static_cast<float>(static_cast<double>(rec.pos.y) - voxelOriginOff.y),
            static_cast<float>(static_cast<double>(rec.pos.z) + 0.5 - voxelOriginOff.z)
        );
        if (trace == startIdx) break;
        trace = rec.parentIdx;
    }
    std::reverse(path.begin(), path.end());
    return path;
}

void NavigationSystem::RequestVoxelPath(
    World& world,
    Entity agent,
    const VoxelWorld* voxels,
    const IVec3& start,
    const IVec3& goal,
    const VoxelPathParams& params
) {
    if (!voxels || agent.IsNull() || !world.IsAlive(agent)) return;
    if (auto it = m_asyncJobs.find(agent.Pack()); it != m_asyncJobs.end()) {
        if (it->second.cancelled) it->second.cancelled->store(true, std::memory_order_release);
        if (it->second.future.valid()) m_cancelledFutures.push_back(std::move(it->second.future));
        m_asyncJobs.erase(it);
    }
    if (auto* nav = world.GetComponent<NavAgentComponent>(agent)) {
        nav->pathPending = true;
    }
    for (auto& req : m_pendingRequests) {
        if (req.agent == agent) {
            req.voxels = voxels;
            req.start = start;
            req.goal = goal;
            req.params = params;
            return;
        }
    }
    m_pendingRequests.push_back({agent, voxels, start, goal, params});
}

void NavigationSystem::RequestVoxelPathAsync(
    World& world,
    Entity agent,
    const VoxelWorld* voxels,
    const IVec3& start,
    const IVec3& goal,
    const VoxelPathParams& params
) {
    if (!voxels || agent.IsNull() || !world.IsAlive(agent)) return;
    CancelPathRequest(agent, &world);
    if (auto* nav = world.GetComponent<NavAgentComponent>(agent)) {
        nav->pathPending = true;
    }
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    AsyncVoxelJob job;
    job.agent = agent;
    job.voxels = voxels;
    job.cancelled = cancelFlag;
    job.future = JobSystem::Instance().Submit([voxels, start, goal, params, cancelFlag]() -> AsyncVoxelResult {
        AsyncVoxelResult res;
        if (cancelFlag->load(std::memory_order_acquire)) return res;
        const auto readLock = voxels->LockChunksRead();
        res.capturedOriginOffset = voxels->GetWorldOriginOffsetD();
        res.waypoints = FindVoxelPath(*voxels, start, goal, params, nullptr);
        return res;
    });
    m_asyncJobs[agent.Pack()] = std::move(job);
}

void NavigationSystem::CancelPathRequest(Entity agent, World* world) {
    for (auto it = m_pendingRequests.begin(); it != m_pendingRequests.end(); ) {
        if (it->agent == agent) it = m_pendingRequests.erase(it);
        else ++it;
    }
    if (auto it = m_asyncJobs.find(agent.Pack()); it != m_asyncJobs.end()) {
        if (it->second.cancelled) it->second.cancelled->store(true, std::memory_order_release);
        if (it->second.future.valid()) {
            m_cancelledFutures.push_back(std::move(it->second.future));
        }
        m_asyncJobs.erase(it);
    }
    if (world && world->IsAlive(agent)) {
        if (auto* nav = world->GetComponent<NavAgentComponent>(agent)) {
            nav->pathPending = false;
        }
    }
}

void NavigationSystem::ShiftOrigin(World& world, const Vec3& shiftDelta) {
    if (glm::length2(shiftDelta) < 1e-8f) return;
    if (auto* pool = world.GetPool<NavAgentComponent>()) {
        for (auto& nav : pool->Data()) {
            for (Vec3& wp : nav.waypoints) {
                wp -= shiftDelta;
            }
        }
    }
    // 注：m_pendingRequests 中存储的是体素网格整数坐标，严禁随渲染浮点原点平移；
    // FindVoxelPath 返回世界航点时会自动减去 voxels.GetWorldOriginOffsetD()。
}

void NavigationSystem::Clear() {
    m_pendingRequests.clear();
    for (auto& kv : m_asyncJobs) {
        if (kv.second.cancelled) kv.second.cancelled->store(true, std::memory_order_release);
    }
    for (auto& kv : m_asyncJobs) {
        if (kv.second.future.valid()) kv.second.future.wait();
    }
    m_asyncJobs.clear();
    for (auto& f : m_cancelledFutures) {
        if (f.valid()) f.wait();
    }
    m_cancelledFutures.clear();
}

std::uint64_t StreamingNavWorld::PackTileKey(int tx, int tz, int layer) noexcept {
    const std::uint64_t ux = static_cast<std::uint32_t>(tx) & 0xFFFFFFu;
    const std::uint64_t uz = static_cast<std::uint32_t>(tz) & 0xFFFFFFu;
    const std::uint64_t ul = static_cast<std::uint16_t>(layer) & 0xFFFFu;
    return (ul << 48) | (ux << 24) | uz;
}

void StreamingNavWorld::Configure(float tileSize, float cellSize) {
    m_tileSize = std::max(4.0f, tileSize);
    m_cellSize = std::max(0.25f, cellSize);
}

void StreamingNavWorld::LoadTile(int tx, int tz, int layer, NavGrid grid) {
    m_tiles[PackTileKey(tx, tz, layer)] = TileEntry{tx, tz, layer, std::move(grid)};
}

void StreamingNavWorld::UnloadTile(int tx, int tz, int layer) {
    m_tiles.erase(PackTileKey(tx, tz, layer));
}

bool StreamingNavWorld::HasTile(int tx, int tz, int layer) const {
    return m_tiles.find(PackTileKey(tx, tz, layer)) != m_tiles.end();
}

void StreamingNavWorld::AddDynamicObstacle(std::uint32_t obstacleId, const AABB& worldBounds) {
    m_obstacles[obstacleId] = worldBounds;
}

void StreamingNavWorld::RemoveDynamicObstacle(std::uint32_t obstacleId) {
    m_obstacles.erase(obstacleId);
}

bool StreamingNavWorld::IsWalkableWorld(float worldX, float worldZ, int layer) const {
    for (const auto& [_, obs] : m_obstacles) {
        if (obs.valid &&
            worldX >= obs.min.x && worldX <= obs.max.x &&
            worldZ >= obs.min.z && worldZ <= obs.max.z) {
            return false;
        }
    }
    const double wx = static_cast<double>(worldX) + static_cast<double>(m_originOffset.x);
    const double wz = static_cast<double>(worldZ) + static_cast<double>(m_originOffset.z);
    const int tx = static_cast<int>(std::floor(wx / static_cast<double>(m_tileSize)));
    const int tz = static_cast<int>(std::floor(wz / static_cast<double>(m_tileSize)));
    auto it = m_tiles.find(PackTileKey(tx, tz, layer));
    if (it == m_tiles.end()) return false;
    int gx = 0, gz = 0;
    if (!it->second.grid.WorldToGrid(Vec3(worldX, 0.0f, worldZ), gx, gz)) return false;
    return it->second.grid.IsCellWalkable(gx, gz);
}

std::vector<Vec3> StreamingNavWorld::FindPath(
    const Vec3& startWorld,
    const Vec3& goalWorld,
    int layer,
    int maxExpansions
) const {
    const float invCell = 1.0f / std::max(0.25f, m_cellSize);
    const IVec2 startCell(
        static_cast<int>(std::floor((startWorld.x + m_originOffset.x) * invCell)),
        static_cast<int>(std::floor((startWorld.z + m_originOffset.z) * invCell))
    );
    const IVec2 goalCell(
        static_cast<int>(std::floor((goalWorld.x + m_originOffset.x) * invCell)),
        static_cast<int>(std::floor((goalWorld.z + m_originOffset.z) * invCell))
    );
    auto cellCenter = [&](const IVec2& c) -> Vec3 {
        return Vec3(
            (static_cast<float>(c.x) + 0.5f) * m_cellSize - m_originOffset.x,
            startWorld.y,
            (static_cast<float>(c.y) + 0.5f) * m_cellSize - m_originOffset.z
        );
    };
    if (startCell == goalCell) return {cellCenter(startCell)};

    auto packCell = [](int gx, int gz) noexcept -> std::uint64_t {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(gx)) << 32) | static_cast<std::uint32_t>(gz);
    };
    struct Node {
        IVec2 c{0, 0};
        float g = 0.0f;
        float f = 0.0f;
        std::uint64_t parent = 0;
        bool hasParent = false;
        bool closed = false;
    };
    std::unordered_map<std::uint64_t, Node> nodes;
    struct HeapItem {
        std::uint64_t key = 0;
        float f = 0.0f;
        bool operator>(const HeapItem& o) const noexcept { return f > o.f; }
    };
    std::vector<HeapItem> open;
    auto heuristic = [&](const IVec2& a) {
        return std::hypot(static_cast<float>(goalCell.x - a.x), static_cast<float>(goalCell.y - a.y));
    };

    const std::uint64_t sKey = packCell(startCell.x, startCell.y);
    const std::uint64_t gKey = packCell(goalCell.x, goalCell.y);
    nodes[sKey] = Node{startCell, 0.0f, heuristic(startCell), 0, false, false};
    open.push_back({sKey, nodes[sKey].f});

    constexpr int kNbrs[8][2] = {{1,0},{-1,0},{0,1},{0,-1},{1,1},{1,-1},{-1,1},{-1,-1}};
    int expansions = 0;
    bool found = false;
    while (!open.empty() && expansions < maxExpansions) {
        std::pop_heap(open.begin(), open.end(), std::greater<HeapItem>{});
        const HeapItem top = open.back();
        open.pop_back();
        auto& cur = nodes[top.key];
        if (cur.closed) continue;
        if (top.key == gKey) { found = true; break; }
        cur.closed = true;
        ++expansions;

        for (const auto& nb : kNbrs) {
            const IVec2 nc(cur.c.x + nb[0], cur.c.y + nb[1]);
            const Vec3 wp = cellCenter(nc);
            if (!IsWalkableWorld(wp.x, wp.z, layer)) continue;
            const std::uint64_t nk = packCell(nc.x, nc.y);
            auto it = nodes.find(nk);
            if (it != nodes.end() && it->second.closed) continue;
            const float step = (nb[0] != 0 && nb[1] != 0) ? 1.41421356f : 1.0f;
            const float ng = cur.g + step;
            if (it == nodes.end() || ng < it->second.g) {
                const float nf = ng + heuristic(nc);
                nodes[nk] = Node{nc, ng, nf, top.key, true, false};
                open.push_back({nk, nf});
                std::push_heap(open.begin(), open.end(), std::greater<HeapItem>{});
            }
        }
    }
    if (!found) return {};
    std::vector<Vec3> out;
    std::uint64_t trace = gKey;
    while (true) {
        const Node& nd = nodes[trace];
        out.push_back(cellCenter(nd.c));
        if (!nd.hasParent || trace == sKey) break;
        trace = nd.parent;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

void StreamingNavWorld::ShiftOrigin(const Vec3& shiftDelta) noexcept {
    m_originOffset += shiftDelta;
    for (auto& [_, tile] : m_tiles) {
        tile.grid.ShiftOrigin(shiftDelta);
    }
    for (auto& [_, obs] : m_obstacles) {
        obs.min -= shiftDelta;
        obs.max -= shiftDelta;
    }
}

void StreamingNavWorld::Clear() {
    m_tiles.clear();
    m_obstacles.clear();
    m_originOffset = Vec3(0.0f);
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

void NavGrid::ShiftOrigin(const Vec3& shiftDelta) noexcept {
    m_origin -= shiftDelta;
    if (std::abs(shiftDelta.y) > 1e-6f) {
        for (float& h : m_heights) h -= shiftDelta.y;
    }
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
        const float wz = origin.z + (static_cast<float>(gz) + 0.5f) * m_cellSize;
        for (int gx = 0; gx < m_width; ++gx) {
            const float wx = origin.x + (static_cast<float>(gx) + 0.5f) * m_cellSize;
            const float wy = TerrainSystem::SampleHeight(*tc, origin, wx, wz);
            const Vec3 nrm = TerrainSystem::SampleNormal(*tc, origin, wx, wz);
            const std::size_t idx = static_cast<std::size_t>(gz) * m_width + gx;
            m_heights[idx] = wy;
            m_walkable[idx] = (nrm.y >= minNormalY) ? 1u : 0u;
        }
    }

    // 障碍物仅投影至重叠栅格矩形区间，避免 O(Cells * Obstacles) 双重全扫描
    const float invCell = 1.0f / m_cellSize;
    for (const auto& box : obstacles) {
        if (!box.valid) continue;
        const int gx0 = std::max(0, static_cast<int>(std::floor((box.min.x - origin.x) * invCell)));
        const int gx1 = std::min(m_width - 1, static_cast<int>(std::floor((box.max.x - origin.x) * invCell)));
        const int gz0 = std::max(0, static_cast<int>(std::floor((box.min.z - origin.z) * invCell)));
        const int gz1 = std::min(m_height - 1, static_cast<int>(std::floor((box.max.z - origin.z) * invCell)));
        for (int gz = gz0; gz <= gz1; ++gz) {
            const float wz = origin.z + (static_cast<float>(gz) + 0.5f) * m_cellSize;
            if (wz < box.min.z || wz > box.max.z) continue;
            for (int gx = gx0; gx <= gx1; ++gx) {
                const float wx = origin.x + (static_cast<float>(gx) + 0.5f) * m_cellSize;
                if (wx < box.min.x || wx > box.max.x) continue;
                const std::size_t idx = static_cast<std::size_t>(gz) * m_width + gx;
                if (!m_walkable[idx]) continue;
                const float wy = m_heights[idx];
                if (wy >= box.min.y - 1.0f && wy <= box.max.y + 0.5f) {
                    m_walkable[idx] = 0u;
                }
            }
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
    const int dx = std::abs(x1 - x0);
    const int dz = std::abs(z1 - z0);
    const int sx = (x0 < x1) ? 1 : -1;
    const int sz = (z0 < z1) ? 1 : -1;
    int err = dx - dz;
    int x = x0, z = z0;

    while (true) {
        if (!IsCellWalkable(x, z)) return false;
        if (x == x1 && z == z1) break;
        const int prevX = x;
        const int prevZ = z;
        const int e2 = 2 * err;
        bool steppedX = false;
        bool steppedZ = false;
        if (e2 > -dz) { err -= dz; x += sx; steppedX = true; }
        if (e2 < dx)  { err += dx; z += sz; steppedZ = true; }
        // 超覆盖（Supercover）防斜角穿障
        if (steppedX && steppedZ) {
            if (!IsCellWalkable(x, prevZ) || !IsCellWalkable(prevX, z)) return false;
        }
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

    thread_local NavGridScratch scratch;
    scratch.BeginQuery(n);

    // Octile 无 sqrt 启发函数，精确匹配 8 邻域步长 (1 / sqrt(2))
    auto heuristic = [&](int x, int z) noexcept -> float {
        const float dx = static_cast<float>(std::abs(gx - x));
        const float dz = static_cast<float>(std::abs(gz - z));
        return (dx + dz) + (1.41421356f - 2.0f) * std::min(dx, dz);
    };

    auto heapCmp = [](const HeapItem& a, const HeapItem& b) noexcept {
        return a.f > b.f;
    };

    const std::uint32_t gStamp = scratch.gen;
    scratch.stamp[static_cast<std::size_t>(startIdx)] = gStamp;
    scratch.gScore[static_cast<std::size_t>(startIdx)] = 0.0f;
    scratch.cameFrom[static_cast<std::size_t>(startIdx)] = -1;
    scratch.closed[static_cast<std::size_t>(startIdx)] = 0;
    scratch.heap.push_back({startIdx, heuristic(sx, sz)});

    constexpr int kNbrs[8][2] = {{1,0}, {-1,0}, {0,1}, {0,-1}, {1,1}, {1,-1}, {-1,1}, {-1,-1}};
    bool found = false;

    while (!scratch.heap.empty()) {
        std::pop_heap(scratch.heap.begin(), scratch.heap.end(), heapCmp);
        const int cur = scratch.heap.back().nodeIdx;
        scratch.heap.pop_back();
        if (cur == goalIdx) { found = true; break; }
        if (scratch.closed[static_cast<std::size_t>(cur)]) continue;
        scratch.closed[static_cast<std::size_t>(cur)] = 1;

        const int cx = cur % m_width;
        const int cz = cur / m_width;
        const float curG = scratch.gScore[static_cast<std::size_t>(cur)];

        for (const auto& nb : kNbrs) {
            const int nx = cx + nb[0];
            const int nz = cz + nb[1];
            if (!IsCellWalkable(nx, nz)) continue;
            if (nb[0] != 0 && nb[1] != 0 && (!IsCellWalkable(cx + nb[0], cz) || !IsCellWalkable(cx, cz + nb[1]))) {
                continue;
            }
            const int nIdx = nz * m_width + nx;
            const std::size_t unIdx = static_cast<std::size_t>(nIdx);
            if (scratch.stamp[unIdx] != gStamp) {
                scratch.stamp[unIdx] = gStamp;
                scratch.gScore[unIdx] = 1e30f;
                scratch.cameFrom[unIdx] = -1;
                scratch.closed[unIdx] = 0;
            }
            if (scratch.closed[unIdx]) continue;
            const float stepCost = (nb[0] != 0 && nb[1] != 0) ? 1.41421356f : 1.0f;
            const float tent = curG + stepCost;
            if (tent < scratch.gScore[unIdx]) {
                scratch.cameFrom[unIdx] = cur;
                scratch.gScore[unIdx] = tent;
                scratch.heap.push_back({nIdx, tent + heuristic(nx, nz)});
                std::push_heap(scratch.heap.begin(), scratch.heap.end(), heapCmp);
            }
        }
    }

    if (!found) return {};
    std::vector<IVec2> cells;
    int cur = goalIdx;
    while (cur != -1) {
        cells.emplace_back(cur % m_width, cur / m_width);
        if (cur == startIdx) break;
        cur = scratch.cameFrom[static_cast<std::size_t>(cur)];
    }
    std::reverse(cells.begin(), cells.end());

    // O(L) 前向 String-Pulling 拉直
    if (smooth && cells.size() > 2) {
        std::vector<IVec2> smoothed;
        smoothed.push_back(cells.front());
        std::size_t anchor = 0;
        while (anchor + 1 < cells.size()) {
            std::size_t furthest = anchor + 1;
            for (std::size_t j = anchor + 2; j < cells.size(); ++j) {
                if (HasLineOfSight(cells[anchor].x, cells[anchor].y, cells[j].x, cells[j].y)) {
                    furthest = j;
                } else {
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

void NavigationSystem::Update(World& world, PhysicsWorld* physics, float deltaTime, int maxQueuedNodesPerFrame) {
    m_cancelledFutures.erase(
        std::remove_if(m_cancelledFutures.begin(), m_cancelledFutures.end(),
            [](const std::future<AsyncVoxelResult>& f) {
                return !f.valid() || f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
            }),
        m_cancelledFutures.end()
    );

    // 0. 收集已完成的后台异步寻路请求，并按当前最新原点偏移补偿提交期间发生的 ShiftOrigin
    for (auto it = m_asyncJobs.begin(); it != m_asyncJobs.end(); ) {
        if (!it->second.future.valid() ||
            it->second.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        AsyncVoxelResult res = it->second.future.get();
        const Entity agent = it->second.agent;
        const VoxelWorld* voxels = it->second.voxels;
        const bool cancelled = it->second.cancelled && it->second.cancelled->load(std::memory_order_acquire);
        it = m_asyncJobs.erase(it);
        if (!cancelled && world.IsAlive(agent)) {
            if (auto* nav = world.GetComponent<NavAgentComponent>(agent)) {
                if (voxels && !res.waypoints.empty()) {
                    const glm::dvec3 deltaOff = voxels->GetWorldOriginOffsetD() - res.capturedOriginOffset;
                    if (glm::length2(deltaOff) > 1e-12) {
                        const Vec3 dF(static_cast<float>(deltaOff.x), static_cast<float>(deltaOff.y), static_cast<float>(deltaOff.z));
                        for (Vec3& wp : res.waypoints) wp -= dF;
                    }
                }
                nav->waypoints = std::move(res.waypoints);
                nav->currentWaypoint = 0;
                nav->hasPath = !nav->waypoints.empty();
                nav->pathPending = false;
            }
        }
    }

    // 1. 按实际扩展节点数预算处理待求体素寻路队列（预算不足时推迟至下一帧，避免截断失败）
    int remainingBudget = std::max(128, maxQueuedNodesPerFrame);
    bool servedAnyRequest = false;
    while (!m_pendingRequests.empty() && remainingBudget > 0) {
        const QueuedVoxelRequest& peek = m_pendingRequests.front();
        if (servedAnyRequest && remainingBudget < peek.params.maxExpansions) {
            break;
        }
        QueuedVoxelRequest req = std::move(m_pendingRequests.front());
        m_pendingRequests.pop_front();
        if (!req.voxels || !world.IsAlive(req.agent)) continue;
        auto* nav = world.GetComponent<NavAgentComponent>(req.agent);
        if (!nav) continue;

        int actualExpansions = 0;
        nav->waypoints = FindVoxelPath(*req.voxels, req.start, req.goal, req.params, &actualExpansions);
        remainingBudget -= std::max(1, actualExpansions);
        servedAnyRequest = true;
        nav->currentWaypoint = 0;
        nav->hasPath = !nav->waypoints.empty();
        nav->pathPending = false;
    }

    if (deltaTime <= 0.0f) return;

    const auto* navPool = world.GetPool<NavAgentComponent>();
    if (!navPool || navPool->Size() == 0) return;

    // 2. 构建 2D 空间哈希用于 RVO 相互速度障碍（Reciprocal Velocity Obstacles）人群避让
    struct AgentCrowdInfo {
        Entity e;
        Vec3 pos;
        Vec3 vel;
        float radius;
    };
    constexpr float kCrowdCell = 2.5f;
    auto packCrowdCell = [](int gx, int gz) noexcept -> std::uint64_t {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(gx)) << 32) | static_cast<std::uint32_t>(gz);
    };
    std::vector<AgentCrowdInfo> crowdAgents;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> crowdGrid;
    crowdAgents.reserve(navPool->Size());
    float maxAgentRadius = 0.5f;
    world.ForEach<TransformComponent, NavAgentComponent>([&](Entity e, TransformComponent& tf, NavAgentComponent& nav) {
        const std::uint32_t idx = static_cast<std::uint32_t>(crowdAgents.size());
        maxAgentRadius = std::max(maxAgentRadius, nav.agentRadius);
        crowdAgents.push_back({e, tf.position, nav.currentVelocity, nav.agentRadius});
        const int gx = static_cast<int>(std::floor(tf.position.x / kCrowdCell));
        const int gz = static_cast<int>(std::floor(tf.position.z / kCrowdCell));
        crowdGrid[packCrowdCell(gx, gz)].push_back(idx);
    });

    world.ForEach<TransformComponent, NavAgentComponent>([&](Entity e, TransformComponent& tfComp, NavAgentComponent& navComp) {
        auto* tf = &tfComp;
        auto* nav = &navComp;
        if (!nav->autoMove || !nav->hasPath || nav->currentWaypoint >= nav->waypoints.size()) {
            nav->currentVelocity = Vec3(0.0f);
            if (physics && world.HasComponent<CharacterControllerComponent>(e)) {
                physics->MoveCharacter(world, e, Vec3(0.0f), false);
            }
            return;
        }

        const auto* cc = world.GetComponent<CharacterControllerComponent>(e);
        const bool isVertical3D = cc && (cc->movementMode == CharacterMovementMode::Swimming ||
                                         cc->movementMode == CharacterMovementMode::Flying);

        const Vec3 target = nav->waypoints[nav->currentWaypoint];
        const Vec3 toTarget = target - tf->position;
        const Vec3 flatDelta(toTarget.x, 0.0f, toTarget.z);
        const float dist = isVertical3D ? glm::length(toTarget) : glm::length(flatDelta);

        if (dist <= std::max(0.05f, nav->stoppingDistance)) {
            ++nav->currentWaypoint;
            if (nav->currentWaypoint >= nav->waypoints.size()) {
                nav->hasPath = false;
                nav->currentVelocity = Vec3(0.0f);
                if (physics && cc) {
                    physics->MoveCharacter(world, e, Vec3(0.0f), false);
                }
            }
            return;
        }

        const Vec3 prefDir = (dist > 1e-6f) ? ((isVertical3D ? toTarget : flatDelta) / dist) : Vec3(0.0f, 0.0f, -1.0f);
        Vec3 desiredVel = prefDir * nav->moveSpeed;

        // RVO 人群避让：按代理半径动态扩充邻域搜索半径，同坐标重叠时按 entity.index 破对称
        if (nav->enableCrowdAvoidance && nav->avoidanceStrength > 0.001f && crowdAgents.size() > 1u) {
            const int gx = static_cast<int>(std::floor(tf->position.x / kCrowdCell));
            const int gz = static_cast<int>(std::floor(tf->position.z / kCrowdCell));
            const float maxInteract = (nav->agentRadius + maxAgentRadius) * 1.15f * 2.5f;
            const int searchRad = std::clamp(static_cast<int>(std::ceil(maxInteract / kCrowdCell)), 1, 6);
            Vec3 avoidSteer(0.0f);
            for (int dz = -searchRad; dz <= searchRad; ++dz) {
                for (int dx = -searchRad; dx <= searchRad; ++dx) {
                    auto gIt = crowdGrid.find(packCrowdCell(gx + dx, gz + dz));
                    if (gIt == crowdGrid.end()) continue;
                    for (std::uint32_t nbIdx : gIt->second) {
                        const auto& nb = crowdAgents[nbIdx];
                        if (nb.e == e) continue;
                        Vec3 diff = tf->position - nb.pos;
                        diff.y = 0.0f;
                        const float d = glm::length(diff);
                        const float minSep = (nav->agentRadius + nb.radius) * 1.15f;
                        const float interactRange = minSep * 2.5f;
                        if (d < interactRange) {
                            Vec3 pushDir;
                            if (d > 1e-4f) {
                                pushDir = diff / d;
                            } else {
                                const float sign = (e.index < nb.e.index) ? 1.0f : -1.0f;
                                pushDir = Vec3(sign, 0.0f, 0.0f);
                            }
                            const Vec3 tangent(-pushDir.z, 0.0f, pushDir.x);
                            const float weight = (interactRange - d) / std::max(0.01f, interactRange);
                            avoidSteer += (pushDir + tangent * 0.45f) * (weight * nav->moveSpeed * 1.6f);
                        }
                    }
                }
            }
            desiredVel += avoidSteer * nav->avoidanceStrength;
            const float speedLen = glm::length(desiredVel);
            if (speedLen > nav->moveSpeed * 1.25f) {
                desiredVel = (desiredVel / speedLen) * (nav->moveSpeed * 1.25f);
            }
        }
        nav->currentVelocity = desiredVel;
        const Vec3 flatDesired(desiredVel.x, 0.0f, desiredVel.z);
        const Vec3 yawDir = (glm::length2(flatDesired) > 1e-6f) ? glm::normalize(flatDesired) : Vec3(0.0f, 0.0f, -1.0f);

        const float targetYaw = std::atan2(-yawDir.x, -yawDir.z);
        tf->rotation = glm::slerp(tf->rotation, glm::angleAxis(targetYaw, Vec3(0.0f, 1.0f, 0.0f)), std::min(1.0f, deltaTime * 10.0f));
        tf->dirty = true;

        if (physics && cc) {
            physics->MoveCharacter(world, e, desiredVel, false);
        } else {
            const float speedMag = glm::length(desiredVel);
            const float step = std::min(dist, speedMag * deltaTime);
            const Vec3 moveVec = (speedMag > 1e-6f) ? (desiredVel / speedMag) : prefDir;
            tf->position += moveVec * step;
            if (!isVertical3D) {
                tf->position.y = glm::mix(tf->position.y, target.y, std::min(1.0f, deltaTime * 8.0f));
            }
            if (world.GetParent(e).IsNull()) {
                tf->worldMatrix = tf->GetLocalMatrix();
                tf->RefreshLocalCache();
                tf->dirty = false;
            }
        }
    });
}

} // namespace vipterra
