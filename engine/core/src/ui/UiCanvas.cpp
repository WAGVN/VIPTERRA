/**
 * @file UiCanvas.cpp
 * @brief 运行期零 ImGui 依赖的 2D HUD / UI 批处理画布与内置点阵字体实现
 */

#include "vipterra/ui/UiCanvas.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/renderer/SceneRenderer.h"

#include <nlohmann/json.hpp>
#include <stb_truetype.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace vipterra {
namespace {

constexpr const char* kBuiltinFontId = "__builtin_8x8";
constexpr const char* kBuiltinFontTexKey = "ui://builtin_font_8x8";

// 紧凑 8x8 ASCII 位图字体表（覆盖 0x20..0x7E 全部可打印字符，每字符 8 字节）
// 采用标准 5x7 字模居中填充于 8x8 单元格，确保零外部依赖仍清晰可读
struct Glyph5x7 {
    std::uint8_t rows[7];
};

const Glyph5x7& LookupAscii5x7(char c) {
    static const Glyph5x7 kBlank{{0,0,0,0,0,0,0}};
    static const Glyph5x7 kFallback{{0x1F,0x11,0x11,0x11,0x11,0x11,0x1F}};
    switch (c) {
        case ' ': return kBlank;
        case '!': { static const Glyph5x7 g{{0x04,0x04,0x04,0x04,0x04,0x00,0x04}}; return g; }
        case '"': { static const Glyph5x7 g{{0x0A,0x0A,0x00,0x00,0x00,0x00,0x00}}; return g; }
        case '#': { static const Glyph5x7 g{{0x0A,0x1F,0x0A,0x0A,0x1F,0x0A,0x00}}; return g; }
        case '%': { static const Glyph5x7 g{{0x19,0x1A,0x04,0x04,0x0B,0x13,0x00}}; return g; }
        case '+': { static const Glyph5x7 g{{0x00,0x04,0x04,0x1F,0x04,0x04,0x00}}; return g; }
        case ',': { static const Glyph5x7 g{{0x00,0x00,0x00,0x00,0x04,0x04,0x08}}; return g; }
        case '-': { static const Glyph5x7 g{{0x00,0x00,0x00,0x1F,0x00,0x00,0x00}}; return g; }
        case '.': { static const Glyph5x7 g{{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}}; return g; }
        case '/': { static const Glyph5x7 g{{0x01,0x02,0x04,0x04,0x08,0x10,0x00}}; return g; }
        case ':': { static const Glyph5x7 g{{0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}}; return g; }
        case '(': { static const Glyph5x7 g{{0x02,0x04,0x08,0x08,0x08,0x04,0x02}}; return g; }
        case ')': { static const Glyph5x7 g{{0x08,0x04,0x02,0x02,0x02,0x04,0x08}}; return g; }
        case '<': { static const Glyph5x7 g{{0x02,0x04,0x08,0x10,0x08,0x04,0x02}}; return g; }
        case '>': { static const Glyph5x7 g{{0x08,0x04,0x02,0x01,0x02,0x04,0x08}}; return g; }
        case '?': { static const Glyph5x7 g{{0x0E,0x11,0x01,0x02,0x04,0x00,0x04}}; return g; }
        case '|': { static const Glyph5x7 g{{0x04,0x04,0x04,0x04,0x04,0x04,0x04}}; return g; }
        case '=': { static const Glyph5x7 g{{0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}}; return g; }
        case '[': { static const Glyph5x7 g{{0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}}; return g; }
        case ']': { static const Glyph5x7 g{{0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}}; return g; }
        case '_': { static const Glyph5x7 g{{0x00,0x00,0x00,0x00,0x00,0x00,0x1F}}; return g; }
        case '0': { static const Glyph5x7 g{{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}}; return g; }
        case '1': { static const Glyph5x7 g{{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}}; return g; }
        case '2': { static const Glyph5x7 g{{0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}}; return g; }
        case '3': { static const Glyph5x7 g{{0x1F,0x01,0x02,0x0E,0x01,0x11,0x0E}}; return g; }
        case '4': { static const Glyph5x7 g{{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}}; return g; }
        case '5': { static const Glyph5x7 g{{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}}; return g; }
        case '6': { static const Glyph5x7 g{{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}}; return g; }
        case '7': { static const Glyph5x7 g{{0x1F,0x01,0x02,0x04,0x08,0x08,0x08}}; return g; }
        case '8': { static const Glyph5x7 g{{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}}; return g; }
        case '9': { static const Glyph5x7 g{{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}}; return g; }
        case 'A': case 'a': { static const Glyph5x7 g{{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}}; return g; }
        case 'B': case 'b': { static const Glyph5x7 g{{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}}; return g; }
        case 'C': case 'c': { static const Glyph5x7 g{{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}}; return g; }
        case 'D': case 'd': { static const Glyph5x7 g{{0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}}; return g; }
        case 'E': case 'e': { static const Glyph5x7 g{{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}}; return g; }
        case 'F': case 'f': { static const Glyph5x7 g{{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}}; return g; }
        case 'G': case 'g': { static const Glyph5x7 g{{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}}; return g; }
        case 'H': case 'h': { static const Glyph5x7 g{{0x11,0x11,0x11,0x1F,0x11,0x11,0x11}}; return g; }
        case 'I': case 'i': { static const Glyph5x7 g{{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}}; return g; }
        case 'J': case 'j': { static const Glyph5x7 g{{0x07,0x02,0x02,0x02,0x12,0x12,0x0C}}; return g; }
        case 'K': case 'k': { static const Glyph5x7 g{{0x11,0x12,0x14,0x18,0x14,0x12,0x11}}; return g; }
        case 'L': case 'l': { static const Glyph5x7 g{{0x10,0x10,0x10,0x10,0x10,0x10,0x1F}}; return g; }
        case 'M': case 'm': { static const Glyph5x7 g{{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}}; return g; }
        case 'N': case 'n': { static const Glyph5x7 g{{0x11,0x19,0x15,0x13,0x11,0x11,0x11}}; return g; }
        case 'O': case 'o': { static const Glyph5x7 g{{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}}; return g; }
        case 'P': case 'p': { static const Glyph5x7 g{{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}}; return g; }
        case 'Q': case 'q': { static const Glyph5x7 g{{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}}; return g; }
        case 'R': case 'r': { static const Glyph5x7 g{{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}}; return g; }
        case 'S': case 's': { static const Glyph5x7 g{{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}}; return g; }
        case 'T': case 't': { static const Glyph5x7 g{{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}}; return g; }
        case 'U': case 'u': { static const Glyph5x7 g{{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}}; return g; }
        case 'V': case 'v': { static const Glyph5x7 g{{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}}; return g; }
        case 'W': case 'w': { static const Glyph5x7 g{{0x11,0x11,0x11,0x15,0x15,0x1B,0x11}}; return g; }
        case 'X': case 'x': { static const Glyph5x7 g{{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}}; return g; }
        case 'Y': case 'y': { static const Glyph5x7 g{{0x11,0x11,0x0A,0x04,0x04,0x04,0x04}}; return g; }
        case 'Z': case 'z': { static const Glyph5x7 g{{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}}; return g; }
        default: return kFallback;
    }
}

std::uint32_t NextUtf8Codepoint(const std::string& s, std::size_t& idx) {
    const unsigned char b0 = static_cast<unsigned char>(s[idx]);
    if (b0 < 0x80) { ++idx; return b0; }
    if (b0 >= 0xC2 && b0 <= 0xDF && idx + 1 < s.size()) {
        const unsigned char b1 = static_cast<unsigned char>(s[idx + 1]);
        if ((b1 & 0xC0) == 0x80) {
            idx += 2;
            return ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
        }
    } else if (b0 >= 0xE0 && b0 <= 0xEF && idx + 2 < s.size()) {
        const unsigned char b1 = static_cast<unsigned char>(s[idx + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[idx + 2]);
        const bool validSecond = (b1 & 0xC0) == 0x80 &&
                                 !(b0 == 0xE0 && b1 < 0xA0) &&
                                 !(b0 == 0xED && b1 > 0x9F);
        if (validSecond && (b2 & 0xC0) == 0x80) {
            idx += 3;
            return ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
        }
    } else if (b0 >= 0xF0 && b0 <= 0xF4 && idx + 3 < s.size()) {
        const unsigned char b1 = static_cast<unsigned char>(s[idx + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[idx + 2]);
        const unsigned char b3 = static_cast<unsigned char>(s[idx + 3]);
        const bool validSecond = (b1 & 0xC0) == 0x80 &&
                                 !(b0 == 0xF0 && b1 < 0x90) &&
                                 !(b0 == 0xF4 && b1 > 0x8F);
        if (validSecond && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
            idx += 4;
            return ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                   ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
        }
    }
    ++idx;
    return '?';
}

} // namespace

struct DynamicTtfFont {
    std::string fontId;
    std::string textureKey;
    std::vector<std::uint8_t> ttfBytes;
    stbtt_fontinfo info{};
    float bakedPixelHeight = 28.0f;
    float scalePx = 1.0f;
    float baselineOffset = 22.0f;

    int atlasWidth = 1024;
    int atlasHeight = 1024;
    // 单通道 R8 透明字形图集（相比 RGBA8 节省 75% CPU/GPU 内存与上传带宽）
    std::vector<std::uint8_t> atlasAlpha;
    std::vector<std::uint8_t> glyphScratch;
    int penX = 2;
    int penY = 2;
    int rowHeight = 0;
    bool dirty = false;
    bool valid = false;

    bool EnsureGlyph(std::uint32_t cp, BitmapFont& outFont, bool* outResized = nullptr) {
        if (!valid) return false;
        if (outFont.glyphs.find(cp) != outFont.glyphs.end()) return true;

        const int glyphIdx = stbtt_FindGlyphIndex(&info, static_cast<int>(cp));
        if (glyphIdx == 0 && cp != '?') {
            return false;
        }

        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&info, static_cast<int>(cp), &adv, &lsb);

        int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
        stbtt_GetCodepointBitmapBox(&info, static_cast<int>(cp), scalePx, scalePx, &ix0, &iy0, &ix1, &iy1);
        const int gw = std::max(0, ix1 - ix0);
        const int gh = std::max(0, iy1 - iy0);

        BitmapGlyph g;
        g.xAdvance = static_cast<float>(adv) * scalePx;
        g.xOffset = static_cast<float>(ix0);
        g.yOffset = baselineOffset + static_cast<float>(iy0);

        if (gw > 0 && gh > 0 && cp != ' ') {
            constexpr int kPad = 2;
            if (penX + gw + kPad >= atlasWidth) {
                penX = 2;
                penY += rowHeight + kPad;
                rowHeight = 0;
            }
            if (penY + gh + kPad >= atlasHeight) {
                if (atlasWidth < 2048 && atlasHeight < 2048) {
                    const int oldW = atlasWidth;
                    const int oldH = atlasHeight;
                    const int newW = 2048;
                    const int newH = 2048;
                    std::vector<std::uint8_t> grown(static_cast<std::size_t>(newW) * newH, 0u);
                    for (int row = 0; row < oldH; ++row) {
                        std::memcpy(
                            grown.data() + static_cast<std::size_t>(row) * newW,
                            atlasAlpha.data() + static_cast<std::size_t>(row) * oldW,
                            static_cast<std::size_t>(oldW)
                        );
                    }
                    atlasAlpha = std::move(grown);
                    atlasWidth = newW;
                    atlasHeight = newH;
                    outFont.texWidth = newW;
                    outFont.texHeight = newH;
                    penX = 2;
                    penY = oldH + 2;
                    rowHeight = 0;
                    dirty = true;
                    if (outResized) *outResized = true;
                } else {
                    return false;
                }
            }

            if (penX + gw + kPad > atlasWidth || penY + gh + kPad > atlasHeight) {
                return false;
            }

            const std::size_t needBytes = static_cast<std::size_t>(gw) * gh;
            if (glyphScratch.size() < needBytes) glyphScratch.resize(needBytes);
            std::fill_n(glyphScratch.data(), needBytes, static_cast<std::uint8_t>(0u));
            stbtt_MakeCodepointBitmap(&info, glyphScratch.data(), gw, gh, gw, scalePx, scalePx, static_cast<int>(cp));

            for (int row = 0; row < gh; ++row) {
                std::memcpy(
                    atlasAlpha.data() + static_cast<std::size_t>(penY + row) * atlasWidth + penX,
                    glyphScratch.data() + static_cast<std::size_t>(row) * gw,
                    static_cast<std::size_t>(gw)
                );
            }

            g.x = static_cast<float>(penX);
            g.y = static_cast<float>(penY);
            g.w = static_cast<float>(gw);
            g.h = static_cast<float>(gh);
            penX += gw + kPad;
            rowHeight = std::max(rowHeight, gh);
            dirty = true;
        }

        outFont.glyphs[cp] = g;
        return true;
    }

    float MeasureAdvance(std::uint32_t cp) const {
        if (!valid) return bakedPixelHeight * 0.5f;
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&info, static_cast<int>(cp), &adv, &lsb);
        return static_cast<float>(adv) * scalePx;
    }
};

UiCanvas::UiCanvas() {
    InitBuiltinFont();
}

void UiCanvas::InitBuiltinFont() {
    BitmapFont font;
    font.textureKey = kBuiltinFontTexKey;
    font.texWidth = 128;
    font.texHeight = 48;
    font.lineHeight = 8.0f;
    font.nearestFilter = true;

    for (std::uint32_t cp = 0x20; cp <= 0x7E; ++cp) {
        const int cell = static_cast<int>(cp - 0x20);
        const int col = cell % 16;
        const int row = cell / 16;
        BitmapGlyph g;
        g.x = static_cast<float>(col * 8);
        g.y = static_cast<float>(row * 8);
        g.w = 8.0f;
        g.h = 8.0f;
        g.xOffset = 0.0f;
        g.yOffset = 0.0f;
        g.xAdvance = 7.0f;
        font.glyphs[cp] = g;
    }
    m_fonts[kBuiltinFontId] = std::move(font);
}

void UiCanvas::EnsureBuiltinFontRegistered(AssetManager& assets) {
    if (m_builtinTextureUploaded) return;
    ImageDataRGBA8 img;
    img.width = 128;
    img.height = 48;
    img.srgb = false;
    img.pixels.assign(static_cast<std::size_t>(img.width) * img.height * 4, 0u);

    for (std::uint32_t cp = 0x20; cp <= 0x7E; ++cp) {
        const int cell = static_cast<int>(cp - 0x20);
        const int ox = (cell % 16) * 8 + 1;
        const int oy = (cell / 16) * 8;
        const auto& bmp = LookupAscii5x7(static_cast<char>(cp));
        for (int r = 0; r < 7; ++r) {
            for (int c = 0; c < 5; ++c) {
                if (bmp.rows[r] & (1u << (4 - c))) {
                    const std::size_t p = (static_cast<std::size_t>(oy + r) * img.width + (ox + c)) * 4;
                    img.pixels[p + 0] = 255;
                    img.pixels[p + 1] = 255;
                    img.pixels[p + 2] = 255;
                    img.pixels[p + 3] = 255;
                }
            }
        }
    }
    assets.RegisterTexture(kBuiltinFontTexKey, std::move(img));
    m_builtinTextureUploaded = true;
}

bool UiCanvas::LoadBitmapFont(const std::string& fontId, const std::string& jsonPath, AssetManager& assets) {
    std::string text;
    if (!FileSystem::ReadTextFile(FileSystem::ResolveAssetPath(jsonPath), text)) {
        VIPTERRA_LOG_ERROR("UiCanvas", "Failed to read BMFont JSON: ", jsonPath);
        return false;
    }
    try {
        const nlohmann::json j = nlohmann::json::parse(text);
        BitmapFont font;
        font.textureKey = j.value("texture", "");
        font.lineHeight = j.value("lineHeight", 16.0f);
        font.nearestFilter = j.value("nearestFilter", false);

        if (!font.textureKey.empty()) {
            const auto tex = assets.GetTexture(font.textureKey, true);
            if (tex && tex->IsValid()) {
                font.texWidth = tex->width;
                font.texHeight = tex->height;
            }
        }
        font.texWidth = std::max(1, j.value("texWidth", font.texWidth));
        font.texHeight = std::max(1, j.value("texHeight", font.texHeight));

        if (j.contains("glyphs") && j["glyphs"].is_object()) {
            for (const auto& [keyStr, val] : j["glyphs"].items()) {
                const std::uint32_t cp = static_cast<std::uint32_t>(std::stoul(keyStr));
                BitmapGlyph g;
                g.x = val.value("x", 0.0f);
                g.y = val.value("y", 0.0f);
                g.w = val.value("w", 0.0f);
                g.h = val.value("h", 0.0f);
                g.xOffset = val.value("xOffset", 0.0f);
                g.yOffset = val.value("yOffset", 0.0f);
                g.xAdvance = val.value("xAdvance", g.w);
                font.glyphs[cp] = g;
            }
        }
        m_ttfFonts.erase(fontId);
        m_measureCache.clear();
        m_fonts[fontId] = std::move(font);
        return true;
    } catch (const std::exception& ex) {
        VIPTERRA_LOG_ERROR("UiCanvas", "Failed to parse BMFont JSON: ", ex.what());
        return false;
    }
}

bool UiCanvas::LoadTrueTypeFont(const std::string& fontId, const std::string& fontPath, float bakedPixelHeight, int fontIndex) {
    if (fontId.empty() || fontPath.empty()) return false;
    const std::string resolved = FileSystem::ResolveAssetPath(fontPath);

    auto ttf = std::make_shared<DynamicTtfFont>();
    if (!FileSystem::ReadBinaryFile(resolved, ttf->ttfBytes) || ttf->ttfBytes.empty()) {
        VIPTERRA_LOG_WARN("UiCanvas", "Failed to read TTF/TTC font: ", fontPath);
        return false;
    }

    const int offset = stbtt_GetFontOffsetForIndex(ttf->ttfBytes.data(), std::max(0, fontIndex));
    if (offset < 0 || !stbtt_InitFont(&ttf->info, ttf->ttfBytes.data(), offset)) {
        VIPTERRA_LOG_WARN("UiCanvas", "Invalid TrueType font data: ", fontPath);
        return false;
    }

    ttf->fontId = fontId;
    ttf->textureKey = "ui://ttf_" + fontId;
    ttf->bakedPixelHeight = std::clamp(bakedPixelHeight, 10.0f, 96.0f);
    ttf->scalePx = stbtt_ScaleForPixelHeight(&ttf->info, ttf->bakedPixelHeight);

    int ascent = 0, descent = 0, lineGap = 0;
    stbtt_GetFontVMetrics(&ttf->info, &ascent, &descent, &lineGap);
    ttf->baselineOffset = static_cast<float>(ascent) * ttf->scalePx;
    ttf->atlasAlpha.assign(static_cast<std::size_t>(ttf->atlasWidth) * ttf->atlasHeight, 0u);
    ttf->valid = true;

    BitmapFont font;
    font.textureKey = ttf->textureKey;
    font.texWidth = ttf->atlasWidth;
    font.texHeight = ttf->atlasHeight;
    font.lineHeight = ttf->bakedPixelHeight;
    font.nearestFilter = false;
    font.alphaOnly = true;

    for (std::uint32_t cp = 0x20; cp <= 0x7E; ++cp) {
        ttf->EnsureGlyph(cp, font);
    }
    ttf->dirty = true;

    m_fonts[fontId] = std::move(font);
    m_ttfFonts[fontId] = std::move(ttf);
    m_measureCache.clear();
    return true;
}

bool UiCanvas::LoadSystemCjkFont(const std::string& fontId, float bakedPixelHeight) {
#if defined(_WIN32)
    static const char* kCandidates[] = {
        "C:/Windows/Fonts/msyh.ttc",
        "C:/Windows/Fonts/msyhbd.ttc",
        "C:/Windows/Fonts/simhei.ttf",
        "C:/Windows/Fonts/simsun.ttc",
        "C:/Windows/Fonts/segoeui.ttf"
    };
#elif defined(__APPLE__)
    static const char* kCandidates[] = {
        "/System/Library/Fonts/PingFang.ttc",
        "/System/Library/Fonts/STHeiti Medium.ttc",
        "/System/Library/Fonts/Helvetica.ttc"
    };
#else
    static const char* kCandidates[] = {
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
    };
#endif
    for (const char* path : kCandidates) {
        if (FileSystem::Exists(path) && LoadTrueTypeFont(fontId, path, bakedPixelHeight, 0)) {
            return true;
        }
    }
    VIPTERRA_LOG_WARN("UiCanvas", "No system CJK TrueType font found for fontId=", fontId);
    return false;
}

void UiCanvas::SetDefaultFont(const std::string& fontId) {
    if (fontId.empty() || m_fonts.count(fontId)) {
        m_defaultFontId = fontId;
        m_measureCache.clear();
    }
}

void UiCanvas::SyncDynamicFonts(AssetManager& assets, SceneRenderer* renderer) {
    for (auto& kv : m_ttfFonts) {
        auto& ttf = kv.second;
        if (!ttf || !ttf->valid || !ttf->dirty) continue;

        if (renderer) {
            // 直传 R8 单通道字形图集并原地更新 GPU 纹理，避免重新绑定或 RGBA 膨胀
            renderer->UpdateAlpha8TextureInPlace(
                ttf->textureKey, ttf->atlasWidth, ttf->atlasHeight, ttf->atlasAlpha.data()
            );
        } else {
            ImageDataRGBA8 img;
            img.width = ttf->atlasWidth;
            img.height = ttf->atlasHeight;
            img.srgb = false;
            img.pixels.resize(static_cast<std::size_t>(img.width) * img.height * 4u);
            for (std::size_t i = 0; i < ttf->atlasAlpha.size(); ++i) {
                img.pixels[i * 4u + 0u] = 255u;
                img.pixels[i * 4u + 1u] = 255u;
                img.pixels[i * 4u + 2u] = 255u;
                img.pixels[i * 4u + 3u] = ttf->atlasAlpha[i];
            }
            assets.RegisterTexture(ttf->textureKey, std::move(img));
        }
        ttf->dirty = false;
    }
}

void UiCanvas::BeginFrame(float screenWidth, float screenHeight) {
    m_screenWidth = std::max(1.0f, screenWidth);
    m_screenHeight = std::max(1.0f, screenHeight);
    m_flatVertices.clear();
    m_ranges.clear();
    m_batches.clear();
    m_batchesDirty = true;
    m_clipStack.clear();
    m_clipStack.push_back(Vec4(0.0f, 0.0f, m_screenWidth, m_screenHeight));
}

const std::vector<UiDrawBatch>& UiCanvas::GetBatches() const {
    if (m_batchesDirty) {
        m_batches.clear();
        m_batches.reserve(m_ranges.size());
        for (const auto& r : m_ranges) {
            UiDrawBatch b;
            b.textureKey = r.textureKey;
            b.nearestFilter = r.nearestFilter;
            b.alphaOnly = r.alphaOnly;
            b.clipRect = r.clipRect;
            b.vertices.assign(
                m_flatVertices.begin() + r.firstVertex,
                m_flatVertices.begin() + r.firstVertex + r.vertexCount
            );
            m_batches.push_back(std::move(b));
        }
        m_batchesDirty = false;
    }
    return m_batches;
}

void UiCanvas::PushClipRect(const Vec4& xywh) {
    Vec4 cur = m_clipStack.empty() ? Vec4(0.0f, 0.0f, m_screenWidth, m_screenHeight) : m_clipStack.back();
    const float x0 = std::max(cur.x, xywh.x);
    const float y0 = std::max(cur.y, xywh.y);
    const float x1 = std::min(cur.x + cur.z, xywh.x + xywh.z);
    const float y1 = std::min(cur.y + cur.w, xywh.y + xywh.w);
    m_clipStack.push_back(Vec4(x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)));
}

void UiCanvas::PopClipRect() {
    if (m_clipStack.size() > 1) {
        m_clipStack.pop_back();
    }
}

void UiCanvas::AppendQuad(
    const std::string& textureKey,
    bool nearest,
    bool alphaOnly,
    const Vec2& p0, const Vec2& p1, const Vec2& p2, const Vec2& p3,
    const Vec2& uv0, const Vec2& uv1, const Vec2& uv2, const Vec2& uv3,
    const Vec4& color
) {
    const Vec4 clip = m_clipStack.empty() ? Vec4(0.0f, 0.0f, m_screenWidth, m_screenHeight) : m_clipStack.back();
    if (m_ranges.empty() ||
        m_ranges.back().textureKey != textureKey ||
        m_ranges.back().nearestFilter != nearest ||
        m_ranges.back().alphaOnly != alphaOnly ||
        m_ranges.back().clipRect != clip) {
        UiDrawRange r;
        r.textureKey = textureKey;
        r.nearestFilter = nearest;
        r.alphaOnly = alphaOnly;
        r.clipRect = clip;
        r.firstVertex = static_cast<std::uint32_t>(m_flatVertices.size());
        r.vertexCount = 0;
        m_ranges.push_back(std::move(r));
    }
    m_flatVertices.push_back({p0, uv0, color});
    m_flatVertices.push_back({p1, uv1, color});
    m_flatVertices.push_back({p2, uv2, color});
    m_flatVertices.push_back({p0, uv0, color});
    m_flatVertices.push_back({p2, uv2, color});
    m_flatVertices.push_back({p3, uv3, color});
    m_ranges.back().vertexCount += 6;
    m_batchesDirty = true;
}

void UiCanvas::AppendTriangle(
    const std::string& textureKey,
    bool nearest,
    bool alphaOnly,
    const Vec2& p0, const Vec2& p1, const Vec2& p2,
    const Vec2& uv0, const Vec2& uv1, const Vec2& uv2,
    const Vec4& color
) {
    const Vec4 clip = m_clipStack.empty() ? Vec4(0.0f, 0.0f, m_screenWidth, m_screenHeight) : m_clipStack.back();
    if (m_ranges.empty() ||
        m_ranges.back().textureKey != textureKey ||
        m_ranges.back().nearestFilter != nearest ||
        m_ranges.back().alphaOnly != alphaOnly ||
        m_ranges.back().clipRect != clip) {
        UiDrawRange r;
        r.textureKey = textureKey;
        r.nearestFilter = nearest;
        r.alphaOnly = alphaOnly;
        r.clipRect = clip;
        r.firstVertex = static_cast<std::uint32_t>(m_flatVertices.size());
        r.vertexCount = 0;
        m_ranges.push_back(std::move(r));
    }
    m_flatVertices.push_back({p0, uv0, color});
    m_flatVertices.push_back({p1, uv1, color});
    m_flatVertices.push_back({p2, uv2, color});
    m_ranges.back().vertexCount += 3;
    m_batchesDirty = true;
}

void UiCanvas::DrawRect(const Vec2& pos, const Vec2& size, const Vec4& color) {
    AppendQuad(
        "", false, false,
        pos, Vec2(pos.x + size.x, pos.y), Vec2(pos.x + size.x, pos.y + size.y), Vec2(pos.x, pos.y + size.y),
        {0, 0}, {1, 0}, {1, 1}, {0, 1}, color
    );
}

void UiCanvas::DrawRectOutline(const Vec2& pos, const Vec2& size, float thickness, const Vec4& color) {
    const float t = std::max(1.0f, thickness);
    DrawRect(pos, Vec2(size.x, t), color);
    DrawRect(Vec2(pos.x, pos.y + size.y - t), Vec2(size.x, t), color);
    DrawRect(Vec2(pos.x, pos.y + t), Vec2(t, std::max(0.0f, size.y - 2.0f * t)), color);
    DrawRect(Vec2(pos.x + size.x - t, pos.y + t), Vec2(t, std::max(0.0f, size.y - 2.0f * t)), color);
}

void UiCanvas::DrawTexture(
    const std::string& textureKey,
    const Vec2& pos,
    const Vec2& size,
    const Vec2& uvMin,
    const Vec2& uvMax,
    const Vec4& tint,
    float rotationRad,
    bool nearest
) {
    const Vec2 center = pos + size * 0.5f;
    const Vec2 hs = size * 0.5f;
    const float c = std::cos(rotationRad);
    const float s = std::sin(rotationRad);
    auto rot = [&](float lx, float ly) {
        return center + Vec2(lx * c - ly * s, lx * s + ly * c);
    };
    AppendQuad(
        textureKey, nearest, false,
        rot(-hs.x, -hs.y), rot(hs.x, -hs.y), rot(hs.x, hs.y), rot(-hs.x, hs.y),
        Vec2(uvMin.x, uvMin.y), Vec2(uvMax.x, uvMin.y), Vec2(uvMax.x, uvMax.y), Vec2(uvMin.x, uvMax.y),
        tint
    );
}

void UiCanvas::DrawNineSlice(
    const std::string& textureKey,
    const Vec2& pos,
    const Vec2& size,
    const Vec4& borderUvLTRB,
    const Vec4& tint,
    bool nearest
) {
    const float uL = std::clamp(borderUvLTRB.x, 0.0f, 0.49f);
    const float uR = std::clamp(borderUvLTRB.z, 0.0f, 0.49f);
    const float vT = std::clamp(borderUvLTRB.y, 0.0f, 0.49f);
    const float vB = std::clamp(borderUvLTRB.w, 0.0f, 0.49f);

    const float u0 = 0.0f;
    const float u1 = uL;
    const float u2 = std::max(u1, 1.0f - uR);
    const float u3 = 1.0f;

    const float v0 = 0.0f;
    const float v1 = vT;
    const float v2 = std::max(v1, 1.0f - vB);
    const float v3 = 1.0f;

    const float wPos = std::max(0.0f, size.x);
    const float hPos = std::max(0.0f, size.y);
    const float bL = (uL > 1e-5f) ? std::min(wPos * 0.45f, std::max(4.0f, wPos * uL)) : 0.0f;
    const float bR = (uR > 1e-5f) ? std::min(wPos * 0.45f, std::max(4.0f, wPos * uR)) : 0.0f;
    const float bT = (vT > 1e-5f) ? std::min(hPos * 0.45f, std::max(4.0f, hPos * vT)) : 0.0f;
    const float bB = (vB > 1e-5f) ? std::min(hPos * 0.45f, std::max(4.0f, hPos * vB)) : 0.0f;

    const float xs[4] = { pos.x, pos.x + bL, pos.x + wPos - bR, pos.x + wPos };
    const float ys[4] = { pos.y, pos.y + bT, pos.y + hPos - bB, pos.y + hPos };
    const float us[4] = { u0, u1, u2, u3 };
    const float vs[4] = { v0, v1, v2, v3 };

    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            if (xs[col + 1] <= xs[col] || ys[row + 1] <= ys[row]) continue;
            AppendQuad(
                textureKey, nearest, false,
                Vec2(xs[col], ys[row]), Vec2(xs[col + 1], ys[row]),
                Vec2(xs[col + 1], ys[row + 1]), Vec2(xs[col], ys[row + 1]),
                Vec2(us[col], vs[row]), Vec2(us[col + 1], vs[row]),
                Vec2(us[col + 1], vs[row + 1]), Vec2(us[col], vs[row + 1]),
                tint
            );
        }
    }
}

void UiCanvas::DrawProgressBar(
    const Vec2& pos,
    const Vec2& size,
    float fraction01,
    const Vec4& fgColor,
    const Vec4& bgColor,
    const Vec4& borderColor
) {
    const float f = std::clamp(fraction01, 0.0f, 1.0f);
    DrawRect(pos, size, bgColor);
    if (f > 0.001f) {
        DrawRect(pos + Vec2(2.0f, 2.0f), Vec2(std::max(0.0f, (size.x - 4.0f) * f), std::max(0.0f, size.y - 4.0f)), fgColor);
    }
    if (borderColor.a > 0.01f) {
        DrawRectOutline(pos, size, 1.5f, borderColor);
    }
}

void UiCanvas::DrawCrosshair(
    const Vec2& center,
    float gap,
    float lineLength,
    float thickness,
    const Vec4& color,
    bool centerDot
) {
    const float t = std::max(1.0f, thickness);
    const float ht = t * 0.5f;
    // 左、右、上、下四段动态准星线
    DrawRect(Vec2(center.x - gap - lineLength, center.y - ht), Vec2(lineLength, t), color);
    DrawRect(Vec2(center.x + gap, center.y - ht), Vec2(lineLength, t), color);
    DrawRect(Vec2(center.x - ht, center.y - gap - lineLength), Vec2(t, lineLength), color);
    DrawRect(Vec2(center.x - ht, center.y + gap), Vec2(t, lineLength), color);
    if (centerDot) {
        DrawRect(Vec2(center.x - ht, center.y - ht), Vec2(t, t), color);
    }
}

void UiCanvas::DrawRadialFill(
    const Vec2& center,
    float innerRadius,
    float outerRadius,
    float fillFraction01,
    float startAngleRad,
    const Vec4& color,
    int segments
) {
    const float frac = std::clamp(fillFraction01, 0.0f, 1.0f);
    if (frac <= 1e-4f || outerRadius <= 0.5f) return;
    const float rIn = std::max(0.0f, std::min(innerRadius, outerRadius - 0.5f));
    const int segs = std::clamp(segments, 6, 128);
    const float twoPi = 6.28318530718f;
    const float totalAngle = twoPi * frac;
    const int activeSegs = std::max(1, static_cast<int>(std::ceil(static_cast<float>(segs) * frac)));

    for (int i = 0; i < activeSegs; ++i) {
        const float a0 = startAngleRad + totalAngle * (static_cast<float>(i) / static_cast<float>(activeSegs));
        const float a1 = startAngleRad + totalAngle * (static_cast<float>(i + 1) / static_cast<float>(activeSegs));
        const Vec2 dir0(std::cos(a0), std::sin(a0));
        const Vec2 dir1(std::cos(a1), std::sin(a1));
        const Vec2 o0 = center + dir0 * outerRadius;
        const Vec2 o1 = center + dir1 * outerRadius;
        if (rIn <= 0.1f) {
            AppendTriangle("", false, false, center, o0, o1, {0.5f, 0.5f}, {1, 0}, {1, 1}, color);
        } else {
            const Vec2 i0 = center + dir0 * rIn;
            const Vec2 i1 = center + dir1 * rIn;
            AppendQuad("", false, false, i0, o0, o1, i1, {0, 0}, {1, 0}, {1, 1}, {0, 1}, color);
        }
    }
}

void UiCanvas::DrawCircleOutline(
    const Vec2& center,
    float radius,
    float thickness,
    const Vec4& color,
    int segments
) {
    const float t = std::max(1.0f, thickness);
    const float rIn = std::max(0.0f, radius - t * 0.5f);
    const float rOut = radius + t * 0.5f;
    DrawRadialFill(center, rIn, rOut, 1.0f, 0.0f, color, segments);
}

bool UiCanvas::WorldToScreen(
    const Vec3& worldPos,
    const Mat4& viewProj,
    float screenWidth,
    float screenHeight,
    Vec2& outScreenPos
) noexcept {
    const Vec4 clip = viewProj * Vec4(worldPos, 1.0f);
    if (!std::isfinite(clip.x) || !std::isfinite(clip.y) ||
        !std::isfinite(clip.z) || !std::isfinite(clip.w) || clip.w <= 1e-5f) {
        return false;
    }
    const Vec3 ndc = Vec3(clip) / clip.w;
    if (!std::isfinite(ndc.x) || !std::isfinite(ndc.y) || !std::isfinite(ndc.z) ||
        ndc.z < 0.0f || ndc.z > 1.0f) {
        return false;
    }
    // NVRHI Vulkan 使用 VKViewportWithDXCoords（NDC +1 在顶部，-1 在底部）
    outScreenPos.x = (ndc.x * 0.5f + 0.5f) * screenWidth;
    outScreenPos.y = (0.5f - ndc.y * 0.5f) * screenHeight;
    return true;
}

void UiCanvas::DrawString(
    const std::string& utf8Text,
    const Vec2& pos,
    float fontSizePx,
    const Vec4& color,
    const std::string& fontId
) {
    std::string fid = kBuiltinFontId;
    if (!fontId.empty() && m_fonts.count(fontId)) fid = fontId;
    else if (!m_defaultFontId.empty() && m_fonts.count(m_defaultFontId)) fid = m_defaultFontId;

    BitmapFont& font = m_fonts.at(fid);
    auto ttfIt = m_ttfFonts.find(fid);
    DynamicTtfFont* ttf = (ttfIt != m_ttfFonts.end()) ? ttfIt->second.get() : nullptr;

    const float scale = std::max(0.25f, fontSizePx / std::max(1.0f, font.lineHeight));
    float invW = 1.0f / static_cast<float>(std::max(1, font.texWidth));
    float invH = 1.0f / static_cast<float>(std::max(1, font.texHeight));

    float penX = pos.x;
    float penY = pos.y;
    std::size_t idx = 0;
    while (idx < utf8Text.size()) {
        const std::uint32_t cp = NextUtf8Codepoint(utf8Text, idx);
        if (cp == '\n') {
            penX = pos.x;
            penY += fontSizePx * 1.15f;
            continue;
        }
        auto it = font.glyphs.find(cp);
        if (it == font.glyphs.end() && ttf) {
            bool atlasResized = false;
            const int oldW = font.texWidth;
            const int oldH = font.texHeight;
            if (ttf->EnsureGlyph(cp, font, &atlasResized)) {
                it = font.glyphs.find(cp);
                if (atlasResized && font.texWidth > 0 && font.texHeight > 0) {
                    const float rx = static_cast<float>(oldW) / static_cast<float>(font.texWidth);
                    const float ry = static_cast<float>(oldH) / static_cast<float>(font.texHeight);
                    for (const auto& range : m_ranges) {
                        if (range.textureKey == font.textureKey) {
                            const std::uint32_t end = range.firstVertex + range.vertexCount;
                            for (std::uint32_t vi = range.firstVertex; vi < end; ++vi) {
                                m_flatVertices[vi].uv.x *= rx;
                                m_flatVertices[vi].uv.y *= ry;
                            }
                        }
                    }
                    invW = 1.0f / static_cast<float>(font.texWidth);
                    invH = 1.0f / static_cast<float>(font.texHeight);
                }
            }
        }
        if (it == font.glyphs.end()) {
            it = font.glyphs.find('?');
            if (it == font.glyphs.end()) {
                penX += 6.0f * scale;
                continue;
            }
        }
        const BitmapGlyph& g = it->second;
        if (g.w > 0.0f && g.h > 0.0f && cp != ' ') {
            const Vec2 gp(penX + g.xOffset * scale, penY + g.yOffset * scale);
            const Vec2 gs(g.w * scale, g.h * scale);
            const Vec2 uvMin(g.x * invW, g.y * invH);
            const Vec2 uvMax((g.x + g.w) * invW, (g.y + g.h) * invH);
            AppendQuad(
                font.textureKey, font.nearestFilter, font.alphaOnly,
                gp, Vec2(gp.x + gs.x, gp.y), Vec2(gp.x + gs.x, gp.y + gs.y), Vec2(gp.x, gp.y + gs.y),
                Vec2(uvMin.x, uvMin.y), Vec2(uvMax.x, uvMin.y), Vec2(uvMax.x, uvMax.y), Vec2(uvMin.x, uvMax.y),
                color
            );
        }
        penX += g.xAdvance * scale;
    }
}

Vec2 UiCanvas::MeasureString(const std::string& utf8Text, float fontSizePx, const std::string& fontId) const {
    std::string fid = kBuiltinFontId;
    if (!fontId.empty() && m_fonts.count(fontId)) fid = fontId;
    else if (!m_defaultFontId.empty() && m_fonts.count(m_defaultFontId)) fid = m_defaultFontId;

    // 256 项测量尺寸缓存：避免 HUD/背包每帧重复解析 UTF-8 与查询字形宽度
    const int sizeQuarterPx = static_cast<int>(std::lround(fontSizePx * 4.0f));
    const std::string cacheKey = fid + "|" + std::to_string(sizeQuarterPx) + "|" + utf8Text;
    if (auto cit = m_measureCache.find(cacheKey); cit != m_measureCache.end()) {
        return cit->second;
    }

    const BitmapFont& font = m_fonts.at(fid);
    auto ttfIt = m_ttfFonts.find(fid);
    const DynamicTtfFont* ttf = (ttfIt != m_ttfFonts.end()) ? ttfIt->second.get() : nullptr;

    const float scale = std::max(0.25f, fontSizePx / std::max(1.0f, font.lineHeight));

    float lineW = 0.0f;
    float maxW = 0.0f;
    float totalH = fontSizePx;
    std::size_t idx = 0;
    while (idx < utf8Text.size()) {
        const std::uint32_t cp = NextUtf8Codepoint(utf8Text, idx);
        if (cp == '\n') {
            maxW = std::max(maxW, lineW);
            lineW = 0.0f;
            totalH += fontSizePx * 1.15f;
            continue;
        }
        auto it = font.glyphs.find(cp);
        if (it != font.glyphs.end()) {
            lineW += it->second.xAdvance * scale;
        } else if (ttf) {
            lineW += ttf->MeasureAdvance(cp) * scale;
        } else if (auto qit = font.glyphs.find(static_cast<std::uint32_t>('?')); qit != font.glyphs.end()) {
            lineW += qit->second.xAdvance * scale;
        } else {
            lineW += 6.0f * scale;
        }
    }
    const Vec2 result(std::max(maxW, lineW), totalH);
    if (m_measureCache.size() >= 256u) {
        m_measureCache.clear();
    }
    m_measureCache.emplace(cacheKey, result);
    return result;
}

bool UiCanvas::HitTestRect(const Vec2& point, const Vec2& rectPos, const Vec2& rectSize) noexcept {
    return point.x >= rectPos.x && point.x <= rectPos.x + rectSize.x &&
           point.y >= rectPos.y && point.y <= rectPos.y + rectSize.y;
}

} // namespace vipterra
