/**
 * @file HdriLoader.cpp
 * @brief HDRI 环境贴图与常规图像流式读写实现
 */

#include "vipterra/asset/HdriLoader.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#include <stb_image.h>
#include <stb_image_write.h>

#include <cstring>
#include <fstream>

namespace vipterra {

namespace {
struct StbiIfstreamCtx {
    std::ifstream ifs;
};

int StbiReadStream(void* user, char* data, int size) {
    auto* ctx = static_cast<StbiIfstreamCtx*>(user);
    if (!ctx || !ctx->ifs.is_open() || size <= 0) return 0;
    ctx->ifs.read(data, size);
    return static_cast<int>(ctx->ifs.gcount());
}

void StbiSkipStream(void* user, int n) {
    auto* ctx = static_cast<StbiIfstreamCtx*>(user);
    if (!ctx || !ctx->ifs.is_open()) return;
    ctx->ifs.seekg(n, std::ios::cur);
}

int StbiEofStream(void* user) {
    auto* ctx = static_cast<StbiIfstreamCtx*>(user);
    if (!ctx) return 1;
    return (ctx->ifs.eof() || ctx->ifs.fail()) ? 1 : 0;
}

struct StbiFlipGuard {
    explicit StbiFlipGuard(bool flipY) noexcept {
        stbi_set_flip_vertically_on_load_thread(flipY ? 1 : 0);
    }
    ~StbiFlipGuard() {
        stbi_set_flip_vertically_on_load_thread(0);
    }
};

stbi_io_callbacks MakeIfstreamCallbacks() noexcept {
    return stbi_io_callbacks{&StbiReadStream, &StbiSkipStream, &StbiEofStream};
}
} // namespace

bool ImageIO::LoadHdriRGBA32F(const std::string& path, ImageDataRGBA32F& outImage, bool flipY) {
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    StbiIfstreamCtx ctx;
    ctx.ifs.open(fs::u8path(resolved), std::ios::in | std::ios::binary);
    if (!ctx.ifs.is_open()) {
        VIPTERRA_LOG_ERROR("ImageIO", "Failed to read HDRI file: ", resolved);
        return false;
    }

    const StbiFlipGuard flipGuard(flipY);
    int w = 0, h = 0, comp = 0;
    const stbi_io_callbacks cb = MakeIfstreamCallbacks();
    float* raw = stbi_loadf_from_callbacks(&cb, &ctx, &w, &h, &comp, 4);
    if (!raw || w <= 0 || h <= 0) {
        VIPTERRA_LOG_ERROR("ImageIO", "Failed to decode HDRI: ", resolved, " -> ", stbi_failure_reason() ? stbi_failure_reason() : "unknown");
        return false;
    }

    outImage.width = w;
    outImage.height = h;
    outImage.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    std::memcpy(outImage.pixels.data(), raw, outImage.pixels.size() * sizeof(float));
    stbi_image_free(raw);
    return true;
}

bool ImageIO::LoadImageRGBA8(const std::string& path, ImageDataRGBA8& outImage, bool srgb, bool flipY) {
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    StbiIfstreamCtx ctx;
    ctx.ifs.open(fs::u8path(resolved), std::ios::in | std::ios::binary);
    if (!ctx.ifs.is_open()) {
        VIPTERRA_LOG_ERROR("ImageIO", "Failed to read image file: ", resolved);
        return false;
    }

    const StbiFlipGuard flipGuard(flipY);
    int w = 0, h = 0, comp = 0;
    const stbi_io_callbacks cb = MakeIfstreamCallbacks();
    stbi_uc* raw = stbi_load_from_callbacks(&cb, &ctx, &w, &h, &comp, 4);
    if (!raw || w <= 0 || h <= 0) {
        VIPTERRA_LOG_ERROR("ImageIO", "Failed to decode image: ", resolved);
        return false;
    }

    outImage.width = w;
    outImage.height = h;
    outImage.srgb = srgb;
    outImage.pixels.assign(raw, raw + static_cast<std::size_t>(w) * h * 4);
    stbi_image_free(raw);
    return true;
}

bool ImageIO::LoadImageRGBA8FromMemory(const std::uint8_t* data, std::size_t sizeBytes, ImageDataRGBA8& outImage, bool srgb) {
    if (!data || sizeBytes == 0) return false;
    stbi_set_flip_vertically_on_load_thread(0);
    int w = 0, h = 0, comp = 0;
    stbi_uc* raw = stbi_load_from_memory(data, static_cast<int>(sizeBytes), &w, &h, &comp, 4);
    if (!raw || w <= 0 || h <= 0) return false;

    outImage.width = w;
    outImage.height = h;
    outImage.srgb = srgb;
    outImage.pixels.assign(raw, raw + static_cast<std::size_t>(w) * h * 4);
    stbi_image_free(raw);
    return true;
}

bool ImageIO::LoadHeightmapNormalized(const std::string& path, int& outWidth, int& outHeight, std::vector<float>& outHeights) {
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    std::vector<std::uint8_t> bytes;
    if (!FileSystem::ReadBinaryFile(resolved, bytes) || bytes.empty()) {
        VIPTERRA_LOG_ERROR("ImageIO", "Failed to read heightmap: ", resolved);
        return false;
    }

    stbi_set_flip_vertically_on_load_thread(0);
    int w = 0, h = 0, comp = 0;
    if (stbi_is_16_bit_from_memory(bytes.data(), static_cast<int>(bytes.size()))) {
        stbi_us* raw16 = stbi_load_16_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &comp, 1);
        if (!raw16 || w <= 0 || h <= 0) return false;
        outWidth = w;
        outHeight = h;
        const std::size_t count = static_cast<std::size_t>(w) * h;
        outHeights.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            outHeights[i] = static_cast<float>(raw16[i]) / 65535.0f;
        }
        stbi_image_free(raw16);
        return true;
    }

    stbi_uc* raw8 = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &comp, 1);
    if (!raw8 || w <= 0 || h <= 0) {
        VIPTERRA_LOG_ERROR("ImageIO", "Failed to decode heightmap: ", resolved);
        return false;
    }
    outWidth = w;
    outHeight = h;
    const std::size_t count = static_cast<std::size_t>(w) * h;
    outHeights.resize(count);
    for (std::size_t i = 0; i < count; ++i) {
        outHeights[i] = static_cast<float>(raw8[i]) / 255.0f;
    }
    stbi_image_free(raw8);
    return true;
}

bool ImageIO::SavePngRGBA8(const std::string& path, int width, int height, const std::uint8_t* rgbaPixels) {
    if (!rgbaPixels || width <= 0 || height <= 0) return false;
    const fs::path p = fs::u8path(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
    }

    std::vector<std::uint8_t> encoded;
    auto writeFunc = [](void* context, void* data, int size) {
        auto* buf = static_cast<std::vector<std::uint8_t>*>(context);
        const auto* ptr = static_cast<const std::uint8_t*>(data);
        buf->insert(buf->end(), ptr, ptr + size);
    };

    if (!stbi_write_png_to_func(writeFunc, &encoded, width, height, 4, rgbaPixels, width * 4)) {
        return false;
    }
    return FileSystem::WriteBinaryFile(path, encoded.data(), encoded.size());
}

} // namespace vipterra
