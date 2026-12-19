/**
 * @file test_audio.cpp
 * @brief miniaudio 3D 音频系统单元测试（Null 后端稳定初始化、播放/停止与主音量控制）
 */

#include <doctest/doctest.h>

#include "vipterra/asset/ProceduralAudio.h"
#include "vipterra/audio/AudioEngine.h"
#include "vipterra/core/FileSystem.h"

using namespace vipterra;

TEST_CASE("Audio - miniaudio 3D 音频初始化、音量调节与播放控制") {
    const std::string wavPath = "test_output/audio_unit.wav";
    REQUIRE(ProceduralAudio::WriteChimeWav(wavPath, 0.3f));

    AudioEngine audio;
    REQUIRE(audio.Initialize(true)); // 使用 null 设备确保无声卡 CI 也稳定通过
    CHECK(audio.IsInitialized());
    CHECK(audio.IsUsingNullBackend());

    audio.SetMasterVolume(0.65f);
    CHECK(audio.GetMasterVolume() == doctest::Approx(0.65f));

    World world;
    Entity listener = world.CreateEntity("Listener");
    world.AddComponent<AudioListenerComponent>(listener).isPrimary = true;

    Entity source = world.CreateEntity("Emitter");
    world.GetComponent<TransformComponent>(source)->position = Vec3(2.0f, 0.0f, -3.0f);
    auto& src = world.AddComponent<AudioSourceComponent>(source);
    src.clipPath = wavPath;
    src.loop = true;
    src.requestPlay = true;

    audio.Update(world);
    CHECK(src.isPlaying);

    src.requestStop = true;
    audio.Update(world);
    CHECK_FALSE(src.isPlaying);

    CHECK(audio.PlayOneShot(wavPath, 0.5f));
    audio.Shutdown();

    std::error_code ec;
    fs::remove_all("test_output", ec);
}
