#pragma once
/**
 * @file SaveSystem.h
 * @brief 版本化持久化存档系统（FNV-1a 校验、临时文件原子替换与体素多区块区域文件）
 */

#include "vipterra/core/Types.h"
#include "vipterra/voxel/VoxelWorld.h"

#include <nlohmann/json.hpp>
#include <cstdint>
#include <string>
#include <vector>

namespace vipterra {

class SaveSystem {
public:
    /// 计算字节流 32 位 FNV-1a 校验和
    static std::uint32_t ComputeChecksum(const std::uint8_t* data, std::size_t size) noexcept;

    /// 带版本号、校验和与临时文件原子替换的二进制存档读写
    static Result SaveBinary(const std::string& path, std::uint32_t formatVersion, const std::vector<std::uint8_t>& payload);
    static Result LoadBinary(const std::string& path, std::uint32_t& outVersion, std::vector<std::uint8_t>& outPayload);

    /// 带校验和封装的 JSON 存档读写
    static Result SaveJson(const std::string& path, std::uint32_t formatVersion, const nlohmann::json& data);
    static Result LoadJson(const std::string& path, std::uint32_t& outVersion, nlohmann::json& outData);

    /// 打包保存/加载指定区块坐标列表（MC Region 区域存档容器）
    static Result SaveVoxelRegion(const VoxelWorld& voxels, const std::vector<IVec2>& chunkCoords, const std::string& path);
    static Result LoadVoxelRegion(VoxelWorld& voxels, const std::string& path, int* outLoadedChunks = nullptr);
};

} // namespace vipterra
