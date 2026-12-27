#pragma once
/**
 * @file Profiler.h
 * @brief 零外部依赖轻量化帧性能剖析器（分系统 CPU 计时、帧分布 p50/p95/p99/1% Low 与 OS 内存采样）
 */

#include <array>
#include <chrono>
#include <cstdint>
#include <string>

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
    GpuWait,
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
    std::uint64_t gpuMemoryBytes = 0;
    float streamBudgetSpentMs = 0.0f;
    std::uint32_t streamPendingAsync = 0;
    std::uint32_t streamLoadedCells = 0;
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

    /// 记录估算 GPU 显存占用（字节）
    void SetGpuMemoryBytes(std::uint64_t bytes) noexcept;
    /// 记录流式预算消耗与当前在途/已加载单元数
    void SetStreamingBudgetStats(float spentMs, std::uint32_t pendingAsync, std::uint32_t loadedCells) noexcept;
    /// 导出当前各分系统耗时、帧百分位、内存与流式统计为 JSON 字符串
    std::string DumpSummaryJson() const;

    void Reset() noexcept;

private:
    std::chrono::steady_clock::time_point m_frameStart{};
    std::array<float, kBucketCount> m_currentBuckets{};
    std::array<float, kBucketCount> m_lastBuckets{};
    std::array<float, kHistoryCapacity> m_frameHistoryMs{};
    std::size_t m_historyCursor = 0;
    std::size_t m_historyCount = 0;
    std::uint64_t m_gpuMemoryBytes = 0;
    float m_streamBudgetSpentMs = 0.0f;
    std::uint32_t m_streamPendingAsync = 0;
    std::uint32_t m_streamLoadedCells = 0;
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
