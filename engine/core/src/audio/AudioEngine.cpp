/**
 * @file AudioEngine.cpp
 * @brief 基于 miniaudio 的跨平台 3D 空间音频引擎实现
 */

#include "vipterra/audio/AudioEngine.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"

#include <miniaudio.h>

#include <algorithm>
#include <unordered_map>

namespace vipterra {

struct AudioEngine::Impl {
    ma_engine engine{};
    ma_device nullDevice{};
    bool hasNullDevice = false;

    struct ActiveSound {
        ma_sound sound{};
        std::string clipPath;
        bool initialized = false;
    };
    std::unordered_map<std::uint64_t, std::unique_ptr<ActiveSound>> entitySounds;
    std::unordered_map<std::uint64_t, std::string> rawClipPathCache;
    std::unordered_map<std::string, std::unique_ptr<ActiveSound>> clipCache;
    static constexpr std::size_t kOneShotPoolSize = 16;
    ActiveSound oneShotPool[kOneShotPoolSize];
    std::size_t nextOneShotSlot = 0;

    // BGM 双轨交叉淡入淡出状态
    struct MusicSlot {
        ActiveSound sound;
        float currentGain = 0.0f;
        float targetGain = 0.0f;
        float fadeRate = 0.0f;
        bool active = false;
    };
    MusicSlot musicTracks[2];
    int activeMusicSlot = 0;
};

AudioEngine::AudioEngine() : m_impl(std::make_unique<Impl>()) {}
AudioEngine::~AudioEngine() { Shutdown(); }

bool AudioEngine::Initialize(bool preferNullDevice) {
    if (m_initialized) return true;

    auto initWithNull = [&]() -> bool {
        ma_engine_config cfg = ma_engine_config_init();
        cfg.noDevice = MA_TRUE;
        cfg.channels = 2;
        cfg.sampleRate = 48000;
        if (ma_engine_init(&cfg, &m_impl->engine) != MA_SUCCESS) {
            return false;
        }
        m_usingNullBackend = true;
        return true;
    };

    if (preferNullDevice) {
        if (!initWithNull()) {
            VIPTERRA_LOG_ERROR("Audio", "Failed to initialize miniaudio null backend");
            return false;
        }
    } else {
        ma_engine_config cfg = ma_engine_config_init();
        if (ma_engine_init(&cfg, &m_impl->engine) != MA_SUCCESS) {
            VIPTERRA_LOG_WARN("Audio", "No audio device found or default device init failed, falling back to null backend");
            if (!initWithNull()) {
                VIPTERRA_LOG_ERROR("Audio", "miniaudio initialization failed completely");
                return false;
            }
        } else {
            m_usingNullBackend = false;
        }
    }

    ma_engine_set_volume(&m_impl->engine, m_busVolumes[0]);
    m_initialized = true;
    VIPTERRA_LOG_INFO("Audio", "miniaudio 3D audio system initialized | Backend: ",
                      m_usingNullBackend ? "Null (headless/silent)" : "Native Audio Device");
    return true;
}

void AudioEngine::Update(World& world) {
    if (!m_initialized) return;

    // 1. 同步主 3D 听者位姿
    for (Entity e : world.View<TransformComponent, AudioListenerComponent>()) {
        const auto* tf = world.GetComponent<TransformComponent>(e);
        const auto* ls = world.GetComponent<AudioListenerComponent>(e);
        if (!ls->isPrimary) continue;
        const Vec3 pos = tf->GetWorldPosition();
        const Vec3 fwd = tf->GetForward();
        const Vec3 up = tf->GetUp();
        ma_engine_listener_set_position(&m_impl->engine, 0, pos.x, pos.y, pos.z);
        ma_engine_listener_set_direction(&m_impl->engine, 0, fwd.x, fwd.y, fwd.z);
        ma_engine_listener_set_world_up(&m_impl->engine, 0, up.x, up.y, up.z);
        break;
    }

    // 2. 清理已销毁实体的声音句柄
    for (auto it = m_impl->entitySounds.begin(); it != m_impl->entitySounds.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e) || !world.HasComponent<AudioSourceComponent>(e)) {
            if (it->second->initialized) ma_sound_uninit(&it->second->sound);
            m_impl->rawClipPathCache.erase(it->first);
            it = m_impl->entitySounds.erase(it);
        } else {
            ++it;
        }
    }

    // 3. 同步所有实体 AudioSourceComponent 参数与播放命令
    for (Entity e : world.View<TransformComponent, AudioSourceComponent>()) {
        auto* tf = world.GetComponent<TransformComponent>(e);
        auto* src = world.GetComponent<AudioSourceComponent>(e);
        const std::uint64_t key = e.Pack();

        auto& entry = m_impl->entitySounds[key];
        auto& cachedRaw = m_impl->rawClipPathCache[key];
        const bool pathChanged = (cachedRaw != src->clipPath);
        const bool needReload = (!entry || !entry->initialized || pathChanged);
        if (needReload && !src->clipPath.empty()) {
            const std::string resolvedClip = FileSystem::ResolveAssetPath(src->clipPath);
            if (FileSystem::Exists(resolvedClip)) {
                if (entry && entry->initialized) {
                    ma_sound_uninit(&entry->sound);
                }
                entry = std::make_unique<Impl::ActiveSound>();
                entry->clipPath = resolvedClip;
                cachedRaw = src->clipPath;
                const ma_result res = ma_sound_init_from_file(
                    &m_impl->engine, resolvedClip.c_str(), MA_SOUND_FLAG_DECODE, nullptr, nullptr, &entry->sound
                );
                if (res == MA_SUCCESS) {
                    entry->initialized = true;
                    if (src->playOnStart) src->requestPlay = true;
                } else {
                    VIPTERRA_LOG_WARN("Audio", "Failed to load audio clip: ", resolvedClip);
                    entry->initialized = false;
                }
            }
        }

        if (!entry || !entry->initialized) {
            src->isPlaying = false;
            src->requestPlay = src->requestPause = src->requestStop = false;
            continue;
        }

        const Vec3 pos = tf->GetWorldPosition();
        const float busGain = GetBusVolume(src->bus);
        ma_sound_set_spatialization_enabled(&entry->sound, src->spatial3D ? MA_TRUE : MA_FALSE);
        ma_sound_set_position(&entry->sound, pos.x, pos.y, pos.z);
        ma_sound_set_volume(&entry->sound, std::max(0.0f, src->volume * busGain));
        ma_sound_set_pitch(&entry->sound, std::max(0.05f, src->pitch));
        ma_sound_set_looping(&entry->sound, src->loop ? MA_TRUE : MA_FALSE);
        ma_sound_set_min_distance(&entry->sound, std::max(0.01f, src->minDistance));
        ma_sound_set_max_distance(&entry->sound, std::max(src->minDistance + 0.01f, src->maxDistance));
        ma_attenuation_model att = ma_attenuation_model_inverse;
        if (src->rolloff == AudioRolloff::Linear) att = ma_attenuation_model_linear;
        else if (src->rolloff == AudioRolloff::Exponential) att = ma_attenuation_model_exponential;
        ma_sound_set_attenuation_model(&entry->sound, att);

        if (src->requestStop) {
            ma_sound_stop(&entry->sound);
            ma_sound_seek_to_pcm_frame(&entry->sound, 0);
            src->requestStop = false;
        }
        if (src->requestPause) {
            ma_sound_stop(&entry->sound);
            src->requestPause = false;
        }
        if (src->requestPlay) {
            ma_sound_start(&entry->sound);
            src->requestPlay = false;
        }

        src->isPlaying = (ma_sound_is_playing(&entry->sound) == MA_TRUE);
    }
}

bool AudioEngine::PlayOneShot(const std::string& clipPath, float volume, const Vec3* worldPos) {
    if (!m_initialized || clipPath.empty()) return false;

    // 优先命中内存解码模板缓存，仅首次播放时从磁盘解码，彻底消除点击/脚步卡顿
    auto tmplIt = m_impl->clipCache.find(clipPath);
    if (tmplIt == m_impl->clipCache.end()) {
        const std::string resolved = FileSystem::ResolveAssetPath(clipPath);
        if (!FileSystem::Exists(resolved)) return false;
        auto tmpl = std::make_unique<Impl::ActiveSound>();
        tmpl->clipPath = resolved;
        if (ma_sound_init_from_file(&m_impl->engine, resolved.c_str(),
                                    MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                    nullptr, nullptr, &tmpl->sound) != MA_SUCCESS) {
            return false;
        }
        tmpl->initialized = true;
        tmplIt = m_impl->clipCache.emplace(clipPath, std::move(tmpl)).first;
    }
    Impl::ActiveSound* tmpl = tmplIt->second.get();
    if (!tmpl || !tmpl->initialized) return false;

    // 选用已播完的空闲槽位或按环形指针覆盖最旧槽位，实现真实独立音量与 3D 定位
    Impl::ActiveSound* slot = nullptr;
    for (std::size_t i = 0; i < Impl::kOneShotPoolSize; ++i) {
        const std::size_t idx = (m_impl->nextOneShotSlot + i) % Impl::kOneShotPoolSize;
        auto& candidate = m_impl->oneShotPool[idx];
        if (!candidate.initialized || ma_sound_is_playing(&candidate.sound) == MA_FALSE) {
            slot = &candidate;
            m_impl->nextOneShotSlot = (idx + 1) % Impl::kOneShotPoolSize;
            break;
        }
    }
    if (!slot) {
        slot = &m_impl->oneShotPool[m_impl->nextOneShotSlot];
        m_impl->nextOneShotSlot = (m_impl->nextOneShotSlot + 1) % Impl::kOneShotPoolSize;
    }
    if (slot->initialized) {
        ma_sound_uninit(&slot->sound);
        slot->initialized = false;
    }

    if (ma_sound_init_copy(&m_impl->engine, &tmpl->sound, 0, nullptr, &slot->sound) != MA_SUCCESS) {
        return false;
    }
    slot->initialized = true;
    slot->clipPath = tmpl->clipPath;
    ma_sound_set_volume(&slot->sound, std::max(0.0f, volume * GetBusVolume(AudioBus::SFX)));
    if (worldPos) {
        ma_sound_set_spatialization_enabled(&slot->sound, MA_TRUE);
        ma_sound_set_position(&slot->sound, worldPos->x, worldPos->y, worldPos->z);
    } else {
        ma_sound_set_spatialization_enabled(&slot->sound, MA_FALSE);
    }
    return ma_sound_start(&slot->sound) == MA_SUCCESS;
}

bool AudioEngine::PlayOneShot3D(
    const std::string& clipPath,
    const Vec3& worldPos,
    float volume,
    float pitch,
    float minDistance,
    float maxDistance,
    AudioBus bus,
    AudioRolloff rolloff
) {
    if (!m_initialized || clipPath.empty()) return false;
    auto tmplIt = m_impl->clipCache.find(clipPath);
    if (tmplIt == m_impl->clipCache.end()) {
        const std::string resolved = FileSystem::ResolveAssetPath(clipPath);
        if (!FileSystem::Exists(resolved)) return false;
        auto tmpl = std::make_unique<Impl::ActiveSound>();
        tmpl->clipPath = resolved;
        if (ma_sound_init_from_file(&m_impl->engine, resolved.c_str(),
                                    MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                    nullptr, nullptr, &tmpl->sound) != MA_SUCCESS) {
            return false;
        }
        tmpl->initialized = true;
        tmplIt = m_impl->clipCache.emplace(clipPath, std::move(tmpl)).first;
    }
    Impl::ActiveSound* tmpl = tmplIt->second.get();
    if (!tmpl || !tmpl->initialized) return false;

    Impl::ActiveSound* slot = &m_impl->oneShotPool[m_impl->nextOneShotSlot];
    for (std::size_t i = 0; i < Impl::kOneShotPoolSize; ++i) {
        const std::size_t idx = (m_impl->nextOneShotSlot + i) % Impl::kOneShotPoolSize;
        if (!m_impl->oneShotPool[idx].initialized || ma_sound_is_playing(&m_impl->oneShotPool[idx].sound) == MA_FALSE) {
            slot = &m_impl->oneShotPool[idx];
            m_impl->nextOneShotSlot = (idx + 1) % Impl::kOneShotPoolSize;
            break;
        }
    }
    if (slot->initialized) {
        ma_sound_uninit(&slot->sound);
        slot->initialized = false;
    }
    if (ma_sound_init_copy(&m_impl->engine, &tmpl->sound, 0, nullptr, &slot->sound) != MA_SUCCESS) {
        return false;
    }
    slot->initialized = true;
    slot->clipPath = tmpl->clipPath;
    ma_sound_set_spatialization_enabled(&slot->sound, MA_TRUE);
    ma_sound_set_position(&slot->sound, worldPos.x, worldPos.y, worldPos.z);
    ma_sound_set_volume(&slot->sound, std::max(0.0f, volume * GetBusVolume(bus)));
    ma_sound_set_pitch(&slot->sound, std::max(0.05f, pitch));
    ma_sound_set_min_distance(&slot->sound, std::max(0.01f, minDistance));
    ma_sound_set_max_distance(&slot->sound, std::max(minDistance + 0.01f, maxDistance));
    ma_attenuation_model att = ma_attenuation_model_inverse;
    if (rolloff == AudioRolloff::Linear) att = ma_attenuation_model_linear;
    else if (rolloff == AudioRolloff::Exponential) att = ma_attenuation_model_exponential;
    ma_sound_set_attenuation_model(&slot->sound, att);
    return ma_sound_start(&slot->sound) == MA_SUCCESS;
}

void AudioEngine::SetMasterVolume(float volume) {
    SetBusVolume(AudioBus::Master, volume);
}

void AudioEngine::SetBusVolume(AudioBus bus, float volume) {
    const std::size_t idx = static_cast<std::size_t>(bus);
    if (idx >= m_busVolumes.size()) return;
    m_busVolumes[idx] = std::max(0.0f, volume);
    if (bus == AudioBus::Master && m_initialized) {
        ma_engine_set_volume(&m_impl->engine, m_busVolumes[0]);
    }
}

float AudioEngine::GetBusVolume(AudioBus bus) const noexcept {
    const std::size_t idx = static_cast<std::size_t>(bus);
    return (idx < m_busVolumes.size()) ? m_busVolumes[idx] : 1.0f;
}

void AudioEngine::StopAll() {
    if (!m_initialized) return;
    for (auto& kv : m_impl->entitySounds) {
        if (kv.second && kv.second->initialized) {
            ma_sound_uninit(&kv.second->sound);
            kv.second->initialized = false;
        }
    }
    for (auto& slot : m_impl->oneShotPool) {
        if (slot.initialized) {
            ma_sound_uninit(&slot.sound);
            slot.initialized = false;
        }
    }
    for (auto& mt : m_impl->musicTracks) {
        if (mt.sound.initialized) {
            ma_sound_uninit(&mt.sound.sound);
            mt.sound.initialized = false;
        }
        mt.active = false;
        mt.currentGain = 0.0f;
        mt.targetGain = 0.0f;
    }
    m_currentMusicPath.clear();
    m_impl->rawClipPathCache.clear();
    m_impl->entitySounds.clear();
}

bool AudioEngine::PlayMusic(const std::string& clipPath, float volume, float fadeInSec, bool loop) {
    if (!m_initialized || clipPath.empty()) return false;
    const std::string resolved = FileSystem::ResolveAssetPath(clipPath);
    if (!FileSystem::Exists(resolved)) return false;

    for (auto& mt : m_impl->musicTracks) {
        if (mt.sound.initialized) {
            ma_sound_uninit(&mt.sound.sound);
            mt.sound.initialized = false;
        }
        mt.active = false;
    }

    auto& slot = m_impl->musicTracks[0];
    m_impl->activeMusicSlot = 0;
    if (ma_sound_init_from_file(&m_impl->engine, resolved.c_str(),
                                MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                nullptr, nullptr, &slot.sound.sound) != MA_SUCCESS) {
        return false;
    }
    slot.sound.initialized = true;
    slot.sound.clipPath = resolved;
    slot.active = true;
    slot.targetGain = std::max(0.0f, volume);
    if (fadeInSec > 0.01f) {
        slot.currentGain = 0.0f;
        slot.fadeRate = slot.targetGain / fadeInSec;
    } else {
        slot.currentGain = slot.targetGain;
        slot.fadeRate = 0.0f;
    }
    ma_sound_set_looping(&slot.sound.sound, loop ? MA_TRUE : MA_FALSE);
    ma_sound_set_volume(&slot.sound.sound, slot.currentGain * GetBusVolume(AudioBus::Music));
    if (ma_sound_start(&slot.sound.sound) != MA_SUCCESS) return false;
    m_currentMusicPath = clipPath;
    return true;
}

bool AudioEngine::CrossFadeMusic(const std::string& nextClipPath, float fadeSec, float volume, bool loop) {
    if (!m_initialized || nextClipPath.empty()) return false;
    const std::string resolved = FileSystem::ResolveAssetPath(nextClipPath);
    if (!FileSystem::Exists(resolved)) return false;

    const int oldIdx = m_impl->activeMusicSlot;
    const int newIdx = 1 - oldIdx;
    auto& oldSlot = m_impl->musicTracks[oldIdx];
    auto& newSlot = m_impl->musicTracks[newIdx];

    if (oldSlot.active && oldSlot.sound.initialized) {
        oldSlot.targetGain = 0.0f;
        oldSlot.fadeRate = (fadeSec > 0.01f) ? (std::max(0.1f, oldSlot.currentGain) / fadeSec) : 100.0f;
    }

    if (newSlot.sound.initialized) {
        ma_sound_uninit(&newSlot.sound.sound);
        newSlot.sound.initialized = false;
    }
    if (ma_sound_init_from_file(&m_impl->engine, resolved.c_str(),
                                MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                nullptr, nullptr, &newSlot.sound.sound) != MA_SUCCESS) {
        return false;
    }
    newSlot.sound.initialized = true;
    newSlot.sound.clipPath = resolved;
    newSlot.active = true;
    newSlot.targetGain = std::max(0.0f, volume);
    if (fadeSec > 0.01f) {
        newSlot.currentGain = 0.0f;
        newSlot.fadeRate = newSlot.targetGain / fadeSec;
    } else {
        newSlot.currentGain = newSlot.targetGain;
        newSlot.fadeRate = 0.0f;
    }
    ma_sound_set_looping(&newSlot.sound.sound, loop ? MA_TRUE : MA_FALSE);
    ma_sound_set_volume(&newSlot.sound.sound, newSlot.currentGain * GetBusVolume(AudioBus::Music));
    if (ma_sound_start(&newSlot.sound.sound) != MA_SUCCESS) return false;

    m_impl->activeMusicSlot = newIdx;
    m_currentMusicPath = nextClipPath;
    return true;
}

void AudioEngine::StopMusic(float fadeOutSec) {
    if (!m_initialized) return;
    for (auto& mt : m_impl->musicTracks) {
        if (mt.active && mt.sound.initialized) {
            if (fadeOutSec <= 0.01f) {
                ma_sound_stop(&mt.sound.sound);
                ma_sound_uninit(&mt.sound.sound);
                mt.sound.initialized = false;
                mt.active = false;
                mt.currentGain = 0.0f;
            } else {
                mt.targetGain = 0.0f;
                mt.fadeRate = std::max(0.1f, mt.currentGain) / fadeOutSec;
            }
        }
    }
    m_currentMusicPath.clear();
}

void AudioEngine::UpdateMusicFade(float deltaTime) {
    if (!m_initialized || deltaTime <= 0.0f) return;
    const float busGain = GetBusVolume(AudioBus::Music);
    for (auto& mt : m_impl->musicTracks) {
        if (!mt.active || !mt.sound.initialized) continue;
        if (mt.currentGain < mt.targetGain) {
            mt.currentGain = std::min(mt.targetGain, mt.currentGain + mt.fadeRate * deltaTime);
        } else if (mt.currentGain > mt.targetGain) {
            mt.currentGain = std::max(mt.targetGain, mt.currentGain - mt.fadeRate * deltaTime);
            if (mt.currentGain <= 0.001f && mt.targetGain <= 0.001f) {
                ma_sound_stop(&mt.sound.sound);
                ma_sound_uninit(&mt.sound.sound);
                mt.sound.initialized = false;
                mt.active = false;
                continue;
            }
        }
        ma_sound_set_volume(&mt.sound.sound, mt.currentGain * busGain);
    }
}

bool AudioEngine::IsMusicPlaying() const noexcept {
    if (!m_initialized) return false;
    const auto& mt = m_impl->musicTracks[m_impl->activeMusicSlot];
    return mt.active && mt.sound.initialized && (ma_sound_is_playing(&mt.sound.sound) == MA_TRUE);
}

void AudioEngine::Shutdown() {
    if (!m_initialized) return;
    StopAll();
    for (auto& kv : m_impl->clipCache) {
        if (kv.second && kv.second->initialized) {
            ma_sound_uninit(&kv.second->sound);
            kv.second->initialized = false;
        }
    }
    m_impl->clipCache.clear();
    ma_engine_uninit(&m_impl->engine);
    m_initialized = false;
}

} // namespace vipterra
