#pragma once
/**
 * @file AudioEngine.h
 * @brief 基于 miniaudio 的跨平台 3D 空间音频引擎
 * @details 支持 3D 听者/声源位置衰减、循环/单次播放、音调/音量控制；无声卡环境下自动降级 null 后端
 */

#include "vipterra/ecs/World.h"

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

    void SetMasterVolume(float volume);
    float GetMasterVolume() const noexcept { return m_masterVolume; }

    bool IsInitialized() const noexcept { return m_initialized; }
    bool IsUsingNullBackend() const noexcept { return m_usingNullBackend; }

    /// 停止并清理全部正在播放的实体声音句柄（场景切换时调用）
    void StopAll();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    bool m_initialized = false;
    bool m_usingNullBackend = false;
    float m_masterVolume = 1.0f;
};

} // namespace vipterra
