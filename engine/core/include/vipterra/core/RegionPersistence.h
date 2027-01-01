#pragma once
/**
 * @file RegionPersistence.h
 * @brief 开放世界统一区域状态持久化（体素/流式实体/地形增量、CRC32 校验、原子替换崩溃恢复与 Schema 迁移）
 */

#include "vipterra/core/JobSystem.h"
#include "vipterra/world/WorldStreamer.h"

#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

enum class RegionRecordKind : std::uint8_t {
    VoxelChunk   = 1,
    CellEntities = 2,
    TerrainDelta = 3
};

struct RegionRecord {
    RegionRecordKind kind = RegionRecordKind::CellEntities;
    std::int32_t localX = 0;
    std::int32_t localZ = 0;
    std::uint32_t schemaVersion = 1u;
    std::vector<std::uint8_t> payload;
};

struct RegionInspectSummary {
    bool valid = false;
    std::int32_t regionX = 0;
    std::int32_t regionZ = 0;
    std::uint32_t recordCount = 0;
    std::uint32_t voxelRecords = 0;
    std::uint32_t entityRecords = 0;
    std::uint32_t terrainRecords = 0;
    std::vector<std::uint32_t> schemaVersions;
};

using RegionMigrationFn = std::function<bool(std::vector<std::uint8_t>& ioPayload)>;

class RegionArchive {
public:
    static constexpr int kRegionCellsPerAxis = 8;
    ~RegionArchive();

    /// 打开目录并执行崩溃恢复（有效 .tmp 自动提升覆盖，截断/损坏 .tmp 安全剔除）
    bool OpenAndRecoverDirectory(const std::string& dirPath);

    void PutRecord(RegionRecordKind kind, int worldCellX, int worldCellZ, std::uint32_t schemaVersion, std::vector<std::uint8_t> payload);
    bool GetRecord(RegionRecordKind kind, int worldCellX, int worldCellZ, RegionRecord& outRecord) const;

    bool FlushRegion(int rx, int rz);
    void FlushAll();
    void FlushAsync(JobSystem& js = JobSystem::Instance());
    void WaitAsyncFlushes();

    std::size_t GetRecoveredTmpCount() const noexcept { return m_recoveredTmpCount; }
    std::size_t GetDiscardedCorruptTmpCount() const noexcept { return m_discardedTmpCount; }
    std::string GetRegionFilePath(int rx, int rz) const;

    void RegisterMigration(RegionRecordKind kind, std::uint32_t fromVer, std::uint32_t toVer, RegionMigrationFn fn);
    bool MigrateRegionFile(const std::string& filePath, std::uint32_t targetVersion);

    static bool InspectRegionFile(const std::string& filePath, RegionInspectSummary& outSummary);
    static bool LoadRegionFileRaw(
        const std::string& filePath,
        std::int32_t& outRx,
        std::int32_t& outRz,
        std::vector<RegionRecord>& outRecords
    );
    static bool WriteRegionFileAtomic(
        const std::string& filePath,
        std::int32_t rx,
        std::int32_t rz,
        const std::vector<RegionRecord>& records
    );

private:
    static std::uint64_t PackRegionKey(int rx, int rz) noexcept;
    static std::uint64_t PackRecordKey(RegionRecordKind kind, int lx, int lz) noexcept;
    static void WorldToRegionLocal(int worldCellX, int worldCellZ, int& outRx, int& outRz, int& outLx, int& outLz) noexcept;

    struct RegionBucket {
        int rx = 0;
        int rz = 0;
        bool loadedFromDisk = false;
        bool dirty = false;
        std::uint64_t dirtySeq = 0;
        std::uint64_t flushedSeq = 0;
        std::unordered_map<std::uint64_t, RegionRecord> records;
    };

    struct RegionWriteGate {
        std::mutex writeMutex;
        std::uint64_t latestScheduledSeq = 0;
        std::uint64_t persistedSeq = 0;
    };

    RegionBucket& GetOrLoadBucketLocked(int rx, int rz);
    std::shared_ptr<RegionWriteGate> GetWriteGateLocked(std::uint64_t rKey);

    std::string m_dirPath;
    mutable std::mutex m_mutex;
    std::unordered_map<std::uint64_t, RegionBucket> m_regions;
    std::unordered_map<std::uint64_t, std::shared_ptr<RegionWriteGate>> m_writeGates;
    std::unordered_map<std::uint64_t, RegionMigrationFn> m_migrations;
    std::vector<std::future<void>> m_asyncFlushes;
    std::size_t m_recoveredTmpCount = 0;
    std::size_t m_discardedTmpCount = 0;
};

/// 将 RegionArchive 适配为 WorldStreamer 的 ICellStateStore 持久化后端
class RegionCellStateStore final : public ICellStateStore {
public:
    explicit RegionCellStateStore(std::shared_ptr<RegionArchive> archive, std::uint32_t schemaVersion = 1u)
        : m_archive(std::move(archive)), m_schemaVersion(schemaVersion) {}

    bool SaveCellState(int cx, int cz, const std::vector<std::uint8_t>& data) override {
        if (!m_archive) return false;
        m_archive->PutRecord(RegionRecordKind::CellEntities, cx, cz, m_schemaVersion, data);
        return true;
    }

    bool LoadCellState(int cx, int cz, std::vector<std::uint8_t>& outData) override {
        if (!m_archive) return false;
        RegionRecord rec;
        if (!m_archive->GetRecord(RegionRecordKind::CellEntities, cx, cz, rec)) return false;
        outData = std::move(rec.payload);
        return true;
    }

    void Flush() override {
        if (m_archive) m_archive->FlushAll();
    }

private:
    std::shared_ptr<RegionArchive> m_archive;
    std::uint32_t m_schemaVersion = 1u;
};

} // namespace vipterra
