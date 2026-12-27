/**
 * @file RegionPersistence.cpp
 * @brief 开放世界统一区域状态持久化（原子替换、崩溃恢复、CRC32 校验与 Schema 迁移）实现
 */

#include "vipterra/core/RegionPersistence.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace vipterra {
namespace {

namespace fs = std::filesystem;

constexpr std::uint32_t kVregMagic = 0x47455256u; // 'VREG'
constexpr std::uint32_t kVregFileVersion = 1u;

std::uint32_t ComputeCrc32(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            const std::uint32_t mask = static_cast<std::uint32_t>(-(static_cast<std::int32_t>(crc & 1u)));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

#pragma pack(push, 1)
struct VregFileHeader {
    std::uint32_t magic = kVregMagic;
    std::uint32_t fileVersion = kVregFileVersion;
    std::int32_t rx = 0;
    std::int32_t rz = 0;
    std::uint32_t recordCount = 0;
};

struct VregRecordHeader {
    std::uint8_t kind = 0;
    std::uint8_t reserved[3]{};
    std::int32_t localX = 0;
    std::int32_t localZ = 0;
    std::uint32_t schemaVersion = 1u;
    std::uint32_t payloadSize = 0;
    std::uint32_t crc32 = 0;
};
#pragma pack(pop)

bool AtomicReplaceFile(const std::string& tmpPath, const std::string& dstPath) {
#ifdef _WIN32
    const std::wstring wTmp = fs::path(tmpPath).wstring();
    const std::wstring wDst = fs::path(dstPath).wstring();
    return MoveFileExW(wTmp.c_str(), wDst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::error_code ec;
    fs::rename(tmpPath, dstPath, ec);
    return !ec;
#endif
}

std::uint64_t PackMigrationKey(RegionRecordKind kind, std::uint32_t fromVer, std::uint32_t toVer) noexcept {
    return (static_cast<std::uint64_t>(kind) << 48) |
           ((static_cast<std::uint64_t>(fromVer) & 0xFFFFFFULL) << 24) |
           (static_cast<std::uint64_t>(toVer) & 0xFFFFFFULL);
}

} // namespace

std::uint64_t RegionArchive::PackRegionKey(int rx, int rz) noexcept {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(rx)) << 32) |
           static_cast<std::uint32_t>(rz);
}

std::uint64_t RegionArchive::PackRecordKey(RegionRecordKind kind, int lx, int lz) noexcept {
    const std::uint64_t k = static_cast<std::uint8_t>(kind);
    const std::uint64_t ux = static_cast<std::uint32_t>(lx) & 0xFFFFFFu;
    const std::uint64_t uz = static_cast<std::uint32_t>(lz) & 0xFFFFFFu;
    return (k << 48) | (ux << 24) | uz;
}

void RegionArchive::WorldToRegionLocal(
    int worldCellX,
    int worldCellZ,
    int& outRx,
    int& outRz,
    int& outLx,
    int& outLz
) noexcept {
    auto floorDiv = [](int a, int b, int& q, int& r) {
        q = a / b;
        r = a % b;
        if (r < 0) {
            r += b;
            --q;
        }
    };
    floorDiv(worldCellX, kRegionCellsPerAxis, outRx, outLx);
    floorDiv(worldCellZ, kRegionCellsPerAxis, outRz, outLz);
}

std::string RegionArchive::GetRegionFilePath(int rx, int rz) const {
    return (fs::path(m_dirPath) / ("r." + std::to_string(rx) + "." + std::to_string(rz) + ".vreg")).string();
}

bool RegionArchive::LoadRegionFileRaw(
    const std::string& filePath,
    std::int32_t& outRx,
    std::int32_t& outRz,
    std::vector<RegionRecord>& outRecords
) {
    outRecords.clear();
    std::error_code ec;
    const std::uintmax_t fileSize = fs::file_size(filePath, ec);
    if (ec || fileSize < sizeof(VregFileHeader)) return false;

    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs.is_open()) return false;

    VregFileHeader hdr;
    ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!ifs.good() || hdr.magic != kVregMagic || hdr.fileVersion != kVregFileVersion || hdr.recordCount > 65536u) {
        return false;
    }
    outRx = hdr.rx;
    outRz = hdr.rz;
    outRecords.reserve(hdr.recordCount);

    for (std::uint32_t i = 0; i < hdr.recordCount; ++i) {
        VregRecordHeader rh;
        ifs.read(reinterpret_cast<char*>(&rh), sizeof(rh));
        if (!ifs.good() || rh.payloadSize > 32u * 1024u * 1024u) {
            outRecords.clear();
            return false;
        }
        RegionRecord rec;
        rec.kind = static_cast<RegionRecordKind>(rh.kind);
        rec.localX = rh.localX;
        rec.localZ = rh.localZ;
        rec.schemaVersion = rh.schemaVersion;
        rec.payload.resize(rh.payloadSize);
        if (rh.payloadSize > 0) {
            ifs.read(reinterpret_cast<char*>(rec.payload.data()), static_cast<std::streamsize>(rh.payloadSize));
            if (!ifs.good()) {
                outRecords.clear();
                return false;
            }
        }
        const std::uint32_t crc = ComputeCrc32(rec.payload.data(), rec.payload.size());
        if (crc != rh.crc32) {
            outRecords.clear();
            return false;
        }
        outRecords.push_back(std::move(rec));
    }
    return static_cast<std::uintmax_t>(ifs.tellg()) == fileSize;
}

bool RegionArchive::WriteRegionFileAtomic(
    const std::string& filePath,
    std::int32_t rx,
    std::int32_t rz,
    const std::vector<RegionRecord>& records
) {
    const fs::path dstPath(filePath);
    std::error_code ec;
    if (dstPath.has_parent_path()) {
        fs::create_directories(dstPath.parent_path(), ec);
    }
    const std::string tmpPath = filePath + ".tmp";
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;

        VregFileHeader hdr;
        hdr.rx = rx;
        hdr.rz = rz;
        hdr.recordCount = static_cast<std::uint32_t>(records.size());
        ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));

        for (const auto& rec : records) {
            VregRecordHeader rh;
            rh.kind = static_cast<std::uint8_t>(rec.kind);
            rh.localX = rec.localX;
            rh.localZ = rec.localZ;
            rh.schemaVersion = rec.schemaVersion;
            rh.payloadSize = static_cast<std::uint32_t>(rec.payload.size());
            rh.crc32 = ComputeCrc32(rec.payload.data(), rec.payload.size());
            ofs.write(reinterpret_cast<const char*>(&rh), sizeof(rh));
            if (!rec.payload.empty()) {
                ofs.write(reinterpret_cast<const char*>(rec.payload.data()), static_cast<std::streamsize>(rec.payload.size()));
            }
        }
        ofs.flush();
        if (!ofs.good()) return false;
    }
    return AtomicReplaceFile(tmpPath, filePath);
}

bool RegionArchive::OpenAndRecoverDirectory(const std::string& dirPath) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_dirPath = dirPath;
    m_regions.clear();
    m_recoveredTmpCount = 0;
    m_discardedTmpCount = 0;

    std::error_code ec;
    fs::create_directories(dirPath, ec);
    if (ec) return false;

    for (const auto& entry : fs::directory_iterator(dirPath, ec)) {
        if (!entry.is_regular_file()) continue;
        const std::string p = entry.path().string();
        if (p.size() > 9 && p.compare(p.size() - 9, 9, ".vreg.tmp") == 0) {
            const std::string mainPath = p.substr(0, p.size() - 4);
            std::int32_t rx = 0, rz = 0;
            std::vector<RegionRecord> recs;
            if (LoadRegionFileRaw(p, rx, rz, recs)) {
                if (AtomicReplaceFile(p, mainPath)) {
                    ++m_recoveredTmpCount;
                }
            } else {
                fs::remove(entry.path(), ec);
                ++m_discardedTmpCount;
            }
        }
    }
    return true;
}

RegionArchive::RegionBucket& RegionArchive::GetOrLoadBucketLocked(int rx, int rz) {
    const std::uint64_t rKey = PackRegionKey(rx, rz);
    auto& bucket = m_regions[rKey];
    if (!bucket.loadedFromDisk) {
        bucket.rx = rx;
        bucket.rz = rz;
        bucket.loadedFromDisk = true;
        if (!m_dirPath.empty()) {
            const std::string path = GetRegionFilePath(rx, rz);
            std::int32_t fRx = 0, fRz = 0;
            std::vector<RegionRecord> recs;
            if (LoadRegionFileRaw(path, fRx, fRz, recs)) {
                for (auto& rec : recs) {
                    bucket.records[PackRecordKey(rec.kind, rec.localX, rec.localZ)] = std::move(rec);
                }
            }
        }
    }
    return bucket;
}

void RegionArchive::PutRecord(
    RegionRecordKind kind,
    int worldCellX,
    int worldCellZ,
    std::uint32_t schemaVersion,
    std::vector<std::uint8_t> payload
) {
    int rx = 0, rz = 0, lx = 0, lz = 0;
    WorldToRegionLocal(worldCellX, worldCellZ, rx, rz, lx, lz);

    std::lock_guard<std::mutex> lock(m_mutex);
    RegionBucket& bucket = GetOrLoadBucketLocked(rx, rz);
    RegionRecord rec;
    rec.kind = kind;
    rec.localX = lx;
    rec.localZ = lz;
    rec.schemaVersion = schemaVersion;
    rec.payload = std::move(payload);
    bucket.records[PackRecordKey(kind, lx, lz)] = std::move(rec);
    bucket.dirty = true;
}

bool RegionArchive::GetRecord(RegionRecordKind kind, int worldCellX, int worldCellZ, RegionRecord& outRecord) const {
    int rx = 0, rz = 0, lx = 0, lz = 0;
    WorldToRegionLocal(worldCellX, worldCellZ, rx, rz, lx, lz);

    std::lock_guard<std::mutex> lock(m_mutex);
    RegionBucket& bucket = const_cast<RegionArchive*>(this)->GetOrLoadBucketLocked(rx, rz);
    auto it = bucket.records.find(PackRecordKey(kind, lx, lz));
    if (it == bucket.records.end()) return false;
    outRecord = it->second;
    return true;
}

bool RegionArchive::FlushRegion(int rx, int rz) {
    std::vector<RegionRecord> snapshot;
    std::string path;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_regions.find(PackRegionKey(rx, rz));
        if (it == m_regions.end() || !it->second.dirty) return true;
        snapshot.reserve(it->second.records.size());
        for (const auto& [_, rec] : it->second.records) {
            snapshot.push_back(rec);
        }
        it->second.dirty = false;
        path = GetRegionFilePath(rx, rz);
    }
    return WriteRegionFileAtomic(path, rx, rz, snapshot);
}

void RegionArchive::FlushAll() {
    std::vector<std::pair<int, int>> dirtyList;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [_, b] : m_regions) {
            if (b.dirty) dirtyList.emplace_back(b.rx, b.rz);
        }
    }
    for (const auto& [rx, rz] : dirtyList) {
        (void)FlushRegion(rx, rz);
    }
}

void RegionArchive::FlushAsync(JobSystem& js) {
    struct FlushJob {
        int rx = 0;
        int rz = 0;
        std::string path;
        std::vector<RegionRecord> records;
    };
    std::vector<FlushJob> jobs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& [_, b] : m_regions) {
            if (!b.dirty) continue;
            FlushJob job;
            job.rx = b.rx;
            job.rz = b.rz;
            job.path = GetRegionFilePath(b.rx, b.rz);
            job.records.reserve(b.records.size());
            for (const auto& [__, rec] : b.records) {
                job.records.push_back(rec);
            }
            b.dirty = false;
            jobs.push_back(std::move(job));
        }
    }
    for (auto& job : jobs) {
        m_asyncFlushes.push_back(js.Submit([j = std::move(job)]() {
            (void)WriteRegionFileAtomic(j.path, j.rx, j.rz, j.records);
        }, JobPriority::Low));
    }
}

void RegionArchive::WaitAsyncFlushes() {
    std::vector<std::future<void>> futs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        futs.swap(m_asyncFlushes);
    }
    for (auto& f : futs) {
        if (f.valid()) f.get();
    }
}

void RegionArchive::RegisterMigration(RegionRecordKind kind, std::uint32_t fromVer, std::uint32_t toVer, RegionMigrationFn fn) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_migrations[PackMigrationKey(kind, fromVer, toVer)] = std::move(fn);
}

bool RegionArchive::MigrateRegionFile(const std::string& filePath, std::uint32_t targetVersion) const {
    std::int32_t rx = 0, rz = 0;
    std::vector<RegionRecord> recs;
    if (!LoadRegionFileRaw(filePath, rx, rz, recs)) return false;

    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& rec : recs) {
        while (rec.schemaVersion < targetVersion) {
            const std::uint32_t nextVer = rec.schemaVersion + 1u;
            auto it = m_migrations.find(PackMigrationKey(rec.kind, rec.schemaVersion, nextVer));
            if (it != m_migrations.end() && it->second) {
                if (!it->second(rec.payload)) return false;
            }
            rec.schemaVersion = nextVer;
        }
    }
    return WriteRegionFileAtomic(filePath, rx, rz, recs);
}

bool RegionArchive::InspectRegionFile(const std::string& filePath, RegionInspectSummary& outSummary) {
    outSummary = RegionInspectSummary{};
    std::int32_t rx = 0, rz = 0;
    std::vector<RegionRecord> recs;
    if (!LoadRegionFileRaw(filePath, rx, rz, recs)) return false;

    outSummary.valid = true;
    outSummary.regionX = rx;
    outSummary.regionZ = rz;
    outSummary.recordCount = static_cast<std::uint32_t>(recs.size());
    for (const auto& rec : recs) {
        if (rec.kind == RegionRecordKind::VoxelChunk) ++outSummary.voxelRecords;
        else if (rec.kind == RegionRecordKind::CellEntities) ++outSummary.entityRecords;
        else if (rec.kind == RegionRecordKind::TerrainDelta) ++outSummary.terrainRecords;
        if (std::find(outSummary.schemaVersions.begin(), outSummary.schemaVersions.end(), rec.schemaVersion) == outSummary.schemaVersions.end()) {
            outSummary.schemaVersions.push_back(rec.schemaVersion);
        }
    }
    return true;
}

} // namespace vipterra
