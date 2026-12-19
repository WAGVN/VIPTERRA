/**
 * @file ProceduralAudio.cpp
 * @brief 标准 RIFF/WAVE PCM 16-bit 音频文件生成实现
 */

#include "vipterra/asset/ProceduralAudio.h"
#include "vipterra/core/FileSystem.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace vipterra {

namespace {
bool WriteWavPcm16(const std::string& path, const std::vector<float>& samples, int sampleRate) {
    const std::uint16_t numChannels = 1;
    const std::uint16_t bitsPerSample = 16;
    const std::uint32_t dataSize = static_cast<std::uint32_t>(samples.size() * sizeof(std::int16_t));
    const std::uint32_t riffSize = 36 + dataSize;
    const std::uint32_t byteRate = static_cast<std::uint32_t>(sampleRate) * numChannels * (bitsPerSample / 8);
    const std::uint16_t blockAlign = numChannels * (bitsPerSample / 8);

    std::vector<std::uint8_t> bytes;
    bytes.reserve(44 + dataSize);

    auto appendBytes = [&](const void* ptr, std::size_t n) {
        const auto* p = static_cast<const std::uint8_t*>(ptr);
        bytes.insert(bytes.end(), p, p + n);
    };
    auto appendU32 = [&](std::uint32_t v) { appendBytes(&v, 4); };
    auto appendU16 = [&](std::uint16_t v) { appendBytes(&v, 2); };

    appendBytes("RIFF", 4);
    appendU32(riffSize);
    appendBytes("WAVE", 4);
    appendBytes("fmt ", 4);
    appendU32(16);
    appendU16(1); // PCM
    appendU16(numChannels);
    appendU32(static_cast<std::uint32_t>(sampleRate));
    appendU32(byteRate);
    appendU16(blockAlign);
    appendU16(bitsPerSample);
    appendBytes("data", 4);
    appendU32(dataSize);

    for (float s : samples) {
        const float clamped = std::max(-1.0f, std::min(1.0f, s));
        const std::int16_t pcm = static_cast<std::int16_t>(clamped * 32767.0f);
        appendBytes(&pcm, 2);
    }

    return FileSystem::WriteBinaryFile(path, bytes.data(), bytes.size());
}

constexpr double kTwoPi = 6.28318530717958647692;
} // namespace

bool ProceduralAudio::WriteChimeWav(const std::string& path, float durationSec, int sampleRate) {
    const int count = std::max(1, static_cast<int>(durationSec * sampleRate));
    std::vector<float> samples(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        const double t = static_cast<double>(i) / sampleRate;
        const double env = std::exp(-3.5 * t) * std::min(1.0, t / 0.01);
        const double wave = 0.45 * std::sin(kTwoPi * 523.25 * t)
                          + 0.35 * std::sin(kTwoPi * 659.25 * t)
                          + 0.25 * std::sin(kTwoPi * 783.99 * t);
        samples[static_cast<std::size_t>(i)] = static_cast<float>(wave * env * 0.6);
    }
    return WriteWavPcm16(path, samples, sampleRate);
}

bool ProceduralAudio::WriteImpactWav(const std::string& path, float durationSec, int sampleRate) {
    const int count = std::max(1, static_cast<int>(durationSec * sampleRate));
    std::vector<float> samples(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        const double t = static_cast<double>(i) / sampleRate;
        const double env = std::exp(-18.0 * t);
        const double freq = 140.0 * std::exp(-10.0 * t) + 45.0;
        const double wave = std::sin(kTwoPi * freq * t);
        samples[static_cast<std::size_t>(i)] = static_cast<float>(wave * env * 0.8);
    }
    return WriteWavPcm16(path, samples, sampleRate);
}

bool ProceduralAudio::WriteAmbientPadWav(const std::string& path, float durationSec, int sampleRate) {
    const int count = std::max(1, static_cast<int>(durationSec * sampleRate));
    std::vector<float> samples(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        const double t = static_cast<double>(i) / sampleRate;
        // 选择周期为整数的频率确保首尾无缝循环
        const double wave = 0.35 * std::sin(kTwoPi * 110.0 * t)
                          + 0.25 * std::sin(kTwoPi * 165.0 * t)
                          + 0.20 * std::sin(kTwoPi * 220.0 * t);
        samples[static_cast<std::size_t>(i)] = static_cast<float>(wave * 0.22);
    }
    return WriteWavPcm16(path, samples, sampleRate);
}

} // namespace vipterra
