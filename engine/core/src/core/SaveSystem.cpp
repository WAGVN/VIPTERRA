/**
 * @file SaveSystem.cpp
 * @brief 版本化存档槽位（FNV-1a 校验 + Write-Through 原子替换 + 异步存盘 + 体素区域）实现
 */

#include "vipterra/core/SaveSystem.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/JobSystem.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace vipterra {
namespace {

constexpr std::uint32_t kSaveMagic = 0x56545356u;   // 'VTSV' (V1: FNV-1a)
constexpr std::uint32_t kSaveMagicV2 = 0x32565456u; // 'VTV2' (V2: IEEE CRC32)
constexpr std::uint32_t kRegionMagic = 0x56545247u; // 'VTRG'

struct MigrationEntry {
    std::uint32_t fromVersion = 0;
    std::uint32_t toVersion = 0;
    SaveSystem::JsonMigrationFn fn;
};

std::mutex& MigrationMutex() {
    static std::mutex m;
    return m;
}

std::unordered_map<std::string, std::vector<MigrationEntry>>& MigrationRegistry() {
    static std::unordered_map<std::string, std::vector<MigrationEntry>> reg = []() {
        std::unordered_map<std::string, std::vector<MigrationEntry>> r;
        r["vipterra.save"].push_back({1u, 2u, [](nlohmann::json& j) {
            if (!j.is_object()) return false;
            j["schemaVersion"] = 2u;
            if (!j.contains("metadata") || !j["metadata"].is_object()) {
                j["metadata"] = nlohmann::json::object();
            }
            return true;
        }});
        return r;
    }();
    return reg;
}

std::string ResolveSaveWritePath(const std::string& path) {
    return FileSystem::ResolveWritePath(path);
}

Result AtomicWritePacket(const std::string& path, const std::uint8_t header16[16], const void* payloadData, std::size_t payloadSize) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dst = fs::u8path(ResolveSaveWritePath(path));
    if (!dst.parent_path().empty()) {
        fs::create_directories(dst.parent_path(), ec);
    }
    static std::atomic<std::uint64_t> s_tmpSeq{1};
    const std::uint64_t seq = s_tmpSeq.fetch_add(1, std::memory_order_relaxed);
    const fs::path tmp = fs::u8path(dst.u8string() + "." + std::to_string(seq) + ".tmp");
    {
        std::ofstream ofs(tmp, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return Result::Fail("写入临时存档文件失败: " + tmp.u8string());
        }
        ofs.write(reinterpret_cast<const char*>(header16), 16);
        if (payloadData && payloadSize > 0) {
            ofs.write(static_cast<const char*>(payloadData), static_cast<std::streamsize>(payloadSize));
        }
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmp, ec);
            return Result::Fail("写入临时存档流失败: " + tmp.u8string());
        }
    }

    static std::array<std::mutex, 16> s_replaceMutexes;
    const std::size_t stripe = std::hash<std::string>{}(dst.u8string()) % s_replaceMutexes.size();
    std::lock_guard<std::mutex> replaceLock(s_replaceMutexes[stripe]);

#if defined(_WIN32)
    const std::wstring tmpW = tmp.wstring();
    const std::wstring dstW = dst.wstring();
    DWORD errCode = 0;
    bool moved = false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (MoveFileExW(tmpW.c_str(), dstW.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            moved = true;
            break;
        }
        errCode = GetLastError();
        if (errCode != ERROR_ACCESS_DENIED && errCode != ERROR_SHARING_VIOLATION) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!moved) {
        fs::remove(tmp, ec);
        return Result::Fail("MoveFileExW 原子替换存档失败，错误码=" + std::to_string(errCode));
    }
#else
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return Result::Fail("原子替换存档文件失败: " + ec.message());
    }
#endif
    return Result::Ok();
}

} // namespace

std::uint32_t SaveSystem::ComputeChecksum(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint32_t hash = 2166136261u;
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= static_cast<std::uint32_t>(data[i]);
        hash *= 16777619u;
    }
    return hash;
}

std::uint32_t SaveSystem::ComputeCrc32(const std::uint8_t* data, std::size_t size) noexcept {
    static const std::array<std::uint32_t, 256> kTable = []() {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        crc = kTable[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

Result SaveSystem::SaveBinaryRaw(const std::string& path, std::uint32_t formatVersion, const void* payloadData, std::size_t payloadSize) {
    if (!payloadData && payloadSize > 0) {
        return Result::Fail("存档负载指针为空但长度非零");
    }
    if (payloadSize > kMaxBinaryPayloadBytes) {
        return Result::Fail("存档负载超出 64MB 上限");
    }
    const auto* bytePtr = static_cast<const std::uint8_t*>(payloadData);
    const std::uint32_t checksum = (bytePtr && payloadSize > 0) ? ComputeCrc32(bytePtr, payloadSize) : ComputeCrc32(nullptr, 0);
    const std::uint32_t pSize32 = static_cast<std::uint32_t>(payloadSize);

    std::uint8_t header[16]{};
    std::memcpy(header + 0, &kSaveMagicV2, 4);
    std::memcpy(header + 4, &formatVersion, 4);
    std::memcpy(header + 8, &checksum, 4);
    std::memcpy(header + 12, &pSize32, 4);

    return AtomicWritePacket(path, header, payloadData, payloadSize);
}

Result SaveSystem::SaveBinary(const std::string& path, std::uint32_t formatVersion, const std::vector<std::uint8_t>& payload) {
    return SaveBinaryRaw(path, formatVersion, payload.data(), payload.size());
}

std::future<Result> SaveSystem::SaveBinaryAsync(std::string path, std::uint32_t formatVersion, std::vector<std::uint8_t> payload) {
    struct AsyncPathQueueState {
        std::mutex mapMutex;
        struct PathSlot {
            // 写者（调用线程）递增 latestSeq，读者（JobSystem 工作线程）读取并比较，
            // 必须使用原子变量避免 TSan 判定的跨线程数据竞争。
            std::atomic<std::uint64_t> latestSeq{0};
            std::mutex writeMutex;
        };
        std::unordered_map<std::string, std::shared_ptr<PathSlot>> slots;
    };
    static AsyncPathQueueState s_asyncState;

    const std::string resolvedKey = FileSystem::NormalizePath(ResolveSaveWritePath(path));
    std::shared_ptr<AsyncPathQueueState::PathSlot> slot;
    std::uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(s_asyncState.mapMutex);
        auto& ptr = s_asyncState.slots[resolvedKey];
        if (!ptr) ptr = std::make_shared<AsyncPathQueueState::PathSlot>();
        slot = ptr;
        seq = slot->latestSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    return JobSystem::Instance().Submit([p = std::move(path), formatVersion, buf = std::move(payload), slot, seq]() {
        std::lock_guard<std::mutex> wLock(slot->writeMutex);
        if (seq < slot->latestSeq.load(std::memory_order_relaxed)) {
            return Result::Ok(); // 已被更新的存盘请求取代，跳过旧快照避免乱序覆盖
        }
        return SaveBinaryRaw(p, formatVersion, buf.data(), buf.size());
    });
}

Result SaveSystem::LoadBinary(const std::string& path, std::uint32_t& outVersion, std::vector<std::uint8_t>& outPayload) {
    namespace fs = std::filesystem;
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    std::ifstream ifs(fs::u8path(resolved), std::ios::in | std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return Result::Fail("读取存档文件失败: " + path);
    }

    const auto endPos = ifs.tellg();
    if (endPos < 16) {
        return Result::Fail("存档头损坏或长度不足");
    }
    const std::size_t fileSize = static_cast<std::size_t>(endPos);
    ifs.seekg(0, std::ios::beg);

    std::uint8_t header[16]{};
    ifs.read(reinterpret_cast<char*>(header), 16);
    if (!ifs.good()) return Result::Fail("读取存档头失败");

    std::uint32_t magic = 0, ver = 0, checksum = 0, payloadSize = 0;
    std::memcpy(&magic, header + 0, 4);
    std::memcpy(&ver, header + 4, 4);
    std::memcpy(&checksum, header + 8, 4);
    std::memcpy(&payloadSize, header + 12, 4);

    if (magic != kSaveMagic && magic != kSaveMagicV2) return Result::Fail("存档魔数校验失败");
    if (static_cast<std::size_t>(payloadSize) > kMaxBinaryPayloadBytes) {
        return Result::Fail("存档负载超出 64MB 安全上限");
    }
    if (16u + static_cast<std::size_t>(payloadSize) != fileSize) return Result::Fail("存档负载长度不一致");

    outPayload.resize(payloadSize);
    constexpr std::size_t kChunkBytes = 65536u;
    std::size_t readTotal = 0;
    while (readTotal < payloadSize) {
        const std::size_t step = std::min<std::size_t>(kChunkBytes, payloadSize - readTotal);
        ifs.read(reinterpret_cast<char*>(outPayload.data() + readTotal), static_cast<std::streamsize>(step));
        if (ifs.gcount() != static_cast<std::streamsize>(step) || ifs.bad()) {
            outPayload.clear();
            return Result::Fail("流式读取存档负载失败");
        }
        readTotal += step;
    }

    const std::uint32_t actual = (magic == kSaveMagicV2)
        ? ComputeCrc32(outPayload.data(), outPayload.size())
        : ComputeChecksum(outPayload.data(), outPayload.size());
    if (actual != checksum) {
        outPayload.clear();
        return Result::Fail("存档校验和损坏");
    }

    outVersion = ver;
    return Result::Ok();
}

Result SaveSystem::SaveJson(const std::string& path, std::uint32_t formatVersion, const nlohmann::json& data) {
    const std::string text = data.dump();
    return SaveBinaryRaw(path, formatVersion, text.data(), text.size());
}

Result SaveSystem::LoadJson(const std::string& path, std::uint32_t& outVersion, nlohmann::json& outData) {
    std::vector<std::uint8_t> bytes;
    const Result r = LoadBinary(path, outVersion, bytes);
    if (!r.ok) return r;
    try {
        outData = nlohmann::json::parse(bytes.begin(), bytes.end());
        return Result::Ok();
    } catch (const std::exception& ex) {
        return Result::Fail(std::string("解析存档 JSON 失败: ") + ex.what());
    }
}

void SaveSystem::RegisterMigration(
    const std::string& schemaName,
    std::uint32_t fromVersion,
    std::uint32_t toVersion,
    JsonMigrationFn fn
) {
    if (schemaName.empty() || !fn || toVersion <= fromVersion) return;
    std::lock_guard<std::mutex> lock(MigrationMutex());
    auto& list = MigrationRegistry()[schemaName];
    for (auto& e : list) {
        if (e.fromVersion == fromVersion && e.toVersion == toVersion) {
            e.fn = std::move(fn);
            return;
        }
    }
    list.push_back({fromVersion, toVersion, std::move(fn)});
}

Result SaveSystem::LoadJsonMigrated(
    const std::string& path,
    const std::string& schemaName,
    std::uint32_t targetVersion,
    nlohmann::json& outData,
    std::uint32_t* outSourceVersion
) {
    std::uint32_t ver = 0;
    const Result r = LoadJson(path, ver, outData);
    if (!r.ok) return r;
    if (outSourceVersion) *outSourceVersion = ver;
    if (ver == targetVersion) return Result::Ok();
    if (ver > targetVersion) return Result::Fail("存档版本高于当前支持目标版本");

    std::vector<JsonMigrationFn> chain;
    {
        std::lock_guard<std::mutex> lock(MigrationMutex());
        const auto& reg = MigrationRegistry();
        auto it = reg.find(schemaName);
        if (it == reg.end()) return Result::Fail("未注册 Schema 迁移规则: " + schemaName);

        std::uint32_t curVer = ver;
        while (curVer < targetVersion) {
            const MigrationEntry* best = nullptr;
            for (const auto& m : it->second) {
                if (m.fromVersion == curVer && m.toVersion <= targetVersion) {
                    if (!best || m.toVersion > best->toVersion) best = &m;
                }
            }
            if (!best || !best->fn) {
                return Result::Fail("Schema 迁移路径缺失: " + schemaName);
            }
            chain.push_back(best->fn);
            curVer = best->toVersion;
        }
    }

    nlohmann::json working = outData;
    for (const auto& fn : chain) {
        if (!fn(working)) {
            return Result::Fail("Schema 迁移失败: " + schemaName);
        }
    }
    outData = std::move(working);
    return Result::Ok();
}

Result SaveSystem::SaveVoxelRegion(const VoxelWorld& voxels, const std::vector<IVec2>& chunkCoords, const std::string& path) {
    std::vector<std::uint8_t> payload;
    payload.reserve(chunkCoords.size() * 1024 + 8);
    auto appendU32 = [&](std::uint32_t v) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        payload.insert(payload.end(), p, p + 4);
    };

    std::vector<std::vector<std::uint8_t>> chunksData;
    chunksData.reserve(chunkCoords.size());
    for (const IVec2& cc : chunkCoords) {
        auto bytes = voxels.SerializeChunkRle(cc.x, cc.y);
        if (!bytes.empty()) chunksData.push_back(std::move(bytes));
    }

    appendU32(kRegionMagic);
    appendU32(static_cast<std::uint32_t>(chunksData.size()));
    for (const auto& cb : chunksData) {
        appendU32(static_cast<std::uint32_t>(cb.size()));
        payload.insert(payload.end(), cb.begin(), cb.end());
    }
    return SaveBinaryRaw(path, 1u, payload.data(), payload.size());
}

Result SaveSystem::LoadVoxelRegion(VoxelWorld& voxels, const std::string& path, int* outLoadedChunks) {
    std::uint32_t ver = 0;
    std::vector<std::uint8_t> payload;
    const Result r = LoadBinary(path, ver, payload);
    if (!r.ok) return r;
    if (payload.size() < 8) return Result::Fail("体素区域文件头损坏");

    std::size_t off = 0;
    auto readU32 = [&](std::uint32_t& v) -> bool {
        if (off + 4 > payload.size()) return false;
        std::memcpy(&v, payload.data() + off, 4);
        off += 4;
        return true;
    };

    std::uint32_t magic = 0, count = 0;
    if (!readU32(magic) || !readU32(count) || magic != kRegionMagic) {
        return Result::Fail("无效体素区域魔数");
    }
    if (static_cast<std::size_t>(count) > (payload.size() - off) / 4u) {
        return Result::Fail("体素区域区块计数越界");
    }

    int loaded = 0;
    std::vector<IVec2> loadedCoords;
    loadedCoords.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t len = 0;
        if (!readU32(len) || static_cast<std::size_t>(len) > payload.size() - off) {
            return Result::Fail("体素区块负载越界");
        }
        int cx = 0, cz = 0;
        if (voxels.DeserializeChunkRle(payload.data() + off, len, &cx, &cz, true)) {
            loadedCoords.emplace_back(cx, cz);
            ++loaded;
        }
        off += len;
    }
    if (!loadedCoords.empty()) {
        voxels.RecomputeLightingForBatch(loadedCoords);
    }
    if (outLoadedChunks) *outLoadedChunks = loaded;
    return Result::Ok();
}

} // namespace vipterra
