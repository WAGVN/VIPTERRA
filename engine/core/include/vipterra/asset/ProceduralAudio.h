#pragma once
/**
 * @file ProceduralAudio.h
 * @brief 标准 PCM 16-bit WAV 音频生成工具
 * @details 用于生成轻量可靠的测试与演示音效，确保无外部音频版权风险
 */

#include <string>

namespace vipterra {

class ProceduralAudio {
public:
    /// 生成带指数衰减的和弦提示音 WAV
    static bool WriteChimeWav(const std::string& path, float durationSec = 0.8f, int sampleRate = 44100);

    /// 生成短促碰撞低频冲击音 WAV
    static bool WriteImpactWav(const std::string& path, float durationSec = 0.25f, int sampleRate = 44100);

    /// 生成可无缝循环的柔和环境铺底音 WAV
    static bool WriteAmbientPadWav(const std::string& path, float durationSec = 2.0f, int sampleRate = 44100);
};

} // namespace vipterra
