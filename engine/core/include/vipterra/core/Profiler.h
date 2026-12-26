#pragma once
/**
 * @file Profiler.h
 * @brief 零外部依赖轻量化帧性能剖析器（分系统 CPU 计时、帧分布 p50/p95/p99/1% Low 与 OS 内存采样）
 */

#include <array>
#include <chrono>
#include <cstdint>

namespace vipterra {

enum class ProfileBucket : std::uint8_t {
    FrameTotal = 0,
    Network,
    Streamer,
    Terrain,
    Physics,
    Ballistics,
    Navigation,
    Ai,
    Combat,
    Scripts,
    Particles,
    Animation,
    Camera,
    Audio,
    Voxel,
    RenderCollect,
    RenderSubmit,
    Present,
    Count
};

struct FramePercentiles {
    float lastFrameMs = 0.0f;
    float p50Ms = 0.0f;
    float p95Ms = 0.0f;
    float p99Ms = 0.0f;
    float avgFps = 0.0f;
    float onePercentLowFps = 0.0f;
    std::uint64_t rssBytes = 0;
    std::uint32_t sampleCount = 0;
};

class FrameProfiler {
public:
    static constexpr std::size_t kBucketCount = static_cast<std::size_t>(ProfileBucket::Count);
    static constexpr std::size_t kHistoryCapacity = 256;

    static FrameProfiler& Instance() noexcept;

    void BeginFrame() noexcept;
    void EndFrame() noexcept;

    void AddSample(ProfileBucket bucket, float ms) noexcept;
    float GetLastBucketMs(ProfileBucket bucket) const noexcept;
    static const char* BucketName(ProfileBucket bucket) noexcept;

    FramePercentiles ComputeStats() const noexcept;
    static std::uint64_t GetProcessRssBytes() noexcept;

    void Reset() noexcept;

private:
    std::chrono::steady_clock::time_point m_frameStart{};
    std::array<float, kBucketCount> m_currentBuckets{};
    std::array<float, kBucketCount> m_lastBuckets{};
    std::array<float, kHistoryCapacity> m_frameHistoryMs{};
    std::size_t m_historyCursor = 0;
    std::size_t m_historyCount = 0;
};

class ScopedProfileTimer {
public:
    explicit ScopedProfileTimer(ProfileBucket bucket) noexcept
        : m_bucket(bucket), m_start(std::chrono::steady_clock::now()) {}
    ~ScopedProfileTimer() noexcept {
        const auto end = std::chrono::steady_clock::now();
        const float ms = std::chrono::duration<float, std::milli>(end - m_start).count();
        FrameProfiler::Instance().AddSample(m_bucket, ms);
    }

    ScopedProfileTimer(const ScopedProfileTimer&) = delete;
    ScopedProfileTimer& operator=(const ScopedProfileTimer&) = delete;

private:
    ProfileBucket m_bucket;
    std::chrono::steady_clock::time_point m_start;
};

} // namespace vipterra

#define VIPTERRA_PROFILE_CONCAT_INNER(a, b) a##b
#define VIPTERRA_PROFILE_CONCAT(a, b) VIPTERRA_PROFILE_CONCAT_INNER(a, b)
#define VIPTERRA_PROFILE_SCOPE(bucket) ::vipterra::ScopedProfileTimer VIPTERRA_PROFILE_CONCAT(_vipProfileTimer_, __LINE__)(bucket)
