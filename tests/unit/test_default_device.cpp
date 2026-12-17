// ADR-2885: a change of the system's default audio device is followed on the owner's thread, never on Core Audio's.
#include "audio/audio_file.hpp"
#include "audio/audio_input.hpp"
#include "audio/audio_player.hpp"
#include "audio/default_device.hpp"
#include "support/audio_devices.hpp"
#include "support/synth.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <memory>
#include <thread>

using namespace avgen;
using namespace avgen::audio;

TEST_CASE("a default-device notification only raises a counter", "[audio][default-device][adr2885]") {
    const std::uint64_t out = defaultDeviceGeneration(true);
    const std::uint64_t in = defaultDeviceGeneration(false);
    noteDefaultDeviceChangedForTest(true);
    CHECK(defaultDeviceGeneration(true) == out + 1);
    CHECK(defaultDeviceGeneration(false) == in); // the other direction is untouched
    noteDefaultDeviceChangedForTest(false);
    CHECK(defaultDeviceGeneration(false) == in + 1);
}

TEST_CASE("with nothing open, following a default-device change does nothing", "[audio][default-device][adr2885]") {
    AudioPlayer player;
    AudioInput input;
    noteDefaultDeviceChangedForTest(true);
    noteDefaultDeviceChangedForTest(false);
    CHECK_FALSE(player.followDefaultOutput());
    CHECK_FALSE(input.followDefaultInput());
}

TEST_CASE("a default-output change while playing reopens the device and keeps the playhead",
          "[audio][default-device][adr2885]") {
    AVGEN_REQUIRE_AUDIO_DEVICE_TESTS();
    const auto mono = testsupport::sine(440.0f, 44100, 44100 * 3, 0.25f);
    auto file = std::make_shared<const AudioFile>(AudioFile::fromInterleaved(testsupport::interleave(mono, 2), 2, 44100));
    AudioPlayer player;
    auto r = player.setSource(file);
    if (!r) {
        SKIP("no audio output device: " << r.error().message);
    }
    player.setVolume(0.0f);
    REQUIRE(player.play().has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_FALSE(player.followDefaultOutput()); // nothing changed: nothing happens
    const double before = player.positionSeconds();
    REQUIRE(before > 0.1);

    noteDefaultDeviceChangedForTest(true); // what Core Audio's notification does
    CHECK(player.followDefaultOutput());
    CHECK(player.isPlaying());
    CHECK(player.positionSeconds() >= before - 0.01); // the playhead was kept, not reset to 0
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(player.positionSeconds() > before + 0.1); // and it goes on playing
    CHECK_FALSE(player.followDefaultOutput());      // once per change
}
