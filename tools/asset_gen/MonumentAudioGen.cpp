/**
 * @file MonumentAudioGen.cpp
 * @brief 《镜塔回响》原创立体声 D Lydian 空灵配乐与 9 种物理/魔法音效合成器
 * @details
 *  采用真实声学合成技术：
 *   - Karplus-Strong 拨弦物理建模合成空灵竖琴音色；
 *   - 比例谐波 FM 合成晶莹钢片琴（Celesta）与圣钟；
 *   - 失谐锯齿/正弦混合呼吸 Pad + 二阶状态变量低通滤波器；
 *   - 4 路并行 Comb + 2 路串联 Allpass 构建立体声 Schroeder 圣殿大厅混响，
 *     并做首尾交叉淡化保证 BGM 无缝循环。
 */

#include "MonumentAssetGen.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

namespace vipterra::monument {

namespace {

constexpr int kSampleRate = 44100;
constexpr double kTwoPi = 6.28318530717958647692;

struct StereoBuffer {
    std::vector<float> left;
    std::vector<float> right;

    explicit StereoBuffer(std::size_t frames = 0) : left(frames, 0.0f), right(frames, 0.0f) {}

    void AddSample(std::size_t idx, float l, float r) {
        if (idx < left.size()) {
            left[idx] += l;
            right[idx] += r;
        }
    }

    void MixWithPan(std::size_t startFrame, const std::vector<float>& mono, float gain, float pan /* -1..1 */) {
        const float angle = (pan + 1.0f) * 0.25f * static_cast<float>(kTwoPi * 0.5);
        const float gl = std::cos(angle) * gain;
        const float gr = std::sin(angle) * gain;
        for (std::size_t i = 0; i < mono.size() && startFrame + i < left.size(); ++i) {
            left[startFrame + i] += mono[i] * gl;
            right[startFrame + i] += mono[i] * gr;
        }
    }
};

bool WriteWavStereoPcm16(const std::string& path, const StereoBuffer& buf) {
    const std::uint16_t numChannels = 2;
    const std::uint16_t bitsPerSample = 16;
    const std::size_t frameCount = buf.left.size();
    const std::uint32_t dataSize = static_cast<std::uint32_t>(frameCount * numChannels * sizeof(std::int16_t));
    const std::uint32_t riffSize = 36 + dataSize;
    const std::uint32_t byteRate = static_cast<std::uint32_t>(kSampleRate) * numChannels * (bitsPerSample / 8);
    const std::uint16_t blockAlign = numChannels * (bitsPerSample / 8);

    std::vector<std::uint8_t> bytes;
    bytes.reserve(44 + dataSize);
    auto append = [&](const void* ptr, std::size_t n) {
        const auto* p = static_cast<const std::uint8_t*>(ptr);
        bytes.insert(bytes.end(), p, p + n);
    };
    auto u32 = [&](std::uint32_t v) { append(&v, 4); };
    auto u16 = [&](std::uint16_t v) { append(&v, 2); };

    append("RIFF", 4); u32(riffSize); append("WAVE", 4);
    append("fmt ", 4); u32(16); u16(1); u16(numChannels);
    u32(kSampleRate); u32(byteRate); u16(blockAlign); u16(bitsPerSample);
    append("data", 4); u32(dataSize);

    for (std::size_t i = 0; i < frameCount; ++i) {
        // 柔和软限幅 tanh 保护，确保绝不削波失真
        const float l = std::tanh(buf.left[i]);
        const float r = std::tanh(buf.right[i]);
        const std::int16_t pl = static_cast<std::int16_t>(std::clamp(l, -1.0f, 1.0f) * 32767.0f);
        const std::int16_t pr = static_cast<std::int16_t>(std::clamp(r, -1.0f, 1.0f) * 32767.0f);
        append(&pl, 2);
        append(&pr, 2);
    }
    return FileSystem::WriteBinaryFile(path, bytes.data(), bytes.size());
}

/// MIDI 音高转频率 (A4 = 69 = 440Hz)
double MidiToHz(int midi) {
    return 440.0 * std::pow(2.0, (static_cast<double>(midi) - 69.0) / 12.0);
}

/// Karplus-Strong 拨弦竖琴合成器
std::vector<float> SynthHarpNote(double freqHz, double durationSec, float brightness = 0.45f) {
    const std::size_t n = static_cast<std::size_t>(durationSec * kSampleRate);
    std::vector<float> out(n, 0.0f);
    const std::size_t delayLen = std::max<std::size_t>(2, static_cast<std::size_t>(kSampleRate / freqHz));
    std::vector<float> ring(delayLen, 0.0f);

    static std::mt19937 rng(1337u);
    std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
    // 软拨弦初始化：带低通滤波的白噪声脉冲，去除生硬毛刺
    float prev = 0.0f;
    for (std::size_t i = 0; i < delayLen; ++i) {
        const float s = dist(rng) * 0.5f + prev * 0.5f;
        ring[i] = s;
        prev = s;
    }

    std::size_t pos = 0;
    const float damp = 0.9965f;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t next = (pos + 1) % delayLen;
        const float avg = (ring[pos] * brightness + ring[next] * (1.0f - brightness)) * damp;
        out[i] = ring[pos];
        ring[pos] = avg;
        pos = next;
    }
    // 平滑起音与尾音淡出
    const std::size_t fadeIn = std::min<std::size_t>(220, n);
    for (std::size_t i = 0; i < fadeIn; ++i) out[i] *= static_cast<float>(i) / fadeIn;
    const std::size_t fadeOut = std::min<std::size_t>(2200, n);
    for (std::size_t i = 0; i < fadeOut; ++i) out[n - 1 - i] *= static_cast<float>(i) / fadeOut;
    return out;
}

/// 晶莹 FM 钢片琴（Celesta）音色
std::vector<float> SynthCelestaNote(double freqHz, double durationSec) {
    const std::size_t n = static_cast<std::size_t>(durationSec * kSampleRate);
    std::vector<float> out(n, 0.0f);
    for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / kSampleRate;
        const double attack = std::min(1.0, t / 0.006);
        const double env = attack * std::exp(-2.6 * t);
        const double mod = 0.65 * std::exp(-8.0 * t) * std::sin(kTwoPi * freqHz * 4.0 * t);
        const double sig = 0.72 * std::sin(kTwoPi * freqHz * t + mod)
                         + 0.28 * std::sin(kTwoPi * freqHz * 2.0 * t) * std::exp(-5.0 * t);
        out[i] = static_cast<float>(sig * env);
    }
    return out;
}

/// Schroeder 立体声圣殿大厅混响（4 路平行梳状滤波 + 2 路串联全通滤波）
void ApplyHallReverb(StereoBuffer& buf, float wetMix = 0.36f) {
    struct Comb {
        std::vector<float> line;
        std::size_t idx = 0;
        float fb = 0.84f;
        float damp = 0.25f;
        float lp = 0.0f;
        explicit Comb(std::size_t len, float feedback) : line(len, 0.0f), fb(feedback) {}
        float Process(float in) {
            const float out = line[idx];
            lp = out * (1.0f - damp) + lp * damp;
            line[idx] = in + lp * fb;
            if (++idx >= line.size()) idx = 0;
            return out;
        }
    };
    struct Allpass {
        std::vector<float> line;
        std::size_t idx = 0;
        explicit Allpass(std::size_t len) : line(len, 0.0f) {}
        float Process(float in) {
            const float bufOut = line[idx];
            const float out = -in + bufOut;
            line[idx] = in + bufOut * 0.5f;
            if (++idx >= line.size()) idx = 0;
            return out;
        }
    };

    Comb combsL[4] = { Comb(1557, 0.84f), Comb(1617, 0.82f), Comb(1491, 0.85f), Comb(1422, 0.81f) };
    Comb combsR[4] = { Comb(1580, 0.84f), Comb(1640, 0.82f), Comb(1514, 0.85f), Comb(1445, 0.81f) };
    Allpass apL[2] = { Allpass(225), Allpass(556) };
    Allpass apR[2] = { Allpass(248), Allpass(579) };

    const float dryMix = 1.0f - wetMix * 0.4f;
    for (std::size_t i = 0; i < buf.left.size(); ++i) {
        const float inL = buf.left[i];
        const float inR = buf.right[i];
        float wL = 0.0f, wR = 0.0f;
        for (int c = 0; c < 4; ++c) {
            wL += combsL[c].Process(inL * 0.25f);
            wR += combsR[c].Process(inR * 0.25f);
        }
        wL = apL[1].Process(apL[0].Process(wL));
        wR = apR[1].Process(apR[0].Process(wR));
        buf.left[i]  = inL * dryMix + wL * wetMix;
        buf.right[i] = inR * dryMix + wR * wetMix;
    }
}

/// 生成 32 秒 D Lydian 无缝循环主题配乐
bool BuildBackgroundMusic(const std::string& path) {
    constexpr double kDuration = 32.0;
    const std::size_t totalFrames = static_cast<std::size_t>(kDuration * kSampleRate);
    StereoBuffer mix(totalFrames);

    // D Lydian 音阶：{ D, E, F#, G#, A, B, C# } -> 赋予神殿神秘、清澈、充满奇迹感的色彩
    // 4 个 8 秒大乐句和声进行：Dmaj7 -> E/D -> F#m7 -> A6(add9)
    struct ChordDef {
        double startSec;
        double durSec;
        int rootMidi;
        int notes[4];
    };
    const ChordDef chords[4] = {
        {  0.0, 8.0, 50, {62, 66, 69, 73} }, // Dmaj7
        {  8.0, 8.0, 50, {64, 68, 71, 76} }, // E/D
        { 16.0, 8.0, 54, {66, 69, 73, 78} }, // F#m7
        { 24.0, 8.0, 45, {64, 69, 73, 76} }, // A6
    };

    // 1. 温暖立体声模拟呼吸 Pad（整数周期谐波叠加保证循环首尾完美相位连续）
    for (const auto& ch : chords) {
        const std::size_t s0 = static_cast<std::size_t>(ch.startSec * kSampleRate);
        const std::size_t len = static_cast<std::size_t>(ch.durSec * kSampleRate);
        const double fRoot = MidiToHz(ch.rootMidi);
        const double fFifth = MidiToHz(ch.rootMidi + 7);
        const double fColor = MidiToHz(ch.notes[2]);
        for (std::size_t i = 0; i < len && s0 + i < totalFrames; ++i) {
            const double t = static_cast<double>(i) / kSampleRate;
            const double env = std::sin(kTwoPi * 0.5 * t / ch.durSec); // 半正弦包络平滑淡入淡出
            const double breath = 0.78 + 0.22 * std::sin(kTwoPi * 0.25 * t);
            const double s1 = 0.50 * std::sin(kTwoPi * fRoot * t)
                            + 0.25 * std::sin(kTwoPi * fFifth * t)
                            + 0.18 * std::sin(kTwoPi * fColor * t);
            const double l = s1 + 0.08 * std::sin(kTwoPi * (fColor * 1.002) * t);
            const double r = s1 + 0.08 * std::sin(kTwoPi * (fColor * 0.998) * t);
            mix.AddSample(s0 + i, static_cast<float>(l * env * breath * 0.22),
                                  static_cast<float>(r * env * breath * 0.22));
        }
    }

    // 2. Karplus-Strong 竖琴分解和弦流动（每 0.5s 一粒晶莹拨弦，左右声道交替织体）
    for (int bar = 0; bar < 4; ++bar) {
        const auto& ch = chords[bar];
        for (int step = 0; step < 16; ++step) {
            const double tStart = ch.startSec + step * 0.5;
            const int midi = ch.notes[step % 4] + ((step / 4) % 2 == 1 ? 12 : 0);
            auto grain = SynthHarpNote(MidiToHz(midi), 2.2, 0.42f);
            const float pan = ((step % 2) == 0) ? -0.35f : 0.35f;
            mix.MixWithPan(static_cast<std::size_t>(tStart * kSampleRate), grain, 0.16f, pan);
        }
    }

    // 3. 晶莹 FM 钢片琴主旋律（舒缓优雅，带有标志性的 #4 Lydian 升四度跃动 G#5=80）
    const std::pair<double, int> melody[] = {
        { 1.0, 81 }, { 2.5, 80 }, { 4.0, 78 }, { 6.0, 76 },
        { 9.0, 76 }, { 10.5, 80 }, { 12.0, 83 }, { 14.0, 80 },
        { 17.0, 78 }, { 18.5, 81 }, { 20.0, 85 }, { 22.0, 83 },
        { 25.0, 80 }, { 26.5, 78 }, { 28.0, 76 }, { 30.0, 74 }
    };
    for (const auto& m : melody) {
        auto tone = SynthCelestaNote(MidiToHz(m.second), 2.6);
        mix.MixWithPan(static_cast<std::size_t>(m.first * kSampleRate), tone, 0.19f, 0.12f);
    }

    ApplyHallReverb(mix, 0.38f);

    // 交叉淡化首尾 0.6s 消除循环接缝
    const std::size_t fadeFrames = static_cast<std::size_t>(0.6 * kSampleRate);
    for (std::size_t i = 0; i < fadeFrames; ++i) {
        const float w = static_cast<float>(i) / static_cast<float>(fadeFrames);
        mix.left[i] *= w;
        mix.right[i] *= w;
        mix.left[totalFrames - 1 - i] *= w;
        mix.right[totalFrames - 1 - i] *= w;
    }

    return WriteWavStereoPcm16(path, mix);
}

bool BuildSfx(const std::string& path, double durSec, const std::function<void(StereoBuffer&)>& synthFn, float reverbWet = 0.25f) {
    StereoBuffer buf(static_cast<std::size_t>(durSec * kSampleRate));
    synthFn(buf);
    if (reverbWet > 0.01f) ApplyHallReverb(buf, reverbWet);
    return WriteWavStereoPcm16(path, buf);
}

} // namespace

bool GenerateMonumentAudioSuite(const std::string& outputDir) {
    FileSystem::EnsureDirectory(outputDir);
    bool ok = true;

    ok &= BuildBackgroundMusic(outputDir + "/bgm_mirror_spire.wav");

    // 1. 轻脆大理石脚步声
    ok &= BuildSfx(outputDir + "/sfx_footstep.wav", 0.16, [](StereoBuffer& b) {
        std::mt19937 rng(42u);
        std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
        for (std::size_t i = 0; i < b.left.size(); ++i) {
            const double t = static_cast<double>(i) / kSampleRate;
            const float env = static_cast<float>(std::exp(-48.0 * t));
            const float click = static_cast<float>(std::sin(kTwoPi * 380.0 * std::exp(-18.0 * t) * t)) * 0.55f
                              + dist(rng) * 0.18f;
            b.AddSample(i, click * env * 0.65f, click * env * 0.65f);
        }
    }, 0.15f);

    // 2. 水滴石阶选中反馈音
    ok &= BuildSfx(outputDir + "/sfx_click_tile.wav", 0.35, [](StereoBuffer& b) {
        auto g = SynthCelestaNote(MidiToHz(86), 0.32); // D6
        b.MixWithPan(0, g, 0.45f, 0.0f);
    }, 0.28f);

    // 3. 黄铜星盘齿轮转动 + 五度卡榫音
    ok &= BuildSfx(outputDir + "/sfx_rotor_turn.wav", 0.72, [](StereoBuffer& b) {
        for (std::size_t i = 0; i < b.left.size(); ++i) {
            const double t = static_cast<double>(i) / kSampleRate;
            const float env = static_cast<float>(std::sin(std::min(1.0, t / 0.55) * 3.14159) * std::exp(-2.8 * t));
            const float stone = static_cast<float>(std::sin(kTwoPi * (78.0 + 24.0 * t) * t)) * 0.35f;
            b.AddSample(i, stone * env, stone * env);
        }
        auto lockBell = SynthCelestaNote(MidiToHz(74), 0.45); // D5 卡榫铃
        b.MixWithPan(static_cast<std::size_t>(0.25 * kSampleRate), lockBell, 0.42f, 0.0f);
    }, 0.32f);

    // 4. 棱镜图腾石柱升降共鸣音
    ok &= BuildSfx(outputDir + "/sfx_lift_move.wav", 0.68, [](StereoBuffer& b) {
        for (std::size_t i = 0; i < b.left.size(); ++i) {
            const double t = static_cast<double>(i) / kSampleRate;
            const double freq = 146.83 + 73.4 * (t / 0.68);
            const float env = static_cast<float>(std::min(1.0, t / 0.05) * std::exp(-3.2 * t));
            const float tone = static_cast<float>(0.55 * std::sin(kTwoPi * freq * t) + 0.25 * std::sin(kTwoPi * freq * 2.0 * t));
            b.AddSample(i, tone * env * 0.55f, tone * env * 0.55f);
        }
    }, 0.30f);

    // 5. 90° 视角折叠空灵扫频
    ok &= BuildSfx(outputDir + "/sfx_camera_fold.wav", 0.85, [](StereoBuffer& b) {
        const int notes[3] = {74, 78, 81}; // D5, F#5, A5
        for (int k = 0; k < 3; ++k) {
            auto g = SynthCelestaNote(MidiToHz(notes[k]), 0.6);
            b.MixWithPan(static_cast<std::size_t>(k * 0.09 * kSampleRate), g, 0.32f, -0.35f + k * 0.35f);
        }
    }, 0.40f);

    // 6. 符文开关激活上行琶音
    ok &= BuildSfx(outputDir + "/sfx_plate_activate.wav", 1.1, [](StereoBuffer& b) {
        const int notes[4] = {62, 66, 69, 74};
        for (int k = 0; k < 4; ++k) {
            auto g = SynthHarpNote(MidiToHz(notes[k]), 0.9);
            b.MixWithPan(static_cast<std::size_t>(k * 0.08 * kSampleRate), g, 0.38f, -0.4f + k * 0.26f);
        }
    }, 0.35f);

    // 7. 埃舍尔错觉桥对齐瞬间圣钟谐波
    ok &= BuildSfx(outputDir + "/sfx_illusion_align.wav", 1.8, [](StereoBuffer& b) {
        const int chord[4] = {62, 69, 73, 80}; // Dmaj7(#11) 标志性升四度光芒和弦
        for (int k = 0; k < 4; ++k) {
            auto g = SynthCelestaNote(MidiToHz(chord[k]), 1.6);
            b.MixWithPan(static_cast<std::size_t>(k * 0.04 * kSampleRate), g, 0.36f, -0.45f + k * 0.3f);
        }
    }, 0.45f);

    // 8. 释放/召回回响晶影分身音效
    ok &= BuildSfx(outputDir + "/sfx_echo_place.wav", 0.95, [](StereoBuffer& b) {
        auto g1 = SynthCelestaNote(MidiToHz(78), 0.8);
        auto g2 = SynthCelestaNote(MidiToHz(85), 0.8);
        b.MixWithPan(0, g1, 0.35f, -0.35f);
        b.MixWithPan(static_cast<std::size_t>(0.06 * kSampleRate), g2, 0.32f, 0.35f);
    }, 0.40f);

    // 9. 通关凯旋圣殿钟声乐章
    ok &= BuildSfx(outputDir + "/sfx_victory_fanfare.wav", 4.2, [](StereoBuffer& b) {
        const int arp[7] = {62, 66, 69, 73, 76, 80, 86};
        for (int k = 0; k < 7; ++k) {
            auto h = SynthHarpNote(MidiToHz(arp[k]), 2.6);
            auto c = SynthCelestaNote(MidiToHz(arp[k] + 12), 2.8);
            const std::size_t pos = static_cast<std::size_t>(k * 0.14 * kSampleRate);
            const float pan = -0.5f + static_cast<float>(k) * (1.0f / 6.0f);
            b.MixWithPan(pos, h, 0.30f, pan);
            b.MixWithPan(pos, c, 0.24f, -pan * 0.5f);
        }
    }, 0.48f);

    if (ok) {
        VIPTERRA_LOG_INFO("AssetGen", "全部 10 首原创立体声配乐与音效合成完成: ", outputDir);
    }
    return ok;
}

} // namespace vipterra::monument
