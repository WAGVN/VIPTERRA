/**
 * @file AudioEngine.cpp
 * @brief 基于 miniaudio 的跨平台 3D 空间音频引擎实现
 */

#include "vipterra/audio/AudioEngine.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/JobSystem.h"
#include "vipterra/core/Log.h"

#include <miniaudio.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <future>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace vipterra {

namespace {

Vec3 SafeNormalizeOr(const Vec3& v, const Vec3& fallback) noexcept {
    const float len2 = glm::length2(v);
    if (len2 <= 1e-12f) return fallback;
    return v * (1.0f / std::sqrt(len2));
}

ma_result InitSoundFromUtf8File(
    ma_engine* engine,
    const std::string& utf8Path,
    ma_uint32 flags,
    ma_sound* outSound
) {
#ifdef _WIN32
    if (!utf8Path.empty()) {
        const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            std::wstring wpath(static_cast<std::size_t>(wlen), L'\0');
            if (MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, wpath.data(), wlen) > 0) {
                return ma_sound_init_from_file_w(engine, wpath.c_str(), flags, nullptr, nullptr, outSound);
            }
        }
    }
#endif
    return ma_sound_init_from_file(engine, utf8Path.c_str(), flags, nullptr, nullptr, outSound);
}

} // namespace

struct AudioEngine::Impl {
    ma_engine engine{};

    struct ActiveSound {
        ma_sound sound{};
        std::string clipPath;
        bool initialized = false;
        std::shared_ptr<ActiveSound> templateRef;

        ActiveSound() = default;
        ActiveSound(const ActiveSound&) = delete;
        ActiveSound& operator=(const ActiveSound&) = delete;
        ActiveSound(ActiveSound&&) = delete;
        ActiveSound& operator=(ActiveSound&&) = delete;

        void Uninit() noexcept {
            if (initialized) {
                ma_sound_uninit(&sound);
                initialized = false;
            }
            templateRef.reset();
        }

        ~ActiveSound() {
            Uninit();
        }
    };

    struct EntitySlot {
        Entity entity = Entity::Null();
        std::unique_ptr<ActiveSound> active;
        std::string rawClipPath;
        bool loadFailed = false;
        std::string failedRawPath;

        // 脏参数缓存：仅参数变化时调用 ma_sound_set_*
        bool paramsCached = false;
        bool spatial = true;
        Vec3 pos{0.0f};
        float gain = -1.0f;
        float pitch = -1.0f;
        bool loop = false;
        float minDist = -1.0f;
        float maxDist = -1.0f;
        float rolloffFactor = -1.0f;
        AudioRolloff rolloff = AudioRolloff::Inverse;
    };

    struct ClipCacheEntry {
        std::shared_ptr<ActiveSound> tmpl;
        std::uint64_t lastUsedTick = 0;
    };

    std::vector<EntitySlot> entitySlots;
    std::vector<std::uint32_t> activeSlotIndices;

    bool listenerCached = false;
    Vec3 listenerPos{0.0f};
    Vec3 listenerFwd{0.0f, 0.0f, -1.0f};
    Vec3 listenerUp{0.0f, 1.0f, 0.0f};
    float listenerMasterGain = 1.0f;

    std::mutex clipCacheMutex;
    std::unordered_map<std::string, ClipCacheEntry> clipCache;
    std::uint64_t clipUseTick = 1;
    static constexpr std::size_t kMaxClipCacheSize = 128;

    static constexpr std::size_t kInitialOneShotPoolSize = 16;
    static constexpr std::size_t kMaxOneShotPoolSize = 64;
    std::vector<std::unique_ptr<ActiveSound>> oneShotPool;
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

    std::shared_ptr<std::atomic<bool>> aliveFlag = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> shuttingDown{false};
    std::mutex pendingPreloadMutex;
    std::vector<std::future<void>> pendingPreloads;

    std::shared_ptr<ActiveSound> AcquireOneShotTemplate(const std::string& clipPath) {
        if (clipPath.empty()) return nullptr;
        {
            std::lock_guard<std::mutex> lock(clipCacheMutex);
            auto it = clipCache.find(clipPath);
            if (it != clipCache.end() && it->second.tmpl && it->second.tmpl->initialized) {
                it->second.lastUsedTick = clipUseTick++;
                return it->second.tmpl;
            }
        }

        const std::string resolved = FileSystem::ResolveAssetPath(clipPath);
        if (!FileSystem::Exists(resolved)) return nullptr;

        auto tmpl = std::make_shared<ActiveSound>();
        tmpl->clipPath = resolved;
        if (InitSoundFromUtf8File(
                &engine, resolved,
                MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_SPATIALIZATION | MA_SOUND_FLAG_NO_DEFAULT_ATTACHMENT,
                &tmpl->sound) != MA_SUCCESS) {
            return nullptr;
        }
        tmpl->initialized = true;

        std::lock_guard<std::mutex> lock(clipCacheMutex);
        if (auto it = clipCache.find(clipPath); it != clipCache.end() && it->second.tmpl && it->second.tmpl->initialized) {
            return it->second.tmpl; // tmpl 退出作用域由析构安全释放，不持锁外释放他方引用
        }

        while (clipCache.size() >= kMaxClipCacheSize) {
            auto victim = clipCache.begin();
            for (auto it = clipCache.begin(); it != clipCache.end(); ++it) {
                if (it->second.lastUsedTick < victim->second.lastUsedTick) {
                    victim = it;
                }
            }
            if (victim != clipCache.end()) {
                // 仅从缓存表移除；若仍有 one-shot 持有 shared_ptr，则延后至全部播放实例释放时安全 uninit
                clipCache.erase(victim);
            } else {
                break;
            }
        }

        ClipCacheEntry entry;
        entry.tmpl = std::move(tmpl);
        entry.lastUsedTick = clipUseTick++;
        auto [insIt, ok] = clipCache.emplace(clipPath, std::move(entry));
        return insIt->second.tmpl;
    }

    ActiveSound* AllocateOneShotSlot() {
        const std::size_t n = oneShotPool.size();
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t idx = (nextOneShotSlot + i) % n;
            auto& cand = oneShotPool[idx];
            if (!cand->initialized || ma_sound_is_playing(&cand->sound) == MA_FALSE) {
                nextOneShotSlot = (idx + 1) % n;
                return cand.get();
            }
        }
        if (oneShotPool.size() < kMaxOneShotPoolSize) {
            oneShotPool.push_back(std::make_unique<ActiveSound>());
            nextOneShotSlot = 0;
            return oneShotPool.back().get();
        }
        auto* fallback = oneShotPool[nextOneShotSlot].get();
        nextOneShotSlot = (nextOneShotSlot + 1) % oneShotPool.size();
        return fallback;
    }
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

    m_impl->aliveFlag = std::make_shared<std::atomic<bool>>(true);
    m_impl->shuttingDown.store(false, std::memory_order_release);
    m_impl->oneShotPool.reserve(Impl::kMaxOneShotPoolSize);
    for (std::size_t i = 0; i < Impl::kInitialOneShotPoolSize; ++i) {
        m_impl->oneShotPool.push_back(std::make_unique<Impl::ActiveSound>());
    }
    m_impl->listenerCached = false;

    ma_engine_set_volume(&m_impl->engine, m_busVolumes[0]);
    m_initialized = true;
    VIPTERRA_LOG_INFO("Audio", "miniaudio 3D audio system initialized | Backend: ",
                      m_usingNullBackend ? "Null (headless/silent)" : "Native Audio Device");
    return true;
}

bool AudioEngine::PreloadClip(const std::string& clipPath, bool async) {
    if (!m_initialized || clipPath.empty() || m_impl->shuttingDown.load(std::memory_order_acquire)) return false;
    if (!async) {
        return m_impl->AcquireOneShotTemplate(clipPath) != nullptr;
    }
    std::lock_guard<std::mutex> lock(m_impl->pendingPreloadMutex);
    // 清理已完成的 future 避免长驻堆积
    for (auto it = m_impl->pendingPreloads.begin(); it != m_impl->pendingPreloads.end(); ) {
        if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            it = m_impl->pendingPreloads.erase(it);
        } else {
            ++it;
        }
    }
    auto alive = m_impl->aliveFlag;
    Impl* implPtr = m_impl.get();
    m_impl->pendingPreloads.push_back(JobSystem::Instance().Submit([implPtr, alive, clipPath]() {
        if (!alive->load(std::memory_order_acquire) || implPtr->shuttingDown.load(std::memory_order_acquire)) return;
        implPtr->AcquireOneShotTemplate(clipPath);
    }));
    return true;
}

void AudioEngine::ShiftOrigin(const Vec3& shiftDelta) {
    if (!m_initialized) return;
    if (m_impl->listenerCached) {
        m_impl->listenerPos += shiftDelta;
        ma_engine_listener_set_position(
            &m_impl->engine, 0,
            m_impl->listenerPos.x, m_impl->listenerPos.y, m_impl->listenerPos.z
        );
    }
    for (std::uint32_t slotIdx : m_impl->activeSlotIndices) {
        if (slotIdx >= m_impl->entitySlots.size()) continue;
        auto& slot = m_impl->entitySlots[slotIdx];
        if (!slot.active || !slot.active->initialized || !slot.spatial) continue;
        slot.pos += shiftDelta;
        ma_sound_set_position(&slot.active->sound, slot.pos.x, slot.pos.y, slot.pos.z);
    }
    for (auto& oneShot : m_impl->oneShotPool) {
        if (!oneShot || !oneShot->initialized) continue;
        if (ma_sound_is_playing(&oneShot->sound) == MA_FALSE) continue;
        if (ma_sound_is_spatialization_enabled(&oneShot->sound) == MA_FALSE) continue;
        const ma_vec3f p = ma_sound_get_position(&oneShot->sound);
        ma_sound_set_position(&oneShot->sound, p.x + shiftDelta.x, p.y + shiftDelta.y, p.z + shiftDelta.z);
    }
}

void AudioEngine::Update(World& world) {
    if (!m_initialized) return;

    // 1. 同步主 3D 听者位姿（从世界变换矩阵提取方向以兼容父子层级节点）
    if (const auto* listenerPool = world.GetPool<AudioListenerComponent>()) {
        const auto& lEntities = listenerPool->Entities();
        const auto& lData = listenerPool->Data();
        for (std::size_t i = 0; i < lEntities.size(); ++i) {
            if (!lData[i].isPrimary || !world.IsAlive(lEntities[i])) continue;
            if (const auto* tf = world.GetComponent<TransformComponent>(lEntities[i])) {
                const Vec3 pos = tf->GetWorldPosition();
                const Mat3 rotMat(tf->worldMatrix);
                const Vec3 fwd = SafeNormalizeOr(rotMat * Vec3(0.0f, 0.0f, -1.0f), Vec3(0.0f, 0.0f, -1.0f));
                const Vec3 up = SafeNormalizeOr(rotMat * Vec3(0.0f, 1.0f, 0.0f), Vec3(0.0f, 1.0f, 0.0f));
                if (!m_impl->listenerCached ||
                    pos != m_impl->listenerPos ||
                    fwd != m_impl->listenerFwd ||
                    up != m_impl->listenerUp) {
                    ma_engine_listener_set_position(&m_impl->engine, 0, pos.x, pos.y, pos.z);
                    ma_engine_listener_set_direction(&m_impl->engine, 0, fwd.x, fwd.y, fwd.z);
                    ma_engine_listener_set_world_up(&m_impl->engine, 0, up.x, up.y, up.z);
                    m_impl->listenerPos = pos;
                    m_impl->listenerFwd = fwd;
                    m_impl->listenerUp = up;
                    m_impl->listenerCached = true;
                }
                const float newListenerGain = std::max(0.0f, lData[i].masterGain);
                if (newListenerGain != m_impl->listenerMasterGain) {
                    m_impl->listenerMasterGain = newListenerGain;
                    ma_engine_set_volume(&m_impl->engine, std::max(0.0f, m_busVolumes[0] * m_impl->listenerMasterGain));
                }
                break;
            }
        }
    }

    // 2. 清理已销毁实体或已卸载 AudioSourceComponent 的声音句柄（仅扫描活跃索引数组）
    auto& activeIndices = m_impl->activeSlotIndices;
    for (std::size_t i = 0; i < activeIndices.size(); ) {
        const std::uint32_t slotIdx = activeIndices[i];
        auto& slot = m_impl->entitySlots[slotIdx];
        if (!world.IsAlive(slot.entity) || !world.HasComponent<AudioSourceComponent>(slot.entity)) {
            if (slot.active) {
                slot.active->Uninit();
            }
            slot = Impl::EntitySlot{};
            activeIndices[i] = activeIndices.back();
            activeIndices.pop_back();
        } else {
            ++i;
        }
    }

    // 3. 同步所有实体 AudioSourceComponent 参数与播放命令
    auto* srcPool = world.GetPool<AudioSourceComponent>();
    if (!srcPool || srcPool->Size() == 0) return;

    const auto& srcEntities = srcPool->Entities();
    auto& srcData = srcPool->Data();
    for (std::size_t i = 0; i < srcEntities.size(); ++i) {
        const Entity e = srcEntities[i];
        if (!world.IsAlive(e)) continue;
        const auto* tf = world.GetComponent<TransformComponent>(e);
        if (!tf) continue;

        auto& src = srcData[i];
        if (e.index >= m_impl->entitySlots.size()) {
            m_impl->entitySlots.resize(static_cast<std::size_t>(e.index) + 1);
        }
        auto& slot = m_impl->entitySlots[e.index];
        if (slot.entity != e) {
            if (slot.active) {
                slot.active->Uninit();
            }
            slot = Impl::EntitySlot{};
            slot.entity = e;
            activeIndices.push_back(e.index);
        }

        if (src.clipPath.empty()) {
            if (slot.active) {
                slot.active->Uninit();
                slot.active.reset();
            }
            slot.rawClipPath.clear();
            slot.loadFailed = false;
            slot.failedRawPath.clear();
            slot.paramsCached = false;
            src.isPlaying = false;
            src.requestPlay = src.requestPause = src.requestStop = false;
            continue;
        }

        const bool pathChanged = (slot.rawClipPath != src.clipPath);
        if (pathChanged) {
            slot.loadFailed = false;
            slot.failedRawPath.clear();
            slot.paramsCached = false;
        }

        const bool needReload = (!slot.active || !slot.active->initialized || pathChanged);
        if (needReload && !(slot.loadFailed && slot.failedRawPath == src.clipPath)) {
            const std::string resolvedClip = FileSystem::ResolveAssetPath(src.clipPath);
            if (FileSystem::Exists(resolvedClip)) {
                if (slot.active) {
                    slot.active->Uninit();
                }
                slot.active = std::make_unique<Impl::ActiveSound>();
                slot.active->clipPath = resolvedClip;
                slot.rawClipPath = src.clipPath;
                const ma_result res = InitSoundFromUtf8File(
                    &m_impl->engine, resolvedClip, MA_SOUND_FLAG_DECODE, &slot.active->sound
                );
                if (res == MA_SUCCESS) {
                    slot.active->initialized = true;
                    slot.loadFailed = false;
                    slot.paramsCached = false;
                    if (src.playOnStart) src.requestPlay = true;
                } else {
                    VIPTERRA_LOG_WARN("Audio", "Failed to load audio clip: ", resolvedClip);
                    slot.active->initialized = false;
                    slot.loadFailed = true;
                    slot.failedRawPath = src.clipPath;
                }
            } else {
                slot.rawClipPath = src.clipPath;
                slot.loadFailed = true;
                slot.failedRawPath = src.clipPath;
            }
        }

        if (!slot.active || !slot.active->initialized) {
            src.isPlaying = false;
            src.requestPlay = src.requestPause = src.requestStop = false;
            continue;
        }

        ma_sound* snd = &slot.active->sound;
        const Vec3 pos = tf->GetWorldPosition();
        // ma_engine 已全局应用 AudioBus::Master，此处仅叠加子总线避免 Master 重复相乘
        const float busGain = (src.bus == AudioBus::Master) ? 1.0f : GetBusVolume(src.bus);
        const float finalGain = std::max(0.0f, src.volume * busGain);
        const float finalPitch = std::max(0.05f, src.pitch);
        const float minD = std::max(0.01f, src.minDistance);
        const float maxD = std::max(minD + 0.01f, src.maxDistance);

        if (!slot.paramsCached || slot.spatial != src.spatial3D) {
            ma_sound_set_spatialization_enabled(snd, src.spatial3D ? MA_TRUE : MA_FALSE);
            slot.spatial = src.spatial3D;
        }
        if (!slot.paramsCached || slot.pos != pos) {
            ma_sound_set_position(snd, pos.x, pos.y, pos.z);
            slot.pos = pos;
        }
        if (!slot.paramsCached || slot.gain != finalGain) {
            ma_sound_set_volume(snd, finalGain);
            slot.gain = finalGain;
        }
        if (!slot.paramsCached || slot.pitch != finalPitch) {
            ma_sound_set_pitch(snd, finalPitch);
            slot.pitch = finalPitch;
        }
        if (!slot.paramsCached || slot.loop != src.loop) {
            ma_sound_set_looping(snd, src.loop ? MA_TRUE : MA_FALSE);
            slot.loop = src.loop;
        }
        if (!slot.paramsCached || slot.minDist != minD) {
            ma_sound_set_min_distance(snd, minD);
            slot.minDist = minD;
        }
        if (!slot.paramsCached || slot.maxDist != maxD) {
            ma_sound_set_max_distance(snd, maxD);
            slot.maxDist = maxD;
        }
        const float factor = std::max(0.0f, src.rolloffFactor);
        if (!slot.paramsCached || slot.rolloffFactor != factor) {
            ma_sound_set_rolloff(snd, factor);
            slot.rolloffFactor = factor;
        }
        if (!slot.paramsCached || slot.rolloff != src.rolloff) {
            ma_attenuation_model att = ma_attenuation_model_inverse;
            if (src.rolloff == AudioRolloff::Linear) att = ma_attenuation_model_linear;
            else if (src.rolloff == AudioRolloff::Exponential) att = ma_attenuation_model_exponential;
            ma_sound_set_attenuation_model(snd, att);
            slot.rolloff = src.rolloff;
        }
        slot.paramsCached = true;

        if (src.requestStop) {
            ma_sound_stop(snd);
            ma_sound_seek_to_pcm_frame(snd, 0);
            src.requestStop = false;
        }
        if (src.requestPause) {
            ma_sound_stop(snd);
            src.requestPause = false;
        }
        if (src.requestPlay) {
            if (ma_sound_at_end(snd) == MA_TRUE) {
                ma_sound_seek_to_pcm_frame(snd, 0);
            }
            ma_sound_start(snd);
            src.requestPlay = false;
        }

        src.isPlaying = (ma_sound_is_playing(snd) == MA_TRUE);
    }
}

bool AudioEngine::PlayOneShot(const std::string& clipPath, float volume, const Vec3* worldPos) {
    if (!m_initialized || clipPath.empty()) return false;
    std::shared_ptr<Impl::ActiveSound> tmpl = m_impl->AcquireOneShotTemplate(clipPath);
    if (!tmpl || !tmpl->initialized) return false;

    Impl::ActiveSound* slot = m_impl->AllocateOneShotSlot();
    if (!slot) return false;
    slot->Uninit();

    if (ma_sound_init_copy(&m_impl->engine, &tmpl->sound, 0, nullptr, &slot->sound) != MA_SUCCESS) {
        return false;
    }
    slot->initialized = true;
    slot->clipPath = tmpl->clipPath;
    slot->templateRef = std::move(tmpl);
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
    std::shared_ptr<Impl::ActiveSound> tmpl = m_impl->AcquireOneShotTemplate(clipPath);
    if (!tmpl || !tmpl->initialized) return false;

    Impl::ActiveSound* slot = m_impl->AllocateOneShotSlot();
    if (!slot) return false;
    slot->Uninit();

    if (ma_sound_init_copy(&m_impl->engine, &tmpl->sound, 0, nullptr, &slot->sound) != MA_SUCCESS) {
        return false;
    }
    slot->initialized = true;
    slot->clipPath = tmpl->clipPath;
    slot->templateRef = std::move(tmpl);
    ma_sound_set_spatialization_enabled(&slot->sound, MA_TRUE);
    ma_sound_set_position(&slot->sound, worldPos.x, worldPos.y, worldPos.z);
    ma_sound_set_volume(&slot->sound, std::max(0.0f, volume * ((bus == AudioBus::Master) ? 1.0f : GetBusVolume(bus))));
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
        ma_engine_set_volume(&m_impl->engine, std::max(0.0f, m_busVolumes[0] * m_impl->listenerMasterGain));
    }
}

float AudioEngine::GetBusVolume(AudioBus bus) const noexcept {
    const std::size_t idx = static_cast<std::size_t>(bus);
    return (idx < m_busVolumes.size()) ? m_busVolumes[idx] : 1.0f;
}

void AudioEngine::StopAll() {
    if (!m_initialized) return;
    for (std::uint32_t slotIdx : m_impl->activeSlotIndices) {
        auto& slot = m_impl->entitySlots[slotIdx];
        if (slot.active) {
            slot.active->Uninit();
        }
        slot = Impl::EntitySlot{};
    }
    m_impl->activeSlotIndices.clear();
    for (auto& slotPtr : m_impl->oneShotPool) {
        if (slotPtr) {
            slotPtr->Uninit();
        }
    }
    for (auto& mt : m_impl->musicTracks) {
        mt.sound.Uninit();
        mt.active = false;
        mt.currentGain = 0.0f;
        mt.targetGain = 0.0f;
    }
    m_currentMusicPath.clear();
}

bool AudioEngine::PlayMusic(const std::string& clipPath, float volume, float fadeInSec, bool loop) {
    if (!m_initialized || clipPath.empty()) return false;
    const std::string resolved = FileSystem::ResolveAssetPath(clipPath);
    if (!FileSystem::Exists(resolved)) return false;

    for (auto& mt : m_impl->musicTracks) {
        mt.sound.Uninit();
        mt.active = false;
    }

    auto& slot = m_impl->musicTracks[0];
    m_impl->activeMusicSlot = 0;
    if (InitSoundFromUtf8File(&m_impl->engine, resolved,
                                MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                &slot.sound.sound) != MA_SUCCESS) {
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
    if (ma_sound_start(&slot.sound.sound) != MA_SUCCESS) {
        slot.sound.Uninit();
        slot.active = false;
        return false;
    }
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

    newSlot.sound.Uninit();
    newSlot.active = false;
    if (InitSoundFromUtf8File(&m_impl->engine, resolved,
                                MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                &newSlot.sound.sound) != MA_SUCCESS) {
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
    if (ma_sound_start(&newSlot.sound.sound) != MA_SUCCESS) {
        newSlot.sound.Uninit();
        newSlot.active = false;
        return false;
    }

    if (oldSlot.active && oldSlot.sound.initialized) {
        oldSlot.targetGain = 0.0f;
        oldSlot.fadeRate = (fadeSec > 0.01f) ? (std::max(0.1f, oldSlot.currentGain) / fadeSec) : 100.0f;
    }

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
                mt.sound.Uninit();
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
        }
        if (mt.targetGain <= 0.001f && mt.currentGain <= 0.001f) {
            mt.currentGain = 0.0f;
            ma_sound_stop(&mt.sound.sound);
            mt.sound.Uninit();
            mt.active = false;
            continue;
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
    m_impl->shuttingDown.store(true, std::memory_order_release);
    if (m_impl->aliveFlag) {
        m_impl->aliveFlag->store(false, std::memory_order_release);
    }
    {
        std::vector<std::future<void>> pending;
        {
            std::lock_guard<std::mutex> lock(m_impl->pendingPreloadMutex);
            pending.swap(m_impl->pendingPreloads);
        }
        for (auto& fut : pending) {
            if (fut.valid()) {
                fut.wait();
            }
        }
    }
    StopAll();
    m_impl->oneShotPool.clear();
    m_impl->entitySlots.clear();
    std::vector<std::shared_ptr<Impl::ActiveSound>> cachedToRelease;
    {
        std::lock_guard<std::mutex> lock(m_impl->clipCacheMutex);
        cachedToRelease.reserve(m_impl->clipCache.size());
        for (auto& kv : m_impl->clipCache) {
            cachedToRelease.push_back(std::move(kv.second.tmpl));
        }
        m_impl->clipCache.clear();
    }
    for (auto& tmpl : cachedToRelease) {
        if (tmpl) tmpl->Uninit();
    }
    cachedToRelease.clear();
    ma_engine_uninit(&m_impl->engine);
    m_initialized = false;
}

} // namespace vipterra
