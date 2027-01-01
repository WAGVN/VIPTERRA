/**
 * @file AssetPipeline.cpp
 * @brief 离线资产烘焙实现（BC1/BC5/BC7 Mode 6 编码器、QEM 简化、量化 .vmesh 与依赖图）
 */

#include "vipterra/asset/AssetPipeline.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/renderer/SceneRenderer.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <queue>
#include <unordered_set>

namespace fs = std::filesystem;

namespace vipterra {
namespace {

constexpr std::uint32_t kVtexMagic = 0x58455456u; // 'VTEX'
constexpr std::uint32_t kVmshMagic = 0x48534D56u; // 'VMSH'

inline std::uint16_t PackRgb565(int r, int g, int b) noexcept {
    const std::uint16_t r5 = static_cast<std::uint16_t>((std::clamp(r, 0, 255) * 31 + 127) / 255);
    const std::uint16_t g6 = static_cast<std::uint16_t>((std::clamp(g, 0, 255) * 63 + 127) / 255);
    const std::uint16_t b5 = static_cast<std::uint16_t>((std::clamp(b, 0, 255) * 31 + 127) / 255);
    return static_cast<std::uint16_t>((r5 << 11) | (g6 << 5) | b5);
}

inline void UnpackRgb565(std::uint16_t c, int& r, int& g, int& b) noexcept {
    const int r5 = (c >> 11) & 31;
    const int g6 = (c >> 5) & 63;
    const int b5 = c & 31;
    r = (r5 << 3) | (r5 >> 2);
    g = (g6 << 2) | (g6 >> 4);
    b = (b5 << 3) | (b5 >> 2);
}

void EncodeBc1Block(const std::uint8_t rgba[64], std::uint8_t out[8]) noexcept {
    int minR = 255, minG = 255, minB = 255;
    int maxR = 0, maxG = 0, maxB = 0;
    for (int i = 0; i < 16; ++i) {
        minR = std::min(minR, static_cast<int>(rgba[i * 4 + 0]));
        minG = std::min(minG, static_cast<int>(rgba[i * 4 + 1]));
        minB = std::min(minB, static_cast<int>(rgba[i * 4 + 2]));
        maxR = std::max(maxR, static_cast<int>(rgba[i * 4 + 0]));
        maxG = std::max(maxG, static_cast<int>(rgba[i * 4 + 1]));
        maxB = std::max(maxB, static_cast<int>(rgba[i * 4 + 2]));
    }
    std::uint16_t c0 = PackRgb565(maxR, maxG, maxB);
    std::uint16_t c1 = PackRgb565(minR, minG, minB);
    if (c0 < c1) std::swap(c0, c1);
    if (c0 == c1) {
        std::uint32_t idx = 0;
        std::memcpy(out + 0, &c0, 2);
        std::memcpy(out + 2, &c1, 2);
        std::memcpy(out + 4, &idx, 4);
        return;
    }

    int palR[4], palG[4], palB[4];
    UnpackRgb565(c0, palR[0], palG[0], palB[0]);
    UnpackRgb565(c1, palR[1], palG[1], palB[1]);
    palR[2] = (2 * palR[0] + palR[1] + 1) / 3;
    palG[2] = (2 * palG[0] + palG[1] + 1) / 3;
    palB[2] = (2 * palB[0] + palB[1] + 1) / 3;
    palR[3] = (palR[0] + 2 * palR[1] + 1) / 3;
    palG[3] = (palG[0] + 2 * palG[1] + 1) / 3;
    palB[3] = (palB[0] + 2 * palB[1] + 1) / 3;

    std::uint32_t indices = 0;
    for (int i = 0; i < 16; ++i) {
        const int r = rgba[i * 4 + 0];
        const int g = rgba[i * 4 + 1];
        const int b = rgba[i * 4 + 2];
        int bestIdx = 0;
        int bestErr = 0x7FFFFFFF;
        for (int p = 0; p < 4; ++p) {
            const int dr = r - palR[p];
            const int dg = g - palG[p];
            const int db = b - palB[p];
            const int err = dr * dr + dg * dg + db * db;
            if (err < bestErr) {
                bestErr = err;
                bestIdx = p;
            }
        }
        indices |= (static_cast<std::uint32_t>(bestIdx) << (i * 2));
    }
    std::memcpy(out + 0, &c0, 2);
    std::memcpy(out + 2, &c1, 2);
    std::memcpy(out + 4, &indices, 4);
}

void EncodeBc4Channel(const std::uint8_t vals[16], std::uint8_t out[8]) noexcept {
    std::uint8_t mn = 255, mx = 0;
    for (int i = 0; i < 16; ++i) {
        mn = std::min(mn, vals[i]);
        mx = std::max(mx, vals[i]);
    }
    if (mn == mx) {
        out[0] = mx;
        out[1] = mn;
        std::memset(out + 2, 0, 6);
        return;
    }
    out[0] = mx;
    out[1] = mn;
    std::uint8_t pal[8];
    pal[0] = mx;
    pal[1] = mn;
    for (int k = 1; k <= 6; ++k) {
        pal[k + 1] = static_cast<std::uint8_t>(((7 - k) * mx + k * mn + 3) / 7);
    }
    std::uint64_t idxBits = 0;
    for (int i = 0; i < 16; ++i) {
        int bestIdx = 0;
        int bestErr = 1000;
        for (int p = 0; p < 8; ++p) {
            const int err = std::abs(static_cast<int>(vals[i]) - static_cast<int>(pal[p]));
            if (err < bestErr) {
                bestErr = err;
                bestIdx = p;
            }
        }
        idxBits |= (static_cast<std::uint64_t>(bestIdx) << (i * 3));
    }
    for (int b = 0; b < 6; ++b) {
        out[2 + b] = static_cast<std::uint8_t>((idxBits >> (b * 8)) & 0xFFu);
    }
}

void EncodeBc5Block(const std::uint8_t rgba[64], std::uint8_t out[16]) noexcept {
    std::uint8_t rVals[16], gVals[16];
    for (int i = 0; i < 16; ++i) {
        rVals[i] = rgba[i * 4 + 0];
        gVals[i] = rgba[i * 4 + 1];
    }
    EncodeBc4Channel(rVals, out + 0);
    EncodeBc4Channel(gVals, out + 8);
}

inline void WriteBits128(std::uint8_t out[16], int& bitPos, std::uint32_t val, int numBits) noexcept {
    for (int b = 0; b < numBits; ++b) {
        if ((val >> b) & 1u) {
            out[bitPos >> 3] |= static_cast<std::uint8_t>(1u << (bitPos & 7));
        }
        ++bitPos;
    }
}

/// BC7 Mode 6 块编码（7-bit RGBA 端点 + 1-bit P-bit + 4-bit 索引，128 bits/4x4 块）
void EncodeBc7Mode6Block(const std::uint8_t rgba[64], std::uint8_t out[16]) noexcept {
    std::memset(out, 0, 16);
    int minC[4] = {255, 255, 255, 255};
    int maxC[4] = {0, 0, 0, 0};
    for (int i = 0; i < 16; ++i) {
        for (int c = 0; c < 4; ++c) {
            minC[c] = std::min(minC[c], static_cast<int>(rgba[i * 4 + c]));
            maxC[c] = std::max(maxC[c], static_cast<int>(rgba[i * 4 + c]));
        }
    }

    std::uint8_t e0[4], e1[4];
    std::uint8_t p0 = 0, p1 = 1;
    for (int c = 0; c < 4; ++c) {
        e0[c] = static_cast<std::uint8_t>(minC[c] >> 1);
        e1[c] = static_cast<std::uint8_t>(maxC[c] >> 1);
    }
    p0 = static_cast<std::uint8_t>(minC[0] & 1);
    p1 = static_cast<std::uint8_t>(maxC[0] & 1);

    auto computePalette = [&](const std::uint8_t a0[4], const std::uint8_t a1[4], std::uint8_t pa0, std::uint8_t pa1, int pal[16][4]) {
        static constexpr int kWeights4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
        for (int p = 0; p < 16; ++p) {
            const int w = kWeights4[p];
            for (int c = 0; c < 4; ++c) {
                const int v0 = (static_cast<int>(a0[c]) << 1) | pa0;
                const int v1 = (static_cast<int>(a1[c]) << 1) | pa1;
                pal[p][c] = ((64 - w) * v0 + w * v1 + 32) >> 6;
            }
        }
    };

    int pal[16][4];
    computePalette(e0, e1, p0, p1, pal);

    std::uint8_t indices[16]{};
    auto findBest = [&](int i) {
        int best = 0;
        int bestErr = 0x7FFFFFFF;
        for (int p = 0; p < 16; ++p) {
            int err = 0;
            for (int c = 0; c < 4; ++c) {
                const int d = static_cast<int>(rgba[i * 4 + c]) - pal[p][c];
                err += d * d;
            }
            if (err < bestErr) {
                bestErr = err;
                best = p;
            }
        }
        return static_cast<std::uint8_t>(best);
    };

    for (int i = 0; i < 16; ++i) indices[i] = findBest(i);
    // 锚点像素 0 的索引最高位必须为 0（< 8）；若 >= 8 则翻转端点顺序并重算索引
    if (indices[0] >= 8) {
        for (int c = 0; c < 4; ++c) std::swap(e0[c], e1[c]);
        std::swap(p0, p1);
        computePalette(e0, e1, p0, p1, pal);
        for (int i = 0; i < 16; ++i) indices[i] = findBest(i);
        if (indices[0] >= 8) indices[0] = 7;
    }

    int bitPos = 0;
    WriteBits128(out, bitPos, 0b1000000u, 7); // Mode 6
    for (int c = 0; c < 4; ++c) {
        WriteBits128(out, bitPos, e0[c], 7);
        WriteBits128(out, bitPos, e1[c], 7);
    }
    WriteBits128(out, bitPos, p0, 1);
    WriteBits128(out, bitPos, p1, 1);
    WriteBits128(out, bitPos, indices[0] & 7u, 3);
    for (int i = 1; i < 16; ++i) {
        WriteBits128(out, bitPos, indices[i] & 15u, 4);
    }
}

inline std::uint32_t ReadBits128(const std::uint8_t in[16], int& bitPos, int numBits) noexcept {
    std::uint32_t v = 0;
    for (int b = 0; b < numBits; ++b) {
        if ((in[bitPos >> 3] >> (bitPos & 7)) & 1u) {
            v |= (1u << b);
        }
        ++bitPos;
    }
    return v;
}

std::uint32_t BlockBytesForFormat(VtexFormat fmt) noexcept {
    return (fmt == VtexFormat::BC1_UNORM || fmt == VtexFormat::BC1_UNORM_SRGB) ? 8u : 16u;
}

#pragma pack(push, 1)
struct VtexHeaderDisk {
    std::uint32_t magic = kVtexMagic;
    std::uint32_t version = 1;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mipCount = 0;
    std::uint32_t format = 0;
    std::uint32_t flags = 0;
};

struct VmshHeaderDisk {
    std::uint32_t magic = kVmshMagic;
    std::uint32_t version = 1;
    float minBounds[3]{};
    float maxBounds[3]{};
    std::uint32_t lodCount = 0;
};

struct VmshLodDescDisk {
    std::uint32_t vertexCount = 0;
    std::uint32_t indexCount = 0;
    std::uint64_t vertexOffset = 0;
    std::uint64_t indexOffset = 0;
};

struct VmshQuantizedVertex {
    std::uint16_t pos[3]{};   // 在 AABB 内归一化量化 [0..65535]
    std::int8_t octNorm[2]{}; // 八面体法线编码 [-127..127]
    std::uint16_t uv[2]{};    // 半精/定点数 UV
};
#pragma pack(pop)
static_assert(sizeof(VmshQuantizedVertex) == 12, "Quantized vertex must be 12 bytes");

std::array<std::int8_t, 2> EncodeOctNormal(Vec3 n) noexcept {
    const float sum = std::abs(n.x) + std::abs(n.y) + std::abs(n.z);
    if (sum < 1e-6f) return {0, 0};
    n /= sum;
    Vec2 oct(n.x, n.y);
    if (n.z < 0.0f) {
        oct = Vec2(
            (1.0f - std::abs(oct.y)) * (oct.x >= 0.0f ? 1.0f : -1.0f),
            (1.0f - std::abs(oct.x)) * (oct.y >= 0.0f ? 1.0f : -1.0f)
        );
    }
    return {
        static_cast<std::int8_t>(std::clamp(std::lround(oct.x * 127.0f), -127l, 127l)),
        static_cast<std::int8_t>(std::clamp(std::lround(oct.y * 127.0f), -127l, 127l))
    };
}

Vec3 DecodeOctNormal(const std::int8_t octIn[2]) noexcept {
    Vec2 f(static_cast<float>(octIn[0]) / 127.0f, static_cast<float>(octIn[1]) / 127.0f);
    Vec3 n(f.x, f.y, 1.0f - std::abs(f.x) - std::abs(f.y));
    if (n.z < 0.0f) {
        const float ox = n.x;
        const float oy = n.y;
        n.x = (1.0f - std::abs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
        n.y = (1.0f - std::abs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
    }
    const float len = glm::length(n);
    return (len > 1e-6f) ? (n / len) : Vec3(0.0f, 1.0f, 0.0f);
}

// 4x4 对称二次误差矩阵（上三角 10 项）
struct SymQuadric {
    double m[10]{};
    void Add(const SymQuadric& o) noexcept {
        for (int i = 0; i < 10; ++i) m[i] += o.m[i];
    }
    static SymQuadric FromPlane(double a, double b, double c, double d) noexcept {
        SymQuadric q;
        q.m[0] = a * a; q.m[1] = a * b; q.m[2] = a * c; q.m[3] = a * d;
        q.m[4] = b * b; q.m[5] = b * c; q.m[6] = b * d;
        q.m[7] = c * c; q.m[8] = c * d;
        q.m[9] = d * d;
        return q;
    }
    double Evaluate(const Vec3& v) const noexcept {
        const double x = v.x, y = v.y, z = v.z;
        return m[0] * x * x + 2.0 * m[1] * x * y + 2.0 * m[2] * x * z + 2.0 * m[3] * x
             + m[4] * y * y + 2.0 * m[5] * y * z + 2.0 * m[6] * y
             + m[7] * z * z + 2.0 * m[8] * z
             + m[9];
    }
};

} // namespace

bool CookTextureToVtex(const ImageDataRGBA8& src, VtexFormat format, const std::string& outPath, bool generateMips) {
    if (src.width <= 0 || src.height <= 0 || src.pixels.size() < static_cast<std::size_t>(src.width) * src.height * 4u) {
        return false;
    }
    std::vector<ImageDataRGBA8> mipImages;
    mipImages.push_back(src);
    if (generateMips) {
        const bool isNormal = (format == VtexFormat::BC5_UNORM);
        while (mipImages.back().width > 1 || mipImages.back().height > 1) {
            const auto& prev = mipImages.back();
            ImageDataRGBA8 next;
            next.width = std::max(1, prev.width / 2);
            next.height = std::max(1, prev.height / 2);
            next.srgb = prev.srgb;
            ImageDataRGBA8::BuildMipLevel(
                prev.pixels.data(), prev.width, prev.height,
                next.pixels, next.width, next.height,
                prev.srgb && !isNormal, isNormal
            );
            mipImages.push_back(std::move(next));
        }
    }

    const std::uint32_t blockBytes = BlockBytesForFormat(format);
    std::vector<VtexMipInfo> mipInfos(mipImages.size());
    std::vector<std::uint8_t> encodedData;
    for (std::size_t m = 0; m < mipImages.size(); ++m) {
        const auto& img = mipImages[m];
        const std::uint32_t bx = std::max(1u, static_cast<std::uint32_t>((img.width + 3) / 4));
        const std::uint32_t by = std::max(1u, static_cast<std::uint32_t>((img.height + 3) / 4));
        const std::uint32_t rowPitch = bx * blockBytes;
        const std::uint32_t byteSize = rowPitch * by;

        mipInfos[m].offset = encodedData.size();
        mipInfos[m].byteSize = byteSize;
        mipInfos[m].rowPitch = rowPitch;
        mipInfos[m].width = static_cast<std::uint32_t>(img.width);
        mipInfos[m].height = static_cast<std::uint32_t>(img.height);

        const std::size_t base = encodedData.size();
        encodedData.resize(base + byteSize);

        for (std::uint32_t ty = 0; ty < by; ++ty) {
            for (std::uint32_t tx = 0; tx < bx; ++tx) {
                std::uint8_t blockRgba[64];
                for (int py = 0; py < 4; ++py) {
                    const int sy = std::min(img.height - 1, static_cast<int>(ty * 4u) + py);
                    for (int px = 0; px < 4; ++px) {
                        const int sx = std::min(img.width - 1, static_cast<int>(tx * 4u) + px);
                        const std::size_t sIdx = (static_cast<std::size_t>(sy) * img.width + sx) * 4u;
                        const std::size_t dIdx = static_cast<std::size_t>(py * 4 + px) * 4u;
                        std::memcpy(&blockRgba[dIdx], &img.pixels[sIdx], 4);
                    }
                }
                std::uint8_t* dstBlock = encodedData.data() + base + (static_cast<std::size_t>(ty) * bx + tx) * blockBytes;
                if (format == VtexFormat::BC1_UNORM || format == VtexFormat::BC1_UNORM_SRGB) {
                    EncodeBc1Block(blockRgba, dstBlock);
                } else if (format == VtexFormat::BC5_UNORM) {
                    EncodeBc5Block(blockRgba, dstBlock);
                } else {
                    EncodeBc7Mode6Block(blockRgba, dstBlock);
                }
            }
        }
    }

    std::ofstream ofs(fs::u8path(outPath), std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    VtexHeaderDisk hdr;
    hdr.width = static_cast<std::uint32_t>(src.width);
    hdr.height = static_cast<std::uint32_t>(src.height);
    hdr.mipCount = static_cast<std::uint32_t>(mipInfos.size());
    hdr.format = static_cast<std::uint32_t>(format);
    ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    ofs.write(reinterpret_cast<const char*>(mipInfos.data()), static_cast<std::streamsize>(mipInfos.size() * sizeof(VtexMipInfo)));
    ofs.write(reinterpret_cast<const char*>(encodedData.data()), static_cast<std::streamsize>(encodedData.size()));
    return ofs.good();
}

bool LoadVtexMipRange(const std::string& path, std::uint32_t minMipLevel, VtexAsset& outAsset) {
    std::ifstream ifs(fs::u8path(path), std::ios::binary);
    if (!ifs.is_open()) return false;
    ifs.seekg(0, std::ios::end);
    const std::streamoff endOff = ifs.tellg();
    if (endOff <= static_cast<std::streamoff>(sizeof(VtexHeaderDisk))) return false;
    const std::uint64_t fileSize = static_cast<std::uint64_t>(endOff);
    ifs.seekg(0, std::ios::beg);

    VtexHeaderDisk hdr;
    ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!ifs.good() || hdr.magic != kVtexMagic || hdr.mipCount == 0 || hdr.mipCount > 16 ||
        hdr.width == 0 || hdr.height == 0 || hdr.width > 16384u || hdr.height > 16384u ||
        hdr.format > static_cast<std::uint32_t>(VtexFormat::BC7_UNORM_SRGB)) {
        return false;
    }

    const std::uint64_t dataStartInFile = sizeof(VtexHeaderDisk) + static_cast<std::uint64_t>(hdr.mipCount) * sizeof(VtexMipInfo);
    if (dataStartInFile >= fileSize) return false;
    const std::uint64_t payloadAvail = fileSize - dataStartInFile;

    std::vector<VtexMipInfo> allMips(hdr.mipCount);
    ifs.read(reinterpret_cast<char*>(allMips.data()), static_cast<std::streamsize>(hdr.mipCount * sizeof(VtexMipInfo)));
    if (!ifs.good()) return false;

    for (std::uint32_t m = 0; m < hdr.mipCount; ++m) {
        const auto& mip = allMips[m];
        if (mip.width == 0 || mip.height == 0 || mip.byteSize == 0 ||
            mip.offset > payloadAvail || mip.byteSize > payloadAvail - mip.offset) {
            return false;
        }
        if (m > 0 && mip.offset < allMips[m - 1].offset + allMips[m - 1].byteSize) {
            return false;
        }
    }

    const std::uint32_t startMip = std::min(minMipLevel, hdr.mipCount - 1u);
    const std::uint64_t baseOffset = allMips[startMip].offset;
    const auto& lastMip = allMips.back();
    const std::uint64_t totalEnd = lastMip.offset + lastMip.byteSize;
    if (totalEnd < baseOffset || totalEnd - baseOffset > 512ull * 1024ull * 1024ull) return false;
    const std::size_t readBytes = static_cast<std::size_t>(totalEnd - baseOffset);

    outAsset.format = static_cast<VtexFormat>(hdr.format);
    outAsset.width = allMips[startMip].width;
    outAsset.height = allMips[startMip].height;
    outAsset.baseMipLevel = startMip;
    outAsset.mips.clear();
    outAsset.mips.reserve(hdr.mipCount - startMip);
    for (std::uint32_t m = startMip; m < hdr.mipCount; ++m) {
        VtexMipInfo info = allMips[m];
        info.offset -= baseOffset;
        outAsset.mips.push_back(info);
    }

    outAsset.data.resize(readBytes);
    ifs.seekg(static_cast<std::streamoff>(dataStartInFile + baseOffset), std::ios::beg);
    ifs.read(reinterpret_cast<char*>(outAsset.data.data()), static_cast<std::streamsize>(readBytes));
    return ifs.good();
}

bool LoadVtexFile(const std::string& path, VtexAsset& outAsset) {
    return LoadVtexMipRange(path, 0u, outAsset);
}

bool DecodeVtexMipToRgba8(const VtexAsset& vtex, std::uint32_t relativeMipIdx, ImageDataRGBA8& outImage) {
    if (relativeMipIdx >= vtex.mips.size()) return false;
    const auto& mip = vtex.mips[relativeMipIdx];
    const std::uint32_t bx = std::max(1u, (mip.width + 3u) / 4u);
    const std::uint32_t by = std::max(1u, (mip.height + 3u) / 4u);
    const std::uint32_t blockBytes = BlockBytesForFormat(vtex.format);
    if (mip.offset + mip.byteSize > vtex.data.size()) return false;

    outImage.width = static_cast<int>(mip.width);
    outImage.height = static_cast<int>(mip.height);
    outImage.srgb = (vtex.format == VtexFormat::BC1_UNORM_SRGB || vtex.format == VtexFormat::BC7_UNORM_SRGB);
    outImage.pixels.assign(static_cast<std::size_t>(mip.width) * mip.height * 4u, 255u);

    for (std::uint32_t ty = 0; ty < by; ++ty) {
        for (std::uint32_t tx = 0; tx < bx; ++tx) {
            const std::uint8_t* blk = vtex.data.data() + mip.offset + (static_cast<std::size_t>(ty) * bx + tx) * blockBytes;
            std::uint8_t dec[64]{};
            if (vtex.format == VtexFormat::BC1_UNORM || vtex.format == VtexFormat::BC1_UNORM_SRGB) {
                std::uint16_t c0, c1;
                std::uint32_t idx;
                std::memcpy(&c0, blk + 0, 2);
                std::memcpy(&c1, blk + 2, 2);
                std::memcpy(&idx, blk + 4, 4);
                int r[4], g[4], b[4];
                UnpackRgb565(c0, r[0], g[0], b[0]);
                UnpackRgb565(c1, r[1], g[1], b[1]);
                r[2] = (2 * r[0] + r[1] + 1) / 3; g[2] = (2 * g[0] + g[1] + 1) / 3; b[2] = (2 * b[0] + b[1] + 1) / 3;
                r[3] = (r[0] + 2 * r[1] + 1) / 3; g[3] = (g[0] + 2 * g[1] + 1) / 3; b[3] = (b[0] + 2 * b[1] + 1) / 3;
                for (int i = 0; i < 16; ++i) {
                    const std::uint32_t p = (idx >> (i * 2)) & 3u;
                    dec[i * 4 + 0] = static_cast<std::uint8_t>(r[p]);
                    dec[i * 4 + 1] = static_cast<std::uint8_t>(g[p]);
                    dec[i * 4 + 2] = static_cast<std::uint8_t>(b[p]);
                    dec[i * 4 + 3] = 255u;
                }
            } else if (vtex.format == VtexFormat::BC5_UNORM) {
                auto decBc4 = [&](const std::uint8_t* ch, int compOffset) {
                    const std::uint8_t e0 = ch[0], e1 = ch[1];
                    std::uint8_t pal[8]{e0, e1};
                    for (int k = 1; k <= 6; ++k) pal[k + 1] = static_cast<std::uint8_t>(((7 - k) * e0 + k * e1 + 3) / 7);
                    std::uint64_t bits = 0;
                    for (int b = 0; b < 6; ++b) bits |= (static_cast<std::uint64_t>(ch[2 + b]) << (b * 8));
                    for (int i = 0; i < 16; ++i) dec[i * 4 + compOffset] = pal[(bits >> (i * 3)) & 7u];
                };
                decBc4(blk + 0, 0);
                decBc4(blk + 8, 1);
                for (int i = 0; i < 16; ++i) { dec[i * 4 + 2] = 255u; dec[i * 4 + 3] = 255u; }
            } else {
                int bitPos = 0;
                (void)ReadBits128(blk, bitPos, 7); // Mode 6
                std::uint8_t e0[4], e1[4];
                for (int c = 0; c < 4; ++c) {
                    e0[c] = static_cast<std::uint8_t>(ReadBits128(blk, bitPos, 7));
                    e1[c] = static_cast<std::uint8_t>(ReadBits128(blk, bitPos, 7));
                }
                const std::uint8_t p0 = static_cast<std::uint8_t>(ReadBits128(blk, bitPos, 1));
                const std::uint8_t p1 = static_cast<std::uint8_t>(ReadBits128(blk, bitPos, 1));
                static constexpr int kWeights4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
                for (int i = 0; i < 16; ++i) {
                    const std::uint32_t idx = ReadBits128(blk, bitPos, (i == 0) ? 3 : 4);
                    const int w = kWeights4[idx & 15u];
                    for (int c = 0; c < 4; ++c) {
                        const int v0 = (static_cast<int>(e0[c]) << 1) | p0;
                        const int v1 = (static_cast<int>(e1[c]) << 1) | p1;
                        dec[i * 4 + c] = static_cast<std::uint8_t>(std::clamp(((64 - w) * v0 + w * v1 + 32) >> 6, 0, 255));
                    }
                }
            }

            for (int py = 0; py < 4; ++py) {
                const std::uint32_t dy = ty * 4u + static_cast<std::uint32_t>(py);
                if (dy >= mip.height) continue;
                for (int px = 0; px < 4; ++px) {
                    const std::uint32_t dx = tx * 4u + static_cast<std::uint32_t>(px);
                    if (dx >= mip.width) continue;
                    std::memcpy(&outImage.pixels[(static_cast<std::size_t>(dy) * mip.width + dx) * 4u],
                                &dec[(py * 4 + px) * 4], 4);
                }
            }
        }
    }
    return true;
}

MeshData SimplifyMeshQem(const MeshData& src, float targetTriangleRatio) {
    if (src.vertices.empty() || src.indices.size() < 6 || targetTriangleRatio >= 0.999f) {
        return src;
    }

    const std::size_t srcTriCount = src.indices.size() / 3u;
    const std::size_t targetTris = std::max<std::size_t>(4u, static_cast<std::size_t>(std::round(srcTriCount * std::clamp(targetTriangleRatio, 0.05f, 1.0f))));
    if (targetTris >= srcTriCount) return src;

    // 1. 按位置焊接重复顶点，确保边折叠在平滑 UV 缝处连通
    struct PosKey {
        std::int32_t x, y, z;
        bool operator==(const PosKey& o) const noexcept { return x == o.x && y == o.y && z == o.z; }
    };
    struct PosKeyHash {
        std::size_t operator()(const PosKey& k) const noexcept {
            return static_cast<std::size_t>(k.x) * 73856093u ^ static_cast<std::size_t>(k.y) * 19349663u ^ static_cast<std::size_t>(k.z) * 83492791u;
        }
    };
    std::unordered_map<PosKey, std::uint32_t, PosKeyHash> weldMap;
    std::vector<Vertex> verts;
    std::vector<std::uint32_t> remap(src.vertices.size());
    for (std::size_t i = 0; i < src.vertices.size(); ++i) {
        const Vec3& p = src.vertices[i].position;
        const PosKey pk{
            static_cast<std::int32_t>(std::llround(p.x * 10000.0)),
            static_cast<std::int32_t>(std::llround(p.y * 10000.0)),
            static_cast<std::int32_t>(std::llround(p.z * 10000.0))
        };
        auto [it, inserted] = weldMap.emplace(pk, static_cast<std::uint32_t>(verts.size()));
        if (inserted) verts.push_back(src.vertices[i]);
        remap[i] = it->second;
    }

    struct Tri {
        std::uint32_t v[3]{};
        bool alive = true;
    };
    std::vector<Tri> tris(srcTriCount);
    std::vector<SymQuadric> quadrics(verts.size());
    for (std::size_t t = 0; t < srcTriCount; ++t) {
        tris[t].v[0] = remap[src.indices[t * 3 + 0]];
        tris[t].v[1] = remap[src.indices[t * 3 + 1]];
        tris[t].v[2] = remap[src.indices[t * 3 + 2]];
        if (tris[t].v[0] == tris[t].v[1] || tris[t].v[1] == tris[t].v[2] || tris[t].v[0] == tris[t].v[2]) {
            tris[t].alive = false;
            continue;
        }
        const Vec3& p0 = verts[tris[t].v[0]].position;
        const Vec3& p1 = verts[tris[t].v[1]].position;
        const Vec3& p2 = verts[tris[t].v[2]].position;
        const Vec3 n = glm::cross(p1 - p0, p2 - p0);
        const float len = glm::length(n);
        if (len < 1e-7f) continue;
        const Vec3 unitN = n / len;
        const double d = -glm::dot(unitN, p0);
        const SymQuadric q = SymQuadric::FromPlane(unitN.x, unitN.y, unitN.z, d);
        quadrics[tris[t].v[0]].Add(q);
        quadrics[tris[t].v[1]].Add(q);
        quadrics[tris[t].v[2]].Add(q);
    }

    std::vector<std::uint32_t> parent(verts.size());
    std::vector<std::uint32_t> vertVersion(verts.size(), 0u);
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(verts.size()); ++i) parent[i] = i;
    auto findRoot = [&](std::uint32_t x) {
        while (parent[x] != x) {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    };

    struct EdgeCand {
        double cost = 0.0;
        std::uint32_t u = 0;
        std::uint32_t v = 0;
        std::uint32_t verU = 0;
        std::uint32_t verV = 0;
        Vec3 targetPos{0.0f};
        bool operator>(const EdgeCand& o) const noexcept { return cost > o.cost; }
    };
    std::priority_queue<EdgeCand, std::vector<EdgeCand>, std::greater<EdgeCand>> pq;
    std::unordered_set<std::uint64_t> seenEdges;
    auto evalAndPushEdge = [&](std::uint32_t a, std::uint32_t b, bool dedupInitial) {
        if (a == b) return;
        if (a > b) std::swap(a, b);
        if (dedupInitial) {
            const std::uint64_t ek = (static_cast<std::uint64_t>(a) << 32) | b;
            if (!seenEdges.insert(ek).second) return;
        }
        SymQuadric q = quadrics[a];
        q.Add(quadrics[b]);
        const Vec3 mid = 0.5f * (verts[a].position + verts[b].position);
        const double ca = q.Evaluate(verts[a].position);
        const double cb = q.Evaluate(verts[b].position);
        const double cm = q.Evaluate(mid);
        Vec3 bestPos = mid;
        double bestCost = cm;
        if (ca < bestCost) { bestCost = ca; bestPos = verts[a].position; }
        if (cb < bestCost) { bestCost = cb; bestPos = verts[b].position; }
        pq.push({bestCost, a, b, vertVersion[a], vertVersion[b], bestPos});
    };

    for (const auto& t : tris) {
        if (!t.alive) continue;
        evalAndPushEdge(t.v[0], t.v[1], true);
        evalAndPushEdge(t.v[1], t.v[2], true);
        evalAndPushEdge(t.v[2], t.v[0], true);
    }

    // 邻接三角形表支持 O(deg) 更新折叠
    std::vector<std::vector<std::uint32_t>> vertTris(verts.size());
    for (std::uint32_t ti = 0; ti < static_cast<std::uint32_t>(tris.size()); ++ti) {
        if (!tris[ti].alive) continue;
        vertTris[tris[ti].v[0]].push_back(ti);
        vertTris[tris[ti].v[1]].push_back(ti);
        vertTris[tris[ti].v[2]].push_back(ti);
    }

    std::size_t aliveTris = 0;
    for (const auto& t : tris) if (t.alive) ++aliveTris;

    std::vector<std::uint32_t> neighborRoots;
    while (aliveTris > targetTris && !pq.empty()) {
        const EdgeCand top = pq.top();
        pq.pop();
        const std::uint32_t u = findRoot(top.u);
        const std::uint32_t v = findRoot(top.v);
        if (u == v || u != top.u || v != top.v ||
            vertVersion[u] != top.verU || vertVersion[v] != top.verV) {
            continue;
        }

        // 折叠 v -> u
        verts[u].position = top.targetPos;
        verts[u].texCoord = 0.5f * (verts[u].texCoord + verts[v].texCoord);
        quadrics[u].Add(quadrics[v]);
        parent[v] = u;
        ++vertVersion[u];
        ++vertVersion[v];

        for (std::uint32_t ti : vertTris[v]) {
            if (!tris[ti].alive) continue;
            for (int k = 0; k < 3; ++k) {
                tris[ti].v[k] = findRoot(tris[ti].v[k]);
            }
            if (tris[ti].v[0] == tris[ti].v[1] || tris[ti].v[1] == tris[ti].v[2] || tris[ti].v[0] == tris[ti].v[2]) {
                tris[ti].alive = false;
                --aliveTris;
            } else {
                vertTris[u].push_back(ti);
            }
        }
        vertTris[v].clear();

        // 重新评估与 u 相邻的边并入堆
        neighborRoots.clear();
        for (std::uint32_t ti : vertTris[u]) {
            if (!tris[ti].alive) continue;
            for (int k = 0; k < 3; ++k) {
                const std::uint32_t w = findRoot(tris[ti].v[k]);
                if (w != u) neighborRoots.push_back(w);
            }
        }
        std::sort(neighborRoots.begin(), neighborRoots.end());
        neighborRoots.erase(std::unique(neighborRoots.begin(), neighborRoots.end()), neighborRoots.end());
        for (std::uint32_t w : neighborRoots) {
            evalAndPushEdge(u, w, false);
        }
    }

    MeshData out;
    out.name = src.name + "_lod";
    std::vector<std::uint32_t> compactMap(verts.size(), 0xFFFFFFFFu);
    for (const auto& t : tris) {
        if (!t.alive) continue;
        for (int k = 0; k < 3; ++k) {
            const std::uint32_t r = findRoot(t.v[k]);
            if (compactMap[r] == 0xFFFFFFFFu) {
                compactMap[r] = static_cast<std::uint32_t>(out.vertices.size());
                out.vertices.push_back(verts[r]);
                out.vertices.back().normal = Vec3(0.0f);
            }
            out.indices.push_back(compactMap[r]);
        }
    }
    for (std::size_t i = 0; i + 2 < out.indices.size(); i += 3) {
        const Vec3& p0 = out.vertices[out.indices[i + 0]].position;
        const Vec3& p1 = out.vertices[out.indices[i + 1]].position;
        const Vec3& p2 = out.vertices[out.indices[i + 2]].position;
        const Vec3 fn = glm::cross(p1 - p0, p2 - p0);
        out.vertices[out.indices[i + 0]].normal += fn;
        out.vertices[out.indices[i + 1]].normal += fn;
        out.vertices[out.indices[i + 2]].normal += fn;
    }
    for (auto& v : out.vertices) {
        const float len = glm::length(v.normal);
        v.normal = (len > 1e-6f) ? (v.normal / len) : Vec3(0.0f, 1.0f, 0.0f);
    }
    out.RecomputeBounds();
    return out;
}

bool CookMeshToVmesh(const MeshData& src, const std::string& outPath, const std::vector<float>& lodRatios) {
    if (src.vertices.empty() || src.indices.empty() || lodRatios.empty()) return false;
    MeshData baseMesh = src;
    if (!baseMesh.bounds.valid) baseMesh.RecomputeBounds();

    std::vector<MeshData> lods;
    lods.reserve(lodRatios.size());
    for (float r : lodRatios) {
        lods.push_back(SimplifyMeshQem(baseMesh, r));
    }

    const Vec3 bMin = baseMesh.bounds.min;
    const Vec3 bExt = glm::max(baseMesh.bounds.max - baseMesh.bounds.min, Vec3(1e-4f));

    Vec2 uvMin(std::numeric_limits<float>::max());
    Vec2 uvMax(std::numeric_limits<float>::lowest());
    for (const auto& m : lods) {
        for (const auto& v : m.vertices) {
            uvMin = glm::min(uvMin, v.texCoord);
            uvMax = glm::max(uvMax, v.texCoord);
        }
    }
    if (uvMin.x > uvMax.x) { uvMin = Vec2(0.0f); uvMax = Vec2(1.0f); }
    const bool useUvBoundsV2 = (uvMin.x < 0.0f || uvMin.y < 0.0f || uvMax.x > 1.0f || uvMax.y > 1.0f);
    const Vec2 encUvMin = useUvBoundsV2 ? uvMin : Vec2(0.0f);
    const Vec2 encUvExt = useUvBoundsV2 ? glm::max(uvMax - uvMin, Vec2(1e-4f)) : Vec2(1.0f);

    std::vector<VmshLodDescDisk> descs(lods.size());
    std::vector<std::uint8_t> blob;
    for (std::size_t i = 0; i < lods.size(); ++i) {
        const auto& m = lods[i];
        descs[i].vertexCount = static_cast<std::uint32_t>(m.vertices.size());
        descs[i].indexCount = static_cast<std::uint32_t>(m.indices.size());
        descs[i].vertexOffset = blob.size();
        const std::size_t vBytes = m.vertices.size() * sizeof(VmshQuantizedVertex);
        const std::size_t iBytes = m.indices.size() * sizeof(std::uint32_t);
        const std::size_t base = blob.size();
        blob.resize(base + vBytes + iBytes);
        auto* qv = reinterpret_cast<VmshQuantizedVertex*>(blob.data() + base);
        for (std::size_t k = 0; k < m.vertices.size(); ++k) {
            const Vec3 rel = glm::clamp((m.vertices[k].position - bMin) / bExt, Vec3(0.0f), Vec3(1.0f));
            qv[k].pos[0] = static_cast<std::uint16_t>(std::lround(rel.x * 65535.0f));
            qv[k].pos[1] = static_cast<std::uint16_t>(std::lround(rel.y * 65535.0f));
            qv[k].pos[2] = static_cast<std::uint16_t>(std::lround(rel.z * 65535.0f));
            const auto oct = EncodeOctNormal(m.vertices[k].normal);
            qv[k].octNorm[0] = oct[0];
            qv[k].octNorm[1] = oct[1];
            const Vec2 uv = glm::clamp((m.vertices[k].texCoord - encUvMin) / encUvExt, Vec2(0.0f), Vec2(1.0f));
            qv[k].uv[0] = static_cast<std::uint16_t>(std::lround(uv.x * 65535.0f));
            qv[k].uv[1] = static_cast<std::uint16_t>(std::lround(uv.y * 65535.0f));
        }
        descs[i].indexOffset = base + vBytes;
        std::memcpy(blob.data() + descs[i].indexOffset, m.indices.data(), iBytes);
    }

    std::ofstream ofs(fs::u8path(outPath), std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    VmshHeaderDisk hdr;
    hdr.version = useUvBoundsV2 ? 2u : 1u;
    hdr.minBounds[0] = bMin.x; hdr.minBounds[1] = bMin.y; hdr.minBounds[2] = bMin.z;
    hdr.maxBounds[0] = baseMesh.bounds.max.x; hdr.maxBounds[1] = baseMesh.bounds.max.y; hdr.maxBounds[2] = baseMesh.bounds.max.z;
    hdr.lodCount = static_cast<std::uint32_t>(lods.size());
    ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    if (hdr.version == 2u) {
        const float uvRange[4] = {encUvMin.x, encUvMin.y, encUvExt.x, encUvExt.y};
        ofs.write(reinterpret_cast<const char*>(uvRange), sizeof(uvRange));
    }
    ofs.write(reinterpret_cast<const char*>(descs.data()), static_cast<std::streamsize>(descs.size() * sizeof(VmshLodDescDisk)));
    ofs.write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
    return ofs.good();
}

bool LoadVmeshLod(const std::string& path, std::uint32_t lodLevel, MeshData& outMesh, std::uint32_t* outTotalLods) {
    std::ifstream ifs(fs::u8path(path), std::ios::binary);
    if (!ifs.is_open()) return false;
    ifs.seekg(0, std::ios::end);
    const std::streamoff endOff = ifs.tellg();
    if (endOff <= static_cast<std::streamoff>(sizeof(VmshHeaderDisk))) return false;
    const std::uint64_t fileSize = static_cast<std::uint64_t>(endOff);
    ifs.seekg(0, std::ios::beg);

    VmshHeaderDisk hdr;
    ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!ifs.good() || hdr.magic != kVmshMagic || hdr.lodCount == 0 || hdr.lodCount > 16 ||
        (hdr.version != 1u && hdr.version != 2u)) {
        return false;
    }
    if (outTotalLods) *outTotalLods = hdr.lodCount;
    if (lodLevel >= hdr.lodCount) return false;

    Vec2 uvMin(0.0f);
    Vec2 uvExt(1.0f);
    std::uint64_t extraHdrBytes = 0u;
    if (hdr.version == 2u) {
        float uvRange[4]{0.0f, 0.0f, 1.0f, 1.0f};
        ifs.read(reinterpret_cast<char*>(uvRange), sizeof(uvRange));
        if (!ifs.good()) return false;
        uvMin = Vec2(uvRange[0], uvRange[1]);
        uvExt = Vec2(uvRange[2], uvRange[3]);
        extraHdrBytes = sizeof(uvRange);
    }

    const std::uint64_t dataStart = sizeof(VmshHeaderDisk) + extraHdrBytes +
                                    static_cast<std::uint64_t>(hdr.lodCount) * sizeof(VmshLodDescDisk);
    if (dataStart > fileSize) return false;
    const std::uint64_t payloadAvail = fileSize - dataStart;

    std::vector<VmshLodDescDisk> descs(hdr.lodCount);
    ifs.read(reinterpret_cast<char*>(descs.data()), static_cast<std::streamsize>(hdr.lodCount * sizeof(VmshLodDescDisk)));
    if (!ifs.good()) return false;

    const auto& d = descs[lodLevel];
    if (d.vertexCount == 0 || d.indexCount == 0 || d.vertexCount > 10000000u || d.indexCount > 30000000u) {
        return false;
    }
    const std::uint64_t vBytes = static_cast<std::uint64_t>(d.vertexCount) * sizeof(VmshQuantizedVertex);
    const std::uint64_t iBytes = static_cast<std::uint64_t>(d.indexCount) * sizeof(std::uint32_t);
    if (d.vertexOffset > payloadAvail || vBytes > payloadAvail - d.vertexOffset ||
        d.indexOffset > payloadAvail || iBytes > payloadAvail - d.indexOffset) {
        return false;
    }

    std::vector<VmshQuantizedVertex> qv(d.vertexCount);
    ifs.seekg(static_cast<std::streamoff>(dataStart + d.vertexOffset), std::ios::beg);
    ifs.read(reinterpret_cast<char*>(qv.data()), static_cast<std::streamsize>(vBytes));
    outMesh.indices.resize(d.indexCount);
    ifs.seekg(static_cast<std::streamoff>(dataStart + d.indexOffset), std::ios::beg);
    ifs.read(reinterpret_cast<char*>(outMesh.indices.data()), static_cast<std::streamsize>(iBytes));
    if (!ifs.good()) return false;
    for (std::uint32_t idx : outMesh.indices) {
        if (idx >= d.vertexCount) return false;
    }

    const Vec3 bMin(hdr.minBounds[0], hdr.minBounds[1], hdr.minBounds[2]);
    const Vec3 bMax(hdr.maxBounds[0], hdr.maxBounds[1], hdr.maxBounds[2]);
    const Vec3 bExt = bMax - bMin;
    outMesh.vertices.resize(d.vertexCount);
    for (std::uint32_t i = 0; i < d.vertexCount; ++i) {
        Vertex& dst = outMesh.vertices[i];
        dst.position = bMin + Vec3(
            static_cast<float>(qv[i].pos[0]) / 65535.0f,
            static_cast<float>(qv[i].pos[1]) / 65535.0f,
            static_cast<float>(qv[i].pos[2]) / 65535.0f
        ) * bExt;
        dst.normal = DecodeOctNormal(qv[i].octNorm);
        dst.texCoord = uvMin + Vec2(
            static_cast<float>(qv[i].uv[0]) / 65535.0f,
            static_cast<float>(qv[i].uv[1]) / 65535.0f
        ) * uvExt;
        dst.tangent = Vec4(1.0f, 0.0f, 0.0f, 1.0f);
        dst.color = Vec4(1.0f);
    }
    outMesh.RecomputeBounds();
    return true;
}

std::uint64_t AssetDependencyGraph::ComputeFileHash(const std::string& path) {
    std::ifstream ifs(fs::u8path(path), std::ios::binary);
    if (!ifs.is_open()) return 0;
    std::uint64_t h = 14695981039346656037ULL;
    char buf[4096];
    while (ifs.read(buf, sizeof(buf)) || ifs.gcount() > 0) {
        const std::streamsize n = ifs.gcount();
        for (std::streamsize i = 0; i < n; ++i) {
            h ^= static_cast<std::uint8_t>(buf[i]);
            h *= 1099511628211ULL;
        }
    }
    return h;
}

void AssetDependencyGraph::RegisterAsset(const std::string& sourcePath, const std::string& cookedPath) {
    auto& e = m_entries[sourcePath];
    e.sourcePath = sourcePath;
    e.cookedPath = cookedPath;
}

std::vector<std::string> AssetDependencyGraph::ComputeDirtySources() const {
    std::vector<std::string> dirty;
    for (const auto& [src, entry] : m_entries) {
        const std::uint64_t curHash = ComputeFileHash(src);
        if (curHash == 0 || curHash != entry.lastCookedHash || !FileSystem::Exists(entry.cookedPath)) {
            dirty.push_back(src);
        }
    }
    std::sort(dirty.begin(), dirty.end());
    return dirty;
}

void AssetDependencyGraph::MarkCooked(const std::string& sourcePath) {
    auto it = m_entries.find(sourcePath);
    if (it != m_entries.end()) {
        it->second.lastCookedHash = ComputeFileHash(sourcePath);
    }
}

void AssetDependencyGraph::InvalidateHotReloaded(AssetManager& assets, SceneRenderer* renderer) {
    for (const std::string& src : ComputeDirtySources()) {
        assets.InvalidatePath(src);
        if (renderer) {
            renderer->InvalidateTexture(src);
            renderer->InvalidateMesh(src);
        }
    }
}

bool AssetDependencyGraph::SaveJson(const std::string& path) const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& [_, e] : m_entries) {
        arr.push_back({{"source", e.sourcePath}, {"cooked", e.cookedPath}, {"hash", e.lastCookedHash}});
    }
    nlohmann::json root{{"version", 1}, {"entries", std::move(arr)}};
    std::ofstream ofs(fs::u8path(path), std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << root.dump(2);
    return ofs.good();
}

bool AssetDependencyGraph::LoadJson(const std::string& path) {
    std::ifstream ifs(fs::u8path(path));
    if (!ifs.is_open()) return false;
    try {
        nlohmann::json root;
        ifs >> root;
        if (!root.contains("entries") || !root["entries"].is_array()) return false;
        m_entries.clear();
        for (const auto& item : root["entries"]) {
            Entry e;
            e.sourcePath = item.value("source", "");
            e.cookedPath = item.value("cooked", "");
            e.lastCookedHash = item.value("hash", 0ULL);
            if (!e.sourcePath.empty()) m_entries[e.sourcePath] = std::move(e);
        }
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace vipterra
