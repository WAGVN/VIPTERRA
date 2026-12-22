/**
 * @file UiCanvas.cpp
 * @brief 运行期零 ImGui 依赖的 2D HUD / UI 批处理画布与内置点阵字体实现
 */

#include "vipterra/ui/UiCanvas.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#include <nlohmann/json.hpp>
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
    if ((b0 & 0xE0) == 0xC0 && idx + 1 < s.size()) {
        const std::uint32_t cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[idx + 1]) & 0x3Fu);
        idx += 2;
        return cp;
    }
    if ((b0 & 0xF0) == 0xE0 && idx + 2 < s.size()) {
        const std::uint32_t cp = ((b0 & 0x0Fu) << 12) |
                                 ((static_cast<unsigned char>(s[idx + 1]) & 0x3Fu) << 6) |
                                 (static_cast<unsigned char>(s[idx + 2]) & 0x3Fu);
        idx += 3;
        return cp;
    }
    if ((b0 & 0xF8) == 0xF0 && idx + 3 < s.size()) {
        const std::uint32_t cp = ((b0 & 0x07u) << 18) |
                                 ((static_cast<unsigned char>(s[idx + 1]) & 0x3Fu) << 12) |
                                 ((static_cast<unsigned char>(s[idx + 2]) & 0x3Fu) << 6) |
                                 (static_cast<unsigned char>(s[idx + 3]) & 0x3Fu);
        idx += 4;
        return cp;
    }
    ++idx;
    return '?';
}

} // namespace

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
            const ImageDataRGBA8* tex = assets.GetTexture(font.textureKey, true);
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
        m_fonts[fontId] = std::move(font);
        return true;
    } catch (const std::exception& ex) {
        VIPTERRA_LOG_ERROR("UiCanvas", "Failed to parse BMFont JSON: ", ex.what());
        return false;
    }
}

void UiCanvas::BeginFrame(float screenWidth, float screenHeight) {
    m_screenWidth = std::max(1.0f, screenWidth);
    m_screenHeight = std::max(1.0f, screenHeight);
    m_batches.clear();
    m_clipStack.clear();
    m_clipStack.push_back(Vec4(0.0f, 0.0f, m_screenWidth, m_screenHeight));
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
    const Vec2& p0, const Vec2& p1, const Vec2& p2, const Vec2& p3,
    const Vec2& uv0, const Vec2& uv1, const Vec2& uv2, const Vec2& uv3,
    const Vec4& color
) {
    const Vec4 clip = m_clipStack.empty() ? Vec4(0.0f, 0.0f, m_screenWidth, m_screenHeight) : m_clipStack.back();
    if (m_batches.empty() ||
        m_batches.back().textureKey != textureKey ||
        m_batches.back().nearestFilter != nearest ||
        m_batches.back().clipRect != clip) {
        UiDrawBatch b;
        b.textureKey = textureKey;
        b.nearestFilter = nearest;
        b.clipRect = clip;
        m_batches.push_back(std::move(b));
    }
    auto& verts = m_batches.back().vertices;
    verts.push_back({p0, uv0, color});
    verts.push_back({p1, uv1, color});
    verts.push_back({p2, uv2, color});
    verts.push_back({p0, uv0, color});
    verts.push_back({p2, uv2, color});
    verts.push_back({p3, uv3, color});
}

void UiCanvas::AppendTriangle(
    const std::string& textureKey,
    bool nearest,
    const Vec2& p0, const Vec2& p1, const Vec2& p2,
    const Vec2& uv0, const Vec2& uv1, const Vec2& uv2,
    const Vec4& color
) {
    const Vec4 clip = m_clipStack.empty() ? Vec4(0.0f, 0.0f, m_screenWidth, m_screenHeight) : m_clipStack.back();
    if (m_batches.empty() ||
        m_batches.back().textureKey != textureKey ||
        m_batches.back().nearestFilter != nearest ||
        m_batches.back().clipRect != clip) {
        UiDrawBatch b;
        b.textureKey = textureKey;
        b.nearestFilter = nearest;
        b.clipRect = clip;
        m_batches.push_back(std::move(b));
    }
    auto& verts = m_batches.back().vertices;
    verts.push_back({p0, uv0, color});
    verts.push_back({p1, uv1, color});
    verts.push_back({p2, uv2, color});
}

void UiCanvas::DrawRect(const Vec2& pos, const Vec2& size, const Vec4& color) {
    AppendQuad(
        "", false,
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
        textureKey, nearest,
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
    const float u0 = 0.0f;
    const float u1 = std::clamp(borderUvLTRB.x, 0.0f, 0.49f);
    const float u2 = std::clamp(1.0f - borderUvLTRB.z, u1, 1.0f);
    const float u3 = 1.0f;

    const float v0 = 0.0f;
    const float v1 = std::clamp(borderUvLTRB.y, 0.0f, 0.49f);
    const float v2 = std::clamp(1.0f - borderUvLTRB.w, v1, 1.0f);
    const float v3 = 1.0f;

    const float bL = std::min(size.x * 0.45f, std::max(4.0f, size.x * u1));
    const float bR = std::min(size.x * 0.45f, std::max(4.0f, size.x * borderUvLTRB.z));
    const float bT = std::min(size.y * 0.45f, std::max(4.0f, size.y * v1));
    const float bB = std::min(size.y * 0.45f, std::max(4.0f, size.y * borderUvLTRB.w));

    const float xs[4] = { pos.x, pos.x + bL, pos.x + size.x - bR, pos.x + size.x };
    const float ys[4] = { pos.y, pos.y + bT, pos.y + size.y - bB, pos.y + size.y };
    const float us[4] = { u0, u1, u2, u3 };
    const float vs[4] = { v0, v1, v2, v3 };

    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            AppendQuad(
                textureKey, nearest,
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
            AppendTriangle("", false, center, o0, o1, {0.5f, 0.5f}, {1, 0}, {1, 1}, color);
        } else {
            const Vec2 i0 = center + dir0 * rIn;
            const Vec2 i1 = center + dir1 * rIn;
            AppendQuad("", false, i0, o0, o1, i1, {0, 0}, {1, 0}, {1, 1}, {0, 1}, color);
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
    if (clip.w <= 1e-5f) return false;
    const Vec3 ndc = Vec3(clip) / clip.w;
    if (ndc.z < 0.0f || ndc.z > 1.0f) return false;
    // Vulkan 透视投影已翻转 Y（NDC -1 在顶部，+1 在底部）
    outScreenPos.x = (ndc.x * 0.5f + 0.5f) * screenWidth;
    outScreenPos.y = (ndc.y * 0.5f + 0.5f) * screenHeight;
    return true;
}

void UiCanvas::DrawString(
    const std::string& utf8Text,
    const Vec2& pos,
    float fontSizePx,
    const Vec4& color,
    const std::string& fontId
) {
    const std::string& fid = (!fontId.empty() && m_fonts.count(fontId)) ? fontId : std::string(kBuiltinFontId);
    const BitmapFont& font = m_fonts.at(fid);
    const float scale = std::max(0.25f, fontSizePx / std::max(1.0f, font.lineHeight));
    const float invW = 1.0f / static_cast<float>(std::max(1, font.texWidth));
    const float invH = 1.0f / static_cast<float>(std::max(1, font.texHeight));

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
                font.textureKey, font.nearestFilter,
                gp, Vec2(gp.x + gs.x, gp.y), Vec2(gp.x + gs.x, gp.y + gs.y), Vec2(gp.x, gp.y + gs.y),
                Vec2(uvMin.x, uvMin.y), Vec2(uvMax.x, uvMin.y), Vec2(uvMax.x, uvMax.y), Vec2(uvMin.x, uvMax.y),
                color
            );
        }
        penX += g.xAdvance * scale;
    }
}

Vec2 UiCanvas::MeasureString(const std::string& utf8Text, float fontSizePx, const std::string& fontId) const {
    const std::string& fid = (!fontId.empty() && m_fonts.count(fontId)) ? fontId : std::string(kBuiltinFontId);
    const BitmapFont& font = m_fonts.at(fid);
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
        lineW += (it != font.glyphs.end() ? it->second.xAdvance : 6.0f) * scale;
    }
    return Vec2(std::max(maxW, lineW), totalH);
}

bool UiCanvas::HitTestRect(const Vec2& point, const Vec2& rectPos, const Vec2& rectSize) noexcept {
    return point.x >= rectPos.x && point.x <= rectPos.x + rectSize.x &&
           point.y >= rectPos.y && point.y <= rectPos.y + rectSize.y;
}

} // namespace vipterra
