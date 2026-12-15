// The clip player (ADR-2730): a player that shows the playhead's frame after a step, a seek, a play and a pause, headless
// (a sink that records its writes). In this binary because the player is in the platform library.

#include "support/clip_fixture.hpp"
#include "ui/kit/clip_player.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <thread>
#include <unistd.h>

using namespace avgen;

namespace {

std::filesystem::path scratch(const char* name) {
    return std::filesystem::temp_directory_path() / ("avgen-clip-" + std::string(name) + "-" + std::to_string(::getpid()));
}

struct RecordingSink final : ui::kit::TextureSink {
    std::uint64_t create(std::uint32_t w, std::uint32_t h) override {
        width = w;
        height = h;
        return 11;
    }
    void write(std::uint32_t, std::uint32_t, std::uint32_t w, std::uint32_t h, const std::uint8_t* rgba) override {
        ++writes;
        lastW = w;
        lastH = h;
        centre.assign(rgba + ((static_cast<std::size_t>(h) / 2) * w + w / 2) * 4, rgba + ((static_cast<std::size_t>(h) / 2) * w + w / 2) * 4 + 4);
    }
    std::uint32_t width = 0, height = 0, lastW = 0, lastH = 0;
    int writes = 0;
    std::vector<std::uint8_t> centre;
};

// Pumps (clock advancing 1/60 s a call) until `done` or a real-time limit.
template <typename F>
bool pumpUntil(ui::kit::ClipPlayer& p, double& now, F done, int ms = 8000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        p.pump(now);
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

} // namespace

TEST_CASE("Clip player: step, seek, play and pause show the playhead's frame", "[video][clip-player]") {
    const auto file = scratch("player").replace_extension(".mp4");
    REQUIRE(testing::writeClip(file, 64, 64, 30, 30.0));
    RecordingSink* sink = nullptr;
    ui::kit::ClipPlayer player(file, [&sink] {
        auto s = std::make_unique<RecordingSink>();
        sink = s.get();
        return std::unique_ptr<ui::kit::TextureSink>(std::move(s));
    });
    double now = 0.0;
    REQUIRE(pumpUntil(player, now, [&] { return player.settled(); }));
    REQUIRE(sink != nullptr);
    CHECK(player.frames() == 30);
    CHECK(std::abs(player.fps() - 30.0) < 0.01);
    CHECK(player.frame() == 0);
    CHECK(testing::isClipColour(sink->centre.data(), 0));

    player.step(1);
    REQUIRE(pumpUntil(player, now, [&] { return player.settled(); }));
    CHECK(player.shownFrame() == 1);
    CHECK(testing::isClipColour(sink->centre.data(), 1));
    player.step(-1);
    REQUIRE(pumpUntil(player, now, [&] { return player.settled(); }));
    CHECK(testing::isClipColour(sink->centre.data(), 0));
    player.step(-1); // clamped at the first frame
    CHECK(player.frame() == 0);

    player.seek(5);
    REQUIRE(pumpUntil(player, now, [&] { return player.settled(); }));
    CHECK(player.shownFrame() == 5);
    CHECK(testing::isClipColour(sink->centre.data(), 5));

    // Playing follows the clock at the clip's rate: half a second is fifteen frames.
    player.play();
    const double start = now;
    REQUIRE(pumpUntil(player, now, [&] {
        now += 1.0 / 60.0;
        return now - start >= 0.5 && player.shownFrame() >= 19;
    }));
    CHECK(player.playing());
    player.pause();
    CHECK_FALSE(player.playing());
    REQUIRE(pumpUntil(player, now, [&] { return player.settled(); }));
    const std::uint64_t at = player.shownFrame();
    CHECK(at >= 19);
    CHECK(at <= 22);
    CHECK(testing::isClipColour(sink->centre.data(), at));
    std::filesystem::remove(file);
}

TEST_CASE("Clip player: playing to the end stops on the last frame", "[video][clip-player]") {
    const auto file = scratch("playend").replace_extension(".mp4");
    REQUIRE(testing::writeClip(file, 64, 64, 12, 30.0));
    RecordingSink* sink = nullptr;
    ui::kit::ClipPlayer player(file, [&sink] {
        auto s = std::make_unique<RecordingSink>();
        sink = s.get();
        return std::unique_ptr<ui::kit::TextureSink>(std::move(s));
    });
    double now = 0.0;
    REQUIRE(pumpUntil(player, now, [&] { return player.settled(); }));
    player.play();
    REQUIRE(pumpUntil(player, now, [&] {
        now += 1.0 / 30.0;
        return !player.playing() && player.settled();
    }));
    CHECK(player.shownFrame() == 11);
    CHECK(testing::isClipColour(sink->centre.data(), 11));
    std::filesystem::remove(file);
}
