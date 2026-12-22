#pragma once
/**
 * @file WorldStreamer.h
 * @brief 开放世界分区流式加载器与浮点原点偏移（Origin Shifting）系统
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/World.h"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

class PhysicsWorld;

class WorldStreamer {
public:
    using CellLoadCallback = std::function<void(int cx, int cz, std::vector<Entity>& outSpawnedEntities)>;
    using CellUnloadCallback = std::function<void(int cx, int cz)>;

    void Configure(float cellSize, int loadRadius, int unloadRadius, int maxLoadsPerFrame = 2);
    void SetEnabled(bool enabled) noexcept { m_enabled = enabled; }
    bool IsEnabled() const noexcept { return m_enabled; }
    void BindCellPrefab(int cx, int cz, const std::string& prefabPath);
    void SetCellCallbacks(CellLoadCallback onLoad, CellUnloadCallback onUnload);

    /// 按观察者世界位置执行滞回区块流式加载/卸载（受 maxLoadsPerFrame 预算控制）
    void Update(World& world, const Vec3& viewerPos);

    bool IsCellLoaded(int cx, int cz) const;
    std::size_t GetLoadedCellCount() const noexcept { return m_loadedCells.size(); }
    void Clear(World* world = nullptr);

    /// 平移全部根实体以防止超大世界坐标单精度浮点抖动，并累计双精度全局原点偏移
    void ShiftWorldOrigin(World& world, const Vec3& shiftDelta, PhysicsWorld* physics = nullptr);
    glm::dvec3 GetWorldOriginOffset() const noexcept { return m_originOffset; }
    void ResetOriginOffset() noexcept { m_originOffset = glm::dvec3(0.0); }

    IVec2 WorldToCell(const Vec3& pos) const noexcept;

private:
    static std::uint64_t PackCellKey(int cx, int cz) noexcept;

    struct LoadedCell {
        int cx = 0;
        int cz = 0;
        std::vector<Entity> entities;
    };

    float m_cellSize = 64.0f;
    int m_loadRadius = 2;
    int m_unloadRadius = 3;
    int m_maxLoadsPerFrame = 2;

    std::unordered_map<std::uint64_t, LoadedCell> m_loadedCells;
    std::unordered_map<std::uint64_t, std::string> m_cellPrefabs;
    CellLoadCallback m_onLoad;
    CellUnloadCallback m_onUnload;
    glm::dvec3 m_originOffset{0.0};
    bool m_enabled = false;
};

} // namespace vipterra
