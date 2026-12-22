/**
 * @file Clock.cpp
 * @brief 高精度帧时钟实现
 */

#include "vipterra/core/Clock.h"

#include <algorithm>

namespace vipterra {

Clock::Clock() {
    Reset();
}

void Clock::Reset() {
    m_lastTime = SteadyClock::now();
    m_deltaTime = 0.0f;
    m_unscaledDeltaTime = 0.0f;
    m_elapsedTime = 0.0;
    m_frameCount = 0;
}

float Clock::Tick(float maxDeltaSeconds) {
    const auto now = SteadyClock::now();
    const std::chrono::duration<double> diff = now - m_lastTime;
    m_lastTime = now;

    // 对异常长帧（如断点暂停或系统休眠）进行钳制，避免物理仿真失稳
    float dt = static_cast<float>(std::max(0.0, diff.count()));
    dt = std::min(dt, maxDeltaSeconds);

    m_unscaledDeltaTime = dt;
    m_deltaTime = dt * m_timeScale;
    m_elapsedTime += static_cast<double>(m_deltaTime);
    ++m_frameCount;
    return m_deltaTime;
}

void Clock::StepManual(float deltaSeconds) {
    const float clamped = std::max(0.0f, deltaSeconds);
    m_unscaledDeltaTime = clamped;
    m_deltaTime = clamped * m_timeScale;
    m_elapsedTime += static_cast<double>(m_deltaTime);
    ++m_frameCount;
    m_lastTime = SteadyClock::now();
}

} // namespace vipterra
