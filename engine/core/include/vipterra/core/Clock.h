#pragma once
/**
 * @file Clock.h
 * @brief 高精度帧时钟与固定步长累加器管理
 * @details 提供单调递增时间、帧间隔钳制（防止断点调试后物理爆炸）以及时间缩放支持
 */

#include <chrono>
#include <cstdint>

namespace vipterra {

class Clock {
public:
    Clock();

    /// 重置时钟基准
    void Reset();

    /// 推进一帧，返回受 maxDelta 钳制并乘以 timeScale 后的 deltaTime（秒）
    float Tick(float maxDeltaSeconds = 0.1f);

    /// 手动步进（用于确定性测试、离线渲染与 AI sim.step）
    void StepManual(float deltaSeconds);

    float DeltaTime() const noexcept { return m_deltaTime; }
    float UnscaledDeltaTime() const noexcept { return m_unscaledDeltaTime; }
    double ElapsedTime() const noexcept { return m_elapsedTime; }
    std::uint64_t FrameCount() const noexcept { return m_frameCount; }

    void SetTimeScale(float scale) noexcept { m_timeScale = scale < 0.0f ? 0.0f : scale; }
    float TimeScale() const noexcept { return m_timeScale; }

private:
    using SteadyClock = std::chrono::steady_clock;
    SteadyClock::time_point m_lastTime;
    float m_deltaTime = 0.0f;
    float m_unscaledDeltaTime = 0.0f;
    double m_elapsedTime = 0.0;
    float m_timeScale = 1.0f;
    std::uint64_t m_frameCount = 0;
};

} // namespace vipterra
