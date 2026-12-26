/**
 * @file SaveSystem.cpp
 * @brief 版本化存档槽位（FNV-1a 校验 + Write-Through 原子替换 + 异步存盘 + 体素区域）实现
 */

#include "vipterra/core/SaveSystem.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/JobSystem.h"

#include <cstring>
#include <filesystem>
#include <fstream>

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

constexpr std::uint32_t kSaveMagic = 0x56545356u;   // 'VTSV'
constexpr std::uint32_t kRegionMagic = 0x56545247u; // 'VTRG'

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
    const fs::path tmp = fs::u8path(dst.u8string() + ".tmp");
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

#if defined(_WIN32)
    const std::wstring tmpW = tmp.wstring();
    const std::wstring dstW = dst.wstring();
    if (!MoveFileExW(tmpW.c_str(), dstW.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD errCode = GetLastError();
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

Result SaveSystem::SaveBinaryRaw(const std::string& path, std::uint32_t formatVersion, const void* payloadData, std::size_t payloadSize) {
    const auto* bytePtr = static_cast<const std::uint8_t*>(payloadData);
    const std::uint32_t checksum = (bytePtr && payloadSize > 0) ? ComputeChecksum(bytePtr, payloadSize) : 2166136261u;
    const std::uint32_t pSize32 = static_cast<std::uint32_t>(payloadSize);

    std::uint8_t header[16]{};
    std::memcpy(header + 0, &kSaveMagic, 4);
    std::memcpy(header + 4, &formatVersion, 4);
    std::memcpy(header + 8, &checksum, 4);
    std::memcpy(header + 12, &pSize32, 4);

    return AtomicWritePacket(path, header, payloadData, payloadSize);
}

Result SaveSystem::SaveBinary(const std::string& path, std::uint32_t formatVersion, const std::vector<std::uint8_t>& payload) {
    return SaveBinaryRaw(path, formatVersion, payload.data(), payload.size());
}

std::future<Result> SaveSystem::SaveBinaryAsync(std::string path, std::uint32_t formatVersion, std::vector<std::uint8_t> payload) {
    return JobSystem::Instance().Submit([p = std::move(path), formatVersion, buf = std::move(payload)]() {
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

    if (magic != kSaveMagic) return Result::Fail("存档魔数校验失败");
    if (16u + static_cast<std::size_t>(payloadSize) != fileSize) return Result::Fail("存档负载长度不一致");

    outPayload.resize(payloadSize);
    if (payloadSize > 0) {
        ifs.read(reinterpret_cast<char*>(outPayload.data()), static_cast<std::streamsize>(payloadSize));
        if (!ifs.good() && !ifs.eof()) {
            outPayload.clear();
            return Result::Fail("读取存档负载失败");
        }
    }

    const std::uint32_t actual = ComputeChecksum(outPayload.data(), outPayload.size());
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

    int loaded = 0;
    std::vector<IVec2> loadedCoords;
    loadedCoords.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t len = 0;
        if (!readU32(len) || off + len > payload.size()) return Result::Fail("体素区块负载越界");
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
