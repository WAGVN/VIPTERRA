/**
 * @file Profiler.cpp
 * @brief 轻量化分系统 CPU 计时、帧分布统计与跨平台进程内存采样实现
 */

#include "vipterra/core/Profiler.h"

#include <algorithm>
#include <array>
#include <iomanip>
#include <sstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#else
#include <cstdio>
#include <unistd.h>
#endif

namespace vipterra {

FrameProfiler& FrameProfiler::Instance() noexcept {
    static FrameProfiler s_instance;
    return s_instance;
}

void FrameProfiler::BeginFrame() noexcept {
    m_currentBuckets.fill(0.0f);
    m_frameStart = std::chrono::steady_clock::now();
}

void FrameProfiler::EndFrame() noexcept {
    const auto now = std::chrono::steady_clock::now();
    const float totalMs = std::chrono::duration<float, std::milli>(now - m_frameStart).count();
    m_currentBuckets[static_cast<std::size_t>(ProfileBucket::FrameTotal)] = totalMs;
    m_lastBuckets = m_currentBuckets;

    m_frameHistoryMs[m_historyCursor] = totalMs;
    m_historyCursor = (m_historyCursor + 1u) % kHistoryCapacity;
    if (m_historyCount < kHistoryCapacity) ++m_historyCount;
}

void FrameProfiler::AddSample(ProfileBucket bucket, float ms) noexcept {
    const std::size_t idx = static_cast<std::size_t>(bucket);
    if (idx < kBucketCount) {
        m_currentBuckets[idx] += ms;
    }
}

float FrameProfiler::GetLastBucketMs(ProfileBucket bucket) const noexcept {
    const std::size_t idx = static_cast<std::size_t>(bucket);
    return (idx < kBucketCount) ? m_lastBuckets[idx] : 0.0f;
}

const char* FrameProfiler::BucketName(ProfileBucket bucket) noexcept {
    switch (bucket) {
        case ProfileBucket::FrameTotal:    return "FrameTotal";
        case ProfileBucket::Network:       return "Network";
        case ProfileBucket::Streamer:      return "Streamer";
        case ProfileBucket::Terrain:       return "Terrain";
        case ProfileBucket::Physics:       return "Physics";
        case ProfileBucket::Ballistics:    return "Ballistics";
        case ProfileBucket::Navigation:    return "Navigation";
        case ProfileBucket::Ai:            return "AI";
        case ProfileBucket::Combat:        return "Combat";
        case ProfileBucket::Scripts:       return "Scripts";
        case ProfileBucket::Particles:     return "Particles";
        case ProfileBucket::Animation:     return "Animation";
        case ProfileBucket::Camera:        return "Camera";
        case ProfileBucket::Audio:         return "Audio";
        case ProfileBucket::Voxel:         return "Voxel";
        case ProfileBucket::RenderCollect: return "RenderCollect";
        case ProfileBucket::RenderSubmit:  return "RenderSubmit";
        case ProfileBucket::GpuWait:       return "GpuWait";
        case ProfileBucket::Present:       return "Present";
        default:                           return "Unknown";
    }
}

FramePercentiles FrameProfiler::ComputeStats() const noexcept {
    FramePercentiles out;
    out.rssBytes = GetProcessRssBytes();
    out.gpuMemoryBytes = m_gpuMemoryBytes;
    out.streamBudgetSpentMs = m_streamBudgetSpentMs;
    out.streamPendingAsync = m_streamPendingAsync;
    out.streamLoadedCells = m_streamLoadedCells;
    out.lastFrameMs = GetLastBucketMs(ProfileBucket::FrameTotal);
    out.sampleCount = static_cast<std::uint32_t>(m_historyCount);
    if (m_historyCount == 0) return out;

    std::array<float, kHistoryCapacity> sorted{};
    double sum = 0.0;
    for (std::size_t i = 0; i < m_historyCount; ++i) {
        sorted[i] = m_frameHistoryMs[i];
        sum += static_cast<double>(sorted[i]);
    }
    std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(m_historyCount));

    auto atPct = [&](double p) -> float {
        const std::size_t idx = std::min<std::size_t>(
            m_historyCount - 1u,
            static_cast<std::size_t>(p * static_cast<double>(m_historyCount - 1u))
        );
        return sorted[idx];
    };

    out.p50Ms = atPct(0.50);
    out.p95Ms = atPct(0.95);
    out.p99Ms = atPct(0.99);

    const double meanMs = sum / static_cast<double>(m_historyCount);
    out.avgFps = (meanMs > 1e-4) ? static_cast<float>(1000.0 / meanMs) : 0.0f;

    // 1% Low FPS：取最慢 1%（至少 1 帧）样本的平均耗时求倒数
    const std::size_t worstCount = std::max<std::size_t>(1u, m_historyCount / 100u);
    double worstSum = 0.0;
    for (std::size_t i = m_historyCount - worstCount; i < m_historyCount; ++i) {
        worstSum += static_cast<double>(sorted[i]);
    }
    const double worstMeanMs = worstSum / static_cast<double>(worstCount);
    out.onePercentLowFps = (worstMeanMs > 1e-4) ? static_cast<float>(1000.0 / worstMeanMs) : 0.0f;
    return out;
}

std::uint64_t FrameProfiler::GetProcessRssBytes() noexcept {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return static_cast<std::uint64_t>(pmc.WorkingSetSize);
    }
    return 0u;
#elif defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        return static_cast<std::uint64_t>(info.resident_size);
    }
    return 0u;
#else
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    if (!f) return 0u;
    unsigned long sizePages = 0, residentPages = 0;
    const int ok = std::fscanf(f, "%lu %lu", &sizePages, &residentPages);
    std::fclose(f);
    if (ok == 2) {
        return static_cast<std::uint64_t>(residentPages) * static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE));
    }
    return 0u;
#endif
}

void FrameProfiler::SetGpuMemoryBytes(std::uint64_t bytes) noexcept {
    m_gpuMemoryBytes = bytes;
}

void FrameProfiler::SetStreamingBudgetStats(float spentMs, std::uint32_t pendingAsync, std::uint32_t loadedCells) noexcept {
    m_streamBudgetSpentMs = spentMs;
    m_streamPendingAsync = pendingAsync;
    m_streamLoadedCells = loadedCells;
}

std::string FrameProfiler::DumpSummaryJson() const {
    const FramePercentiles stats = ComputeStats();
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(4);
    oss << "{\n";
    oss << "  \"sampleCount\": " << stats.sampleCount << ",\n";
    oss << "  \"lastFrameMs\": " << stats.lastFrameMs << ",\n";
    oss << "  \"p50Ms\": " << stats.p50Ms << ",\n";
    oss << "  \"p95Ms\": " << stats.p95Ms << ",\n";
    oss << "  \"p99Ms\": " << stats.p99Ms << ",\n";
    oss << "  \"avgFps\": " << stats.avgFps << ",\n";
    oss << "  \"onePercentLowFps\": " << stats.onePercentLowFps << ",\n";
    oss << "  \"rssBytes\": " << stats.rssBytes << ",\n";
    oss << "  \"gpuMemoryBytes\": " << stats.gpuMemoryBytes << ",\n";
    oss << "  \"streaming\": {\n";
    oss << "    \"budgetSpentMs\": " << stats.streamBudgetSpentMs << ",\n";
    oss << "    \"pendingAsync\": " << stats.streamPendingAsync << ",\n";
    oss << "    \"loadedCells\": " << stats.streamLoadedCells << "\n";
    oss << "  },\n";
    oss << "  \"bucketsMs\": {\n";
    for (std::size_t i = 0; i < kBucketCount; ++i) {
        const auto b = static_cast<ProfileBucket>(i);
        oss << "    \"" << BucketName(b) << "\": " << m_lastBuckets[i];
        if (i + 1u < kBucketCount) oss << ",";
        oss << "\n";
    }
    oss << "  }\n";
    oss << "}";
    return oss.str();
}

void FrameProfiler::Reset() noexcept {
    m_currentBuckets.fill(0.0f);
    m_lastBuckets.fill(0.0f);
    m_frameHistoryMs.fill(0.0f);
    m_historyCursor = 0;
    m_historyCount = 0;
    m_gpuMemoryBytes = 0;
    m_streamBudgetSpentMs = 0.0f;
    m_streamPendingAsync = 0;
    m_streamLoadedCells = 0;
}

} // namespace vipterra
