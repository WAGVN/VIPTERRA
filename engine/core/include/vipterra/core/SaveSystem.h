#pragma once
/**
 * @file SaveSystem.h
 * @brief 版本化持久化存档系统（FNV-1a 校验、MoveFileExW/rename 原子替换、异步写入与体素批量加载）
 */

#include "vipterra/core/Types.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <nlohmann/json.hpp>
#include <cstdint>
#include <functional>
#include <future>
#include <string>
#include <vector>

namespace vipterra {

class SaveSystem {
public:
    static constexpr std::size_t kMaxBinaryPayloadBytes = 64ull * 1024ull * 1024ull;
    using JsonMigrationFn = std::function<bool(nlohmann::json&)>;

    /// 计算字节流 32 位 FNV-1a（V1 兼容）与 IEEE CRC32（V2 默认）校验和
    static std::uint32_t ComputeChecksum(const std::uint8_t* data, std::size_t size) noexcept;
    static std::uint32_t ComputeCrc32(const std::uint8_t* data, std::size_t size) noexcept;

    /// 带版本号、校验和与系统级原子替换的二进制存档读写（Zero-Copy Raw 与异步写入重载）
    static Result SaveBinaryRaw(const std::string& path, std::uint32_t formatVersion, const void* payloadData, std::size_t payloadSize);
    static Result SaveBinary(const std::string& path, std::uint32_t formatVersion, const std::vector<std::uint8_t>& payload);
    static std::future<Result> SaveBinaryAsync(std::string path, std::uint32_t formatVersion, std::vector<std::uint8_t> payload);
    static Result LoadBinary(const std::string& path, std::uint32_t& outVersion, std::vector<std::uint8_t>& outPayload);

    /// 带校验和封装的 JSON 存档读写与 Schema 版本迁移注册表
    static Result SaveJson(const std::string& path, std::uint32_t formatVersion, const nlohmann::json& data);
    static Result LoadJson(const std::string& path, std::uint32_t& outVersion, nlohmann::json& outData);
    static void RegisterMigration(const std::string& schemaName, std::uint32_t fromVersion, std::uint32_t toVersion, JsonMigrationFn fn);
    static Result LoadJsonMigrated(
        const std::string& path,
        const std::string& schemaName,
        std::uint32_t targetVersion,
        nlohmann::json& outData,
        std::uint32_t* outSourceVersion = nullptr
    );

    /// 打包保存/加载指定区块坐标列表（MC Region 区域存档容器）
    static Result SaveVoxelRegion(const VoxelWorld& voxels, const std::vector<IVec2>& chunkCoords, const std::string& path);
    static Result LoadVoxelRegion(VoxelWorld& voxels, const std::string& path, int* outLoadedChunks = nullptr);
};

} // namespace vipterra
