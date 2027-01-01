#pragma once
/**
 * @file AudioEngine.h
 * @brief 基于 miniaudio 的跨平台 3D 空间音频引擎
 * @details 支持 3D 听者/声源位置衰减、音频总线分组（Master/SFX/Music/Voice/Ambient）、
 *          三种 3D 衰减曲线（Inverse/Linear/Exponential）、循环/单次播放与音调音量控制；
 *          无声卡环境下自动降级 null 后端。
 */

#include "vipterra/ecs/World.h"

#include <array>
#include <memory>
#include <string>

namespace vipterra {

class AudioEngine {
public:
    AudioEngine();
    ~AudioEngine();

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    bool Initialize(bool preferNullDevice = false);
    void Shutdown();

    /// 每帧将 ECS 中的 AudioListener 与 AudioSource 状态同步给 miniaudio
    void Update(World& world);

    /// 单次音效播放（适合撞击、UI 提示音）
    bool PlayOneShot(const std::string& clipPath, float volume = 1.0f, const Vec3* worldPos = nullptr);

    /// 完整 3D 单次音效（支持音调、衰减范围与总线分组）
    bool PlayOneShot3D(
        const std::string& clipPath,
        const Vec3& worldPos,
        float volume = 1.0f,
        float pitch = 1.0f,
        float minDistance = 1.5f,
        float maxDistance = 80.0f,
        AudioBus bus = AudioBus::SFX,
        AudioRolloff rolloff = AudioRolloff::Inverse
    );

    void SetMasterVolume(float volume);
    float GetMasterVolume() const noexcept { return m_busVolumes[0]; }

    void SetBusVolume(AudioBus bus, float volume);
    float GetBusVolume(AudioBus bus) const noexcept;

    bool IsInitialized() const noexcept { return m_initialized; }
    bool IsUsingNullBackend() const noexcept { return m_usingNullBackend; }

    /// 停止并清理全部正在播放的实体声音句柄（场景切换时调用）
    void StopAll();

    /// 世界浮点原点偏移时同步平移全部活跃 3D 一次性声源
    void ShiftOrigin(const Vec3& shiftDelta);

    /// 预加载或异步预解码短音效模板进缓存（上限 128 项 LRU 淘汰）
    bool PreloadClip(const std::string& clipPath, bool async = true);

    /// BGM 背景音乐双轨平滑淡入淡出接口（流式解码，无声卡 null 后端安全）
    bool PlayMusic(const std::string& clipPath, float volume = 0.8f, float fadeInSec = 0.5f, bool loop = true);
    bool CrossFadeMusic(const std::string& nextClipPath, float fadeSec = 1.2f, float volume = 0.8f, bool loop = true);
    void StopMusic(float fadeOutSec = 0.5f);
    void UpdateMusicFade(float deltaTime);
    bool IsMusicPlaying() const noexcept;
    const std::string& GetCurrentMusicPath() const noexcept { return m_currentMusicPath; }

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    bool m_initialized = false;
    bool m_usingNullBackend = false;
    std::array<float, 5> m_busVolumes{1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    std::string m_currentMusicPath;
};

} // namespace vipterra
