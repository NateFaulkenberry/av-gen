// The clip player (ADR-2730): a player that shows the playhead's frame after a step, a seek, a play and a pause, headless
// (a sink that records its writes). In this binary because the player is in the platform library.

#include "support/clip_fixture.hpp"
#include "ui/kit/clip_player.hpp"
#include "ui/kit/clip_sound.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <chrono>
#include <vector>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <thread>
#include <unistd.h>

#ifdef __APPLE__
#include <pthread/qos.h>
#endif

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

TEST_CASE("Clip player: a 1080p clip plays at its frame rate without dropping frames it can show", "[video][clip-player][clip-perf]") {
    const auto file = scratch("perf1080").replace_extension(".mp4");
    constexpr std::size_t kFrames = 90;
    REQUIRE(testing::writeClip(file, 1920, 1080, kFrames, 30.0));
    struct TimedSink final : ui::kit::TextureSink {
        std::uint64_t create(std::uint32_t, std::uint32_t) override { return 5; }
        void write(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, const std::uint8_t*) override {
            times.push_back(std::chrono::steady_clock::now());
        }
        std::vector<std::chrono::steady_clock::time_point> times;
    };
    TimedSink* sink = nullptr;
    ui::kit::ClipPlayer player(file, [&sink] {
        auto s = std::make_unique<TimedSink>();
        sink = s.get();
        return std::unique_ptr<ui::kit::TextureSink>(std::move(s));
    });
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    const auto seconds = [&] { return std::chrono::duration<double>(Clock::now() - t0).count(); };
    // Open and show frame 0.
    while (!player.settled() && seconds() < 10.0) {
        player.pump(seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(player.settled());
    // Play for two seconds of the real clock at 60 Hz pumps (a monitor's rhythm).
    player.play();
    const auto playStart = Clock::now();
    const std::size_t before = sink->times.size();
    while (player.playing() && seconds() < 12.0) {
        player.pump(seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    const double played = std::chrono::duration<double>(Clock::now() - playStart).count();
    const std::size_t shown = sink->times.size() - before;
    double worstGap = 0.0;
    for (std::size_t i = before + 1; i < sink->times.size(); ++i) {
        worstGap = std::max(worstGap, std::chrono::duration<double>(sink->times[i] - sink->times[i - 1]).count());
    }
    INFO("1080p, " << kFrames << " frames at 30 fps: played in " << played << " s, " << shown
                   << " frames shown, worst gap between uploads " << worstGap * 1000.0 << " ms");
    WARN("clip-perf: played " << played << " s for " << kFrames / 30.0 << " s of clip; " << shown << " of " << kFrames - 1
                              << " frames shown; worst gap " << worstGap * 1000.0 << " ms");
    CHECK(player.shownFrame() == kFrames - 1);                    // it reached the end
    CHECK(played < kFrames / 30.0 + 0.5);                         // never slower than the clip's own length
    CHECK(shown >= (kFrames - 1) * 9 / 10);                       // at least nine frames in ten were shown
    CHECK(worstGap < 0.12);                                       // no pause longer than about three and a half frames
    std::filesystem::remove(file);
}

// Measurement, not a check: AVGEN_CLIP_BENCH=<clip> times the reader's decode per frame and plays the clip through the
// player at a 60 Hz pump on the real clock, reporting frames shown, repeated and skipped. Hidden; run by name.
TEST_CASE("Clip player bench", "[.clip-bench]") {
    const char* env = std::getenv("AVGEN_CLIP_BENCH");
    if (env == nullptr) {
        SKIP("AVGEN_CLIP_BENCH not set");
    }
    using Clock = std::chrono::steady_clock;
    const std::filesystem::path file = env;
    const double hz = std::getenv("AVGEN_CLIP_BENCH_HZ") != nullptr ? std::atof(std::getenv("AVGEN_CLIP_BENCH_HZ")) : 60.0;
    {
        auto reader = assets::openVideoReader(file);
        REQUIRE(reader);
        const auto& info = (*reader)->info();
        std::string keys;
        for (std::size_t i = 0; i < std::min<std::size_t>(info.keyframes.size(), 8); ++i) {
            keys += std::to_string(info.keyframes[i]) + " ";
        }
        WARN("keyframes: " << info.keyframes.size() << ", the first " << keys);
        // The same 300 frames read at the default QoS and at the user-interactive one (the player's decode thread's), so
        // a loaded run shows what the QoS buys.
        const auto decodePass = [&](const char* qos) {
            REQUIRE((*reader)->seek(0));
            std::vector<double> ms;
            assets::VideoFrame frame;
            const std::size_t n = std::min<std::uint64_t>(info.frames, 300);
            const auto all = Clock::now();
            for (std::size_t i = 0; i < n; ++i) {
                const auto t = Clock::now();
                auto f = (*reader)->readNext(frame, false);
                ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t).count());
                REQUIRE(f);
                REQUIRE(*f);
            }
            const double total = std::chrono::duration<double>(Clock::now() - all).count();
            std::sort(ms.begin(), ms.end());
            WARN("decode " << info.width << "x" << info.height << "@" << info.fps << " (" << qos << "): " << n
                           << " frames in " << total << " s (" << n / total << " a second), p50 " << ms[n / 2]
                           << " ms, p95 " << ms[n * 95 / 100] << " max " << ms.back());
        };
#ifdef __APPLE__
        pthread_set_qos_class_self_np(QOS_CLASS_DEFAULT, 0);
        decodePass("default QoS");
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        decodePass("user-interactive QoS");
#else
        decodePass("default QoS");
#endif
        // A seek into the middle (a keyframe restart).
        {
            // Reading on while dropping the frames nothing refers to (how the player catches up).
            REQUIRE((*reader)->seek(0));
            assets::VideoFrame frame;
            const auto all = Clock::now();
            std::uint64_t got = 0;
            while (frame.index + 1 < std::min<std::uint64_t>(info.frames, 300)) {
                auto f = (*reader)->readNext(frame, true);
                REQUIRE(f);
                if (!*f) {
                    break;
                }
                ++got;
            }
            const double total = std::chrono::duration<double>(Clock::now() - all).count();
            WARN("decode dropping disposable frames: " << got << " pictures for " << frame.index + 1 << " frames in "
                                                       << total << " s (" << (frame.index + 1) / total
                                                       << " clip frames a second)");
        }
        const auto t = Clock::now();
        auto f = assets::readVideoFrame(**reader, info.frames / 2 + 7);
        REQUIRE(f);
        const double seekMs = std::chrono::duration<double, std::milli>(Clock::now() - t).count();
        WARN("seek to mid+7: " << seekMs << " ms");
    }
    struct CountSink final : ui::kit::TextureSink {
        std::uint64_t create(std::uint32_t w, std::uint32_t h) override { staging.resize(std::size_t(w) * h * 4); return 5; }
        void write(std::uint32_t, std::uint32_t, std::uint32_t w, std::uint32_t h, const std::uint8_t* rgba) override {
            const auto t = Clock::now();
            std::memcpy(staging.data(), rgba, std::size_t(w) * h * 4); // what WriteTexture's staging copy costs
            writeMs += std::chrono::duration<double, std::milli>(Clock::now() - t).count();
            ++writes;
        }
        std::vector<std::uint8_t> staging;
        double writeMs = 0.0;
        int writes = 0;
    };
    CountSink* sink = nullptr;
    ui::kit::ClipPlayer player(file, [&sink] {
        auto s = std::make_unique<CountSink>();
        sink = s.get();
        return std::unique_ptr<ui::kit::TextureSink>(std::move(s));
    });
    const auto t0 = Clock::now();
    const auto seconds = [&] { return std::chrono::duration<double>(Clock::now() - t0).count(); };
    while (!player.settled() && seconds() < 20.0) {
        player.pump(seconds());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(player.settled());
    const double playFor = 5.0;
#ifdef __APPLE__
    // The pumps stand in for Studio's main thread, which macOS runs at the user-interactive QoS: without it, this thread
    // is what a loaded machine starves, and the bench measures its own late wake-ups.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    player.play();
    const double start = seconds();
    auto tick = Clock::now();
    std::uint64_t last = player.shownFrame();
    int ticks = 0, repeats = 0, skips = 0, skipped = 0, changes = 0, latePumps = 0;
    std::string jumpsAt; // the frames shown after a jump (where in the clip the player fell behind)
    double lastPump = seconds();
    while (player.playing() && seconds() - start < playFor) {
        tick += std::chrono::microseconds(static_cast<long long>(1e6 / hz));
        std::this_thread::sleep_until(tick);
        const double pumpAt = seconds();
        if (pumpAt - lastPump > 1.5 / hz) {
            ++latePumps; // the bench's own thread woke late: a frame interval was missed, not the player's doing
        }
        lastPump = pumpAt;
        player.pump(pumpAt);
        ++ticks;
        const std::uint64_t s = player.shownFrame();
        if (s == last) {
            ++repeats;
        } else {
            ++changes;
            if (s > last + 1) {
                ++skips;
                skipped += static_cast<int>(s - last - 1);
                if (jumpsAt.size() < 160) {
                    jumpsAt += std::to_string(s) + " ";
                }
            }
        }
        last = s;
    }
    const double played = seconds() - start;
    const auto st = player.stats();
    WARN("jumps landed on frames: " << jumpsAt);
    WARN("player: decoded " << st.decoded << ", dropped by the clock " << st.dropped << ", uploaded " << st.shown);
    WARN("play at " << hz << " Hz pumps for " << played << " s: expected " << played * player.fps() << " frames, shown "
                    << changes << ", pumps " << ticks << " (" << latePumps << " more than 1.5 intervals after the last), pumps with no new frame " << repeats << ", jumps " << skips
                    << " (" << skipped << " frames skipped), upload copy mean "
                    << (sink->writes > 0 ? sink->writeMs / sink->writes : 0.0) << " ms");
}

// ---- the sound (ADR-3379): a `Pulled` output, so nothing here opens a device; the test takes the samples ----

TEST_CASE("Clip sound: a long clip stays with a device that runs fast or slow", "[video][clip-player][clip-sound]") {
    const auto wav = scratch("long").replace_extension(".wav");
    const auto file = scratch("long").replace_extension(".mp4");
    constexpr std::size_t kFrames = 2700; // 90 s at 30 fps
    REQUIRE(testing::writeTone(wav, 90.0));
    REQUIRE(testing::writeClip(file, 64, 64, kFrames, 30.0, wav));
    for (const double rate : {1.002, 0.998}) {
        INFO("the device runs at " << rate << " of the clock");
        ui::kit::ClipPlayer player(file, [] { return std::make_unique<RecordingSink>(); });
        ui::kit::ClipSound sound;
        sound.makeOutput = [] { return std::make_unique<audio::AudioPlayer>(audio::AudioPlayer::Output::Pulled); };
        double now = 1.0;
        REQUIRE(pumpUntil(player, now, [&] {
            sound.sync(&player, true, now);
            return player.settled() && sound.ready(file);
        }, 30000));
        player.play();
        double owed = 0.0;
        double worst = 0.0;
        std::uint64_t previous = 0;
        bool back = false;
        std::vector<float> block(2 * 512);
        for (int i = 0; i < 89 * 60; ++i) {
            now += 1.0 / 60.0;
            player.pump(now);
            sound.sync(&player, true, now);
            if (sound.output() == nullptr || !sound.output()->isPlaying()) {
                continue;
            }
            owed += 48000.0 / 60.0 * rate;
            for (; owed >= 512.0; owed -= 512.0) { // a buffer at a time, as a device takes them
                sound.output()->pull(block);
            }
            back = back || player.frame() < previous;
            previous = player.frame();
            if (i > 120) {
                worst = std::max(worst, std::abs(sound.output()->positionSeconds() - player.playSeconds()));
            }
        }
        CHECK(player.playing());
        CHECK_FALSE(back);
        CHECK(worst < 0.04); // unfollowed, 0.2 % of 89 s is 0.18 s
    }
    std::filesystem::remove(file);
    std::filesystem::remove(wav);
}
