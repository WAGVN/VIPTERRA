#pragma once
/**
 * @file HdriLoader.h
 * @brief HDRI 与标准图像读写封装（统一通过唯一 StbImpl.cpp 提供实现）
 */

#include "vipterra/asset/AssetTypes.h"

#include <string>

namespace vipterra {

class ImageIO {
public:
    /// 加载 Radiance .hdr 等距柱状投影环境贴图为 RGBA32F（线性 HDR）
    static bool LoadHdriRGBA32F(const std::string& path, ImageDataRGBA32F& outImage, bool flipY = false);

    /// 加载常规 PNG/JPG/TGA/BMP 图像为 RGBA8
    static bool LoadImageRGBA8(const std::string& path, ImageDataRGBA8& outImage, bool srgb = true, bool flipY = false);

    /// 从内存字节流解码图像为 RGBA8
    static bool LoadImageRGBA8FromMemory(const std::uint8_t* data, std::size_t sizeBytes, ImageDataRGBA8& outImage, bool srgb = true);

    /// 加载 8-bit 或 16-bit 灰度高度图 PNG，并归一化为 [0, 1] 浮点阵列
    static bool LoadHeightmapNormalized(const std::string& path, int& outWidth, int& outHeight, std::vector<float>& outHeights);

    /// 将 RGBA8 像素保存为 PNG 文件（自动创建父目录）
    static bool SavePngRGBA8(const std::string& path, int width, int height, const std::uint8_t* rgbaPixels);
};

} // namespace vipterra
