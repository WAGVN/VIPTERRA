/**
 * @file SaveSystem.cpp
 * @brief 版本化存档槽位（FNV-1a 校验 + 原子写入 + 体素多区块区域打包）实现
 */

#include "vipterra/core/SaveSystem.h"
#include "vipterra/core/FileSystem.h"

#include <cstring>
#include <filesystem>

namespace vipterra {
namespace {

constexpr std::uint32_t kSaveMagic = 0x56545356u;   // 'VTSV'
constexpr std::uint32_t kRegionMagic = 0x56545247u; // 'VTRG'

std::string ResolveSaveWritePath(const std::string& path) {
    const std::string norm = FileSystem::NormalizePath(path);
    constexpr const char* kProjPrefix = "project://";
    if (norm.rfind(kProjPrefix, 0) == 0 && !FileSystem::GetProjectRoot().empty()) {
        const std::string rel = norm.substr(std::char_traits<char>::length(kProjPrefix));
        return (std::filesystem::u8path(FileSystem::GetProjectRoot()) / std::filesystem::u8path(rel)).u8string();
    }
    return FileSystem::ResolveAssetPath(path);
}

Result AtomicWriteBytes(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dst = fs::u8path(ResolveSaveWritePath(path));
    if (!dst.parent_path().empty()) {
        fs::create_directories(dst.parent_path(), ec);
    }
    const fs::path tmp = fs::u8path(dst.u8string() + ".tmp");
    if (!FileSystem::WriteBinaryFile(tmp.u8string(), bytes.data(), bytes.size())) {
        return Result::Fail("写入临时存档文件失败: " + tmp.u8string());
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(dst, ec);
        ec.clear();
        fs::rename(tmp, dst, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return Result::Fail("原子替换存档文件失败: " + ec.message());
        }
    }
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

Result SaveSystem::SaveBinary(const std::string& path, std::uint32_t formatVersion, const std::vector<std::uint8_t>& payload) {
    const std::uint32_t checksum = ComputeChecksum(payload.data(), payload.size());
    const std::uint32_t payloadSize = static_cast<std::uint32_t>(payload.size());
    std::vector<std::uint8_t> buf;
    buf.reserve(16 + payload.size());

    auto appendU32 = [&](std::uint32_t v) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        buf.insert(buf.end(), p, p + 4);
    };
    appendU32(kSaveMagic);
    appendU32(formatVersion);
    appendU32(checksum);
    appendU32(payloadSize);
    buf.insert(buf.end(), payload.begin(), payload.end());

    return AtomicWriteBytes(path, buf);
}

Result SaveSystem::LoadBinary(const std::string& path, std::uint32_t& outVersion, std::vector<std::uint8_t>& outPayload) {
    std::vector<std::uint8_t> raw;
    if (!FileSystem::ReadBinaryFile(FileSystem::ResolveAssetPath(path), raw)) {
        return Result::Fail("读取存档文件失败: " + path);
    }
    if (raw.size() < 16) return Result::Fail("存档头损坏或长度不足");

    std::uint32_t magic = 0, ver = 0, checksum = 0, payloadSize = 0;
    std::memcpy(&magic, raw.data() + 0, 4);
    std::memcpy(&ver, raw.data() + 4, 4);
    std::memcpy(&checksum, raw.data() + 8, 4);
    std::memcpy(&payloadSize, raw.data() + 12, 4);

    if (magic != kSaveMagic) return Result::Fail("存档魔数校验失败");
    if (16u + static_cast<std::size_t>(payloadSize) != raw.size()) return Result::Fail("存档负载长度不一致");

    const std::uint32_t actual = ComputeChecksum(raw.data() + 16, payloadSize);
    if (actual != checksum) return Result::Fail("存档校验和损坏");

    outVersion = ver;
    outPayload.assign(raw.begin() + 16, raw.end());
    return Result::Ok();
}

Result SaveSystem::SaveJson(const std::string& path, std::uint32_t formatVersion, const nlohmann::json& data) {
    const std::string text = data.dump();
    std::vector<std::uint8_t> bytes(text.begin(), text.end());
    return SaveBinary(path, formatVersion, bytes);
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
    auto appendU32 = [&](std::uint32_t v) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        payload.insert(payload.end(), p, p + 4);
    };

    std::vector<std::vector<std::uint8_t>> chunksData;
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
    return SaveBinary(path, 1u, payload);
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
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t len = 0;
        if (!readU32(len) || off + len > payload.size()) return Result::Fail("体素区块负载越界");
        if (voxels.DeserializeChunkRle(payload.data() + off, len)) {
            ++loaded;
        }
        off += len;
    }
    if (outLoadedChunks) *outLoadedChunks = loaded;
    return Result::Ok();
}

} // namespace vipterra
