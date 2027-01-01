/**
 * @file RegionPersistence.cpp
 * @brief 开放世界统一区域状态持久化（原子替换、崩溃恢复、CRC32 校验与 Schema 迁移）实现
 */

#include "vipterra/core/RegionPersistence.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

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
    static std::array<std::mutex, 16> s_replaceMutexes;
    const std::size_t stripe = std::hash<std::string>{}(fs::u8path(dstPath).u8string()) % s_replaceMutexes.size();
    std::lock_guard<std::mutex> replaceLock(s_replaceMutexes[stripe]);

#ifdef _WIN32
    const std::wstring wTmp = fs::u8path(tmpPath).wstring();
    const std::wstring wDst = fs::u8path(dstPath).wstring();
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (MoveFileExW(wTmp.c_str(), wDst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
#else
    std::error_code ec;
    fs::rename(fs::u8path(tmpPath), fs::u8path(dstPath), ec);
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
    return (fs::u8path(m_dirPath) / ("r." + std::to_string(rx) + "." + std::to_string(rz) + ".vreg")).u8string();
}

bool RegionArchive::LoadRegionFileRaw(
    const std::string& filePath,
    std::int32_t& outRx,
    std::int32_t& outRz,
    std::vector<RegionRecord>& outRecords
) {
    outRecords.clear();
    std::error_code ec;
    const fs::path p = fs::u8path(filePath);
    const std::uintmax_t fileSize = fs::file_size(p, ec);
    if (ec || fileSize < sizeof(VregFileHeader)) return false;

    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;

    VregFileHeader hdr;
    ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!ifs.good() || hdr.magic != kVregMagic || hdr.fileVersion != kVregFileVersion || hdr.recordCount > 65536u) {
        return false;
    }
    const std::uintmax_t minRecordHeaderBytes = sizeof(VregRecordHeader);
    if (static_cast<std::uintmax_t>(hdr.recordCount) > (fileSize - sizeof(VregFileHeader)) / minRecordHeaderBytes) {
        return false;
    }
    outRx = hdr.rx;
    outRz = hdr.rz;
    outRecords.reserve(hdr.recordCount);

    std::uintmax_t pos = sizeof(VregFileHeader);
    for (std::uint32_t i = 0; i < hdr.recordCount; ++i) {
        VregRecordHeader rh;
        ifs.read(reinterpret_cast<char*>(&rh), sizeof(rh));
        if (!ifs.good() || pos + sizeof(VregRecordHeader) > fileSize) {
            outRecords.clear();
            return false;
        }
        pos += sizeof(VregRecordHeader);
        if (rh.kind < static_cast<std::uint8_t>(RegionRecordKind::VoxelChunk) ||
            rh.kind > static_cast<std::uint8_t>(RegionRecordKind::TerrainDelta)) {
            outRecords.clear();
            return false;
        }
        if (rh.localX < 0 || rh.localX >= kRegionCellsPerAxis ||
            rh.localZ < 0 || rh.localZ >= kRegionCellsPerAxis) {
            outRecords.clear();
            return false;
        }
        if (rh.payloadSize > 32u * 1024u * 1024u ||
            static_cast<std::uintmax_t>(rh.payloadSize) > (fileSize - pos)) {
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
            if (ifs.gcount() != static_cast<std::streamsize>(rh.payloadSize) || ifs.bad()) {
                outRecords.clear();
                return false;
            }
            pos += rh.payloadSize;
        }
        const std::uint32_t crc = ComputeCrc32(rec.payload.data(), rec.payload.size());
        if (crc != rh.crc32) {
            outRecords.clear();
            return false;
        }
        outRecords.push_back(std::move(rec));
    }
    return pos == fileSize;
}

bool RegionArchive::WriteRegionFileAtomic(
    const std::string& filePath,
    std::int32_t rx,
    std::int32_t rz,
    const std::vector<RegionRecord>& records
) {
    if (records.size() > 65536u) return false;
    for (const auto& rec : records) {
        if (rec.payload.size() > 32u * 1024u * 1024u) return false;
    }
    const fs::path dstPath = fs::u8path(filePath);
    std::error_code ec;
    if (dstPath.has_parent_path()) {
        fs::create_directories(dstPath.parent_path(), ec);
    }
    static std::atomic<std::uint64_t> s_tmpSeq{1};
    const std::uint64_t seq = s_tmpSeq.fetch_add(1, std::memory_order_relaxed);
    const std::string tmpPath = filePath + "." + std::to_string(seq) + ".tmp";
    const fs::path tmpFsPath = fs::u8path(tmpPath);
    {
        std::ofstream ofs(tmpFsPath, std::ios::binary | std::ios::trunc);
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
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmpFsPath, ec);
            return false;
        }
    }
    if (!AtomicReplaceFile(tmpPath, filePath)) {
        fs::remove(tmpFsPath, ec);
        return false;
    }
    return true;
}

RegionArchive::~RegionArchive() {
    try {
        WaitAsyncFlushes();
    } catch (...) {
    }
}

bool RegionArchive::OpenAndRecoverDirectory(const std::string& dirPath) {
    WaitAsyncFlushes();
    std::lock_guard<std::mutex> lock(m_mutex);
    m_dirPath = dirPath;
    m_regions.clear();
    m_recoveredTmpCount = 0;
    m_discardedTmpCount = 0;

    std::error_code ec;
    const fs::path dirFsPath = fs::u8path(dirPath);
    fs::create_directories(dirFsPath, ec);
    if (ec) return false;

    struct TmpCandidate {
        std::int64_t mtimeNs = 0;
        std::uint64_t seq = 0;
        fs::path path;
        std::string tmpUtf8;
        std::string mainUtf8;
    };
    std::vector<TmpCandidate> candidates;

    fs::directory_iterator dirIt(dirFsPath, ec);
    if (ec) return false;
    for (const auto& entry : dirIt) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) continue;
        const std::string fname = entry.path().filename().u8string();
        const std::size_t vregPos = fname.rfind(".vreg.");
        if (vregPos == std::string::npos || fname.size() < 4 || fname.compare(fname.size() - 4, 4, ".tmp") != 0) {
            continue;
        }
        const std::string suffix = fname.substr(vregPos + 6);
        std::uint64_t seq = 0;
        bool isRegionTmp = false;
        if (suffix == "tmp") {
            isRegionTmp = true;
            seq = 0;
        } else if (suffix.size() > 4 && suffix.compare(suffix.size() - 4, 4, ".tmp") == 0) {
            const std::string digits = suffix.substr(0, suffix.size() - 4);
            if (std::all_of(digits.begin(), digits.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
                isRegionTmp = true;
                try {
                    seq = std::stoull(digits);
                } catch (...) {
                    seq = 0;
                }
            }
        }
        if (isRegionTmp) {
            const std::string fullTmp = entry.path().u8string();
            const std::string fullMain = (entry.path().parent_path() / fname.substr(0, vregPos + 5)).u8string();
            const auto ftime = fs::last_write_time(entry.path(), entryEc);
            const std::int64_t mtimeNs = entryEc ? 0 : static_cast<std::int64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count());
            candidates.push_back({mtimeNs, seq, entry.path(), fullTmp, fullMain});
        }
    }

    std::sort(candidates.begin(), candidates.end(), [](const TmpCandidate& a, const TmpCandidate& b) {
        if (a.mtimeNs != b.mtimeNs) return a.mtimeNs < b.mtimeNs;
        if (a.seq != b.seq) return a.seq < b.seq;
        return a.tmpUtf8 < b.tmpUtf8;
    });

    for (const auto& cand : candidates) {
        std::int32_t rx = 0, rz = 0;
        std::vector<RegionRecord> recs;
        if (LoadRegionFileRaw(cand.tmpUtf8, rx, rz, recs)) {
            if (AtomicReplaceFile(cand.tmpUtf8, cand.mainUtf8)) {
                ++m_recoveredTmpCount;
            } else {
                fs::remove(cand.path, ec);
            }
        } else {
            fs::remove(cand.path, ec);
            ++m_discardedTmpCount;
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

std::shared_ptr<RegionArchive::RegionWriteGate> RegionArchive::GetWriteGateLocked(std::uint64_t rKey) {
    auto& gate = m_writeGates[rKey];
    if (!gate) gate = std::make_shared<RegionWriteGate>();
    return gate;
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
    ++bucket.dirtySeq;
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
    const std::uint64_t rKey = PackRegionKey(rx, rz);
    std::vector<RegionRecord> snapshot;
    std::string path;
    std::uint64_t targetSeq = 0;
    std::shared_ptr<RegionWriteGate> gate;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_regions.find(rKey);
        if (it == m_regions.end() || !it->second.dirty) return true;
        snapshot.reserve(it->second.records.size());
        for (const auto& [_, rec] : it->second.records) {
            snapshot.push_back(rec);
        }
        targetSeq = it->second.dirtySeq;
        path = GetRegionFilePath(rx, rz);
        gate = GetWriteGateLocked(rKey);
        gate->latestScheduledSeq = std::max(gate->latestScheduledSeq, targetSeq);
    }

    bool wroteOk = false;
    {
        std::lock_guard<std::mutex> writeLock(gate->writeMutex);
        if (targetSeq <= gate->persistedSeq) {
            wroteOk = true;
        } else {
            wroteOk = WriteRegionFileAtomic(path, rx, rz, snapshot);
            if (wroteOk) {
                gate->persistedSeq = targetSeq;
            }
        }
    }

    if (wroteOk) {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_regions.find(rKey);
        if (it != m_regions.end()) {
            it->second.flushedSeq = std::max(it->second.flushedSeq, targetSeq);
            if (it->second.dirtySeq <= it->second.flushedSeq) {
                it->second.dirty = false;
            }
        }
    }
    return wroteOk;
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
        std::uint64_t rKey = 0;
        std::uint64_t seq = 0;
        int rx = 0;
        int rz = 0;
        std::string path;
        std::vector<RegionRecord> records;
        std::shared_ptr<RegionWriteGate> gate;
    };
    std::vector<FlushJob> jobs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& [rKey, b] : m_regions) {
            if (!b.dirty) continue;
            FlushJob job;
            job.rKey = rKey;
            job.seq = b.dirtySeq;
            job.rx = b.rx;
            job.rz = b.rz;
            job.path = GetRegionFilePath(b.rx, b.rz);
            job.records.reserve(b.records.size());
            for (const auto& [__, rec] : b.records) {
                job.records.push_back(rec);
            }
            job.gate = GetWriteGateLocked(rKey);
            job.gate->latestScheduledSeq = std::max(job.gate->latestScheduledSeq, job.seq);
            jobs.push_back(std::move(job));
        }
    }
    std::vector<std::future<void>> newFlushes;
    newFlushes.reserve(jobs.size());
    for (auto& job : jobs) {
        newFlushes.push_back(js.Submit([this, j = std::move(job)]() {
            bool wroteOk = false;
            {
                std::lock_guard<std::mutex> writeLock(j.gate->writeMutex);
                if (j.seq <= j.gate->persistedSeq || j.seq < j.gate->latestScheduledSeq) {
                    return; // 已被更新的快照取代
                }
                wroteOk = WriteRegionFileAtomic(j.path, j.rx, j.rz, j.records);
                if (wroteOk) {
                    j.gate->persistedSeq = j.seq;
                }
            }
            if (wroteOk) {
                std::lock_guard<std::mutex> lock(m_mutex);
                auto it = m_regions.find(j.rKey);
                if (it != m_regions.end()) {
                    it->second.flushedSeq = std::max(it->second.flushedSeq, j.seq);
                    if (it->second.dirtySeq <= it->second.flushedSeq) {
                        it->second.dirty = false;
                    }
                }
            }
        }, JobPriority::Low));
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_asyncFlushes.erase(
            std::remove_if(m_asyncFlushes.begin(), m_asyncFlushes.end(),
                [](const std::future<void>& f) {
                    return !f.valid() || f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                }),
            m_asyncFlushes.end()
        );
        for (auto& f : newFlushes) {
            m_asyncFlushes.push_back(std::move(f));
        }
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

bool RegionArchive::MigrateRegionFile(const std::string& filePath, std::uint32_t targetVersion) {
    WaitAsyncFlushes();
    std::int32_t rx = 0, rz = 0;
    std::vector<RegionRecord> recs;
    if (!LoadRegionFileRaw(filePath, rx, rz, recs)) return false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& rec : recs) {
            while (rec.schemaVersion < targetVersion) {
                std::uint32_t bestTo = 0;
                RegionMigrationFn bestFn;
                for (std::uint32_t candTo = targetVersion; candTo > rec.schemaVersion; --candTo) {
                    auto it = m_migrations.find(PackMigrationKey(rec.kind, rec.schemaVersion, candTo));
                    if (it != m_migrations.end() && it->second) {
                        bestTo = candTo;
                        bestFn = it->second;
                        break;
                    }
                }
                if (!bestFn) break; // 该记录类型未注册后续迁移规则，保留其当前 schemaVersion
                if (!bestFn(rec.payload)) return false;
                rec.schemaVersion = bestTo;
            }
        }
        m_regions.erase(PackRegionKey(rx, rz));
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
