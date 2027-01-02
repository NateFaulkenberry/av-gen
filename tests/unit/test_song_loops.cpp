// ADR-3520: a song that loops is heard on every lap. The engine and its player as they are, with the output taken by hand
// (no device). The song is a steady level, so a sample of silence in the output is a gap and nothing else.

#include "app/engine.hpp"
#include "audio/audio_player.hpp"
#include "core/time.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <thread>
#include <vector>

using namespace avgen;

namespace {

constexpr int kRate = 48000;
constexpr int kFrameSamples = kRate / 60;
// The engine's song is as long as its arrangement, which is rounded up and can hold one sample more than the file.
constexpr int kOneSample = 1;

std::shared_ptr<const audio::AudioFile> steady(std::size_t frames) {
    return std::make_shared<const audio::AudioFile>(
        audio::AudioFile::fromInterleaved(std::vector<float>(frames, 0.25f), 1, kRate));
}

struct Lap {
    float loudest = 0.0f;
    int longestGap = 0; // output frames of silence in a row, a run over the wrap counted in the lap it ends in
};

struct Played {
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};
    int block = 512;
    int owed = 0;
    int silent = 0;
    bool heard = false;
    std::vector<Lap> laps{1};
    double last = 0.0;

    explicit Played(int songFrames, int blockFrames = 512) : block(blockFrames) {
        const auto wav = testsupport::processTempDir() / "song-loops.wav";
        REQUIRE(steady(static_cast<std::size_t>(songFrames))->writeWav(wav).has_value());
        engine.useSilentOutputForTest();
        engine.setLiveControl(false);
        REQUIRE(engine.loadAudio(wav).has_value());
    }

    // One display frame: the engine's, then the blocks a device would have asked for in that time.
    void frame() {
        engine.update(engine.tick(clock));
        const double at = engine.positionSeconds();
        if (at < last - 0.1) {
            laps.emplace_back();
        }
        last = at;
        std::vector<float> out(2 * static_cast<std::size_t>(block));
        for (owed += kFrameSamples; owed >= block; owed -= block) {
            engine.player()->pull(out);
            for (std::size_t i = 0; i < out.size(); i += 2) {
                laps.back().loudest = std::max(laps.back().loudest, out[i]);
                silent = out[i] == 0.0f ? silent + 1 : 0;
                heard = heard || out[i] != 0.0f;
                if (heard) {
                    laps.back().longestGap = std::max(laps.back().longestGap, silent);
                }
            }
        }
    }
    // How many samples the sound is ahead of the picture: the blocks of one frame, over a wrap too.
    double apart() {
        double by = engine.player()->positionSeconds() - engine.positionSeconds();
        const app::TransportLoop& loop = engine.transport().loop();
        if (by < -0.1 && loop.usable()) {
            by += loop.endSeconds - loop.startSeconds;
        }
        return std::abs(by) * kRate;
    }
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            frame();
        }
    }
};

} // namespace

TEST_CASE("A song that loops as a whole is heard on every lap", "[app][audio][loop][adr3520]") {
    const int block = GENERATE(64, 128, 441, 480, 512, 1024);
    const int extra = GENERATE(0, 100); // a song of a whole number of blocks, and one that is not
    Played p(kRate + extra, block);
    p.engine.transport().setLoop(app::TransportLoop{true, 0.0, p.engine.durationSeconds()});
    REQUIRE(p.engine.play().has_value());
    p.frames(60 * 4 + 30);

    INFO("blocks of " << block << ", song of " << kRate + extra);
    REQUIRE(p.laps.size() >= 4);
    for (std::size_t i = 0; i < p.laps.size(); ++i) {
        INFO("lap " << i + 1);
        CHECK(p.laps[i].loudest > 0.2f);
        CHECK(p.laps[i].longestGap <= kOneSample); // ADR-3525
    }
    CHECK(p.engine.isPlaying());
    CHECK(p.engine.player()->isPlaying());
}

TEST_CASE("A loop that ends with the song wraps without a gap to where it starts", "[app][audio][loop][adr3525]") {
    const int block = GENERATE(64, 441, 512, 1024);
    Played p(2 * kRate + 100, block);
    p.engine.transport().setLoop(app::TransportLoop{true, 1.25, p.engine.durationSeconds()});
    p.engine.seekSeconds(1.25);
    REQUIRE(p.engine.play().has_value());
    for (int i = 0; i < 60 * 4; ++i) {
        p.frame();
        CHECK(p.engine.positionSeconds() > 1.24);
        CHECK(p.apart() <= kFrameSamples + block);
    }
    REQUIRE(p.laps.size() >= 5);
    for (const Lap& lap : p.laps) {
        CHECK(lap.loudest > 0.2f);
        CHECK(lap.longestGap <= kOneSample);
    }
}

TEST_CASE("A loop switched off or on while the song plays is obeyed at its end", "[app][audio][loop][adr3525]") {
    Played p(kRate + 100);
    p.engine.transport().setLoop(app::TransportLoop{true, 0.0, p.engine.durationSeconds()});
    REQUIRE(p.engine.play().has_value());
    p.frames(90);
    REQUIRE(p.laps.size() == 2);
    p.engine.transport().setLoopEnabled(false);
    p.frames(60);
    CHECK(p.laps.size() == 2);
    CHECK_FALSE(p.engine.isPlaying());
    CHECK_FALSE(p.engine.player()->isPlaying());

    REQUIRE(p.engine.play().has_value());
    p.frames(30);
    p.engine.transport().setLoopEnabled(true);
    p.laps.assign(1, Lap{});
    p.frames(60);
    CHECK(p.laps.size() == 2);
    CHECK(p.laps.back().loudest > 0.2f);
    CHECK(p.laps.back().longestGap <= kOneSample);

    // Switched off while paused in the song's last block: the first block played must know it.
    p.engine.pause();
    p.engine.seekSeconds(p.engine.durationSeconds() - 0.002);
    p.engine.transport().setLoopEnabled(false);
    REQUIRE(p.engine.play().has_value());
    std::vector<float> out(2 * 512);
    p.engine.player()->pull(out);
    CHECK(out.back() == 0.0f);
    p.frames(3);
    CHECK_FALSE(p.engine.isPlaying());
}

TEST_CASE("A player that wraps plays every sample once, and says where it is", "[audio][player][loop][adr3525]") {
    const int block = GENERATE(1, 7, 64, 500, 1000, 1024, 2500, 4500);
    const std::uint64_t start = GENERATE(0u, 1u, 300u, 700u);
    std::vector<float> ramp(1000);
    for (std::size_t i = 0; i < ramp.size(); ++i) {
        ramp[i] = static_cast<float>(i + 1) / 1024.0f;
    }
    audio::AudioPlayer player(audio::AudioPlayer::Output::Pulled);
    REQUIRE(player.setSource(std::make_shared<const audio::AudioFile>(
                                 audio::AudioFile::fromInterleaved(ramp, 1, kRate))).has_value());
    player.setVolume(1.0f);
    player.setWrap(start);
    REQUIRE(player.play().has_value());
    INFO("blocks of " << block << ", from " << start);
    std::vector<float> out(2 * static_cast<std::size_t>(block));
    std::vector<float> read(4096);
    std::uint64_t at = 0;    // what must be heard next
    std::uint64_t stamp = 0; // what the analysis must read next, by its own marks
    std::size_t wrong = 0;
    for (int played = 0; played < 9000; played += block) {
        player.pull(out);
        for (std::size_t i = 0; i < out.size(); i += 2) {
            wrong += out[i] != ramp[at] ? 1 : 0;
            at = at + 1 == ramp.size() ? start : at + 1;
        }
        for (;;) {
            const auto r = player.analysisStream().read(read);
            if (r.discontinuity) {
                stamp = r.startFrame;
            }
            if (r.count == 0) {
                break;
            }
            for (std::size_t i = 0; i < r.count; ++i, ++stamp) {
                wrong += stamp >= ramp.size() || read[i] != ramp[stamp] ? 1 : 0;
            }
        }
        wrong += player.positionFrames() != at ? 1 : 0;
        wrong += player.atEnd() || !player.isPlaying() ? 1 : 0;
    }
    CHECK(wrong == 0);
    player.setWrap(std::nullopt);
    for (int i = 0; i < 1000 / block + 2; ++i) {
        player.pull(out);
    }
    CHECK(player.atEnd());
    CHECK(player.positionFrames() == 1000);
}

TEST_CASE("A looped part of a song wraps without a gap", "[app][audio][loop][adr3520]") {
    Played p(3 * kRate);
    p.engine.transport().setLoop(app::TransportLoop{true, 0.5, 1.25});
    p.engine.seekSeconds(0.5);
    REQUIRE(p.engine.play().has_value());
    p.frames(60 * 4);
    REQUIRE(p.laps.size() >= 5);
    for (const Lap& lap : p.laps) {
        CHECK(lap.loudest > 0.2f);
        CHECK(lap.longestGap == 0);
    }
    CHECK(p.engine.player()->positionSeconds() < 1.35);
}

TEST_CASE("Sounds under the song are heard on every lap", "[app][audio][loop][adr3520]") {
    Played p(kRate + 100);
    p.engine.player()->setUnder(std::make_shared<const std::vector<float>>(kRate + 100, 0.25f));
    p.engine.player()->setUnderGain(1.0f);
    p.engine.transport().setLoop(app::TransportLoop{true, 0.0, p.engine.durationSeconds()});
    REQUIRE(p.engine.play().has_value());
    p.frames(60 * 3 + 30);
    REQUIRE(p.laps.size() >= 3);
    for (const Lap& lap : p.laps) {
        CHECK(lap.loudest > 0.45f);
    }
}

TEST_CASE("A looping song is silent at any rate but 1, and back at 1 is heard", "[app][audio][loop][adr3520]") {
    Played p(kRate + 100);
    p.engine.transport().setLoop(app::TransportLoop{true, 0.0, p.engine.durationSeconds()});
    REQUIRE(p.engine.play().has_value());
    p.frames(90);
    p.engine.pause();
    p.engine.transport().setRate(2.0);
    REQUIRE(p.engine.play().has_value());
    p.laps.assign(1, Lap{});
    p.frames(120);
    REQUIRE(p.laps.size() >= 3);
    for (const Lap& lap : p.laps) {
        CHECK(lap.loudest == 0.0f); // ADR-102
    }
    p.engine.pause();
    p.engine.transport().setRate(1.0);
    REQUIRE(p.engine.play().has_value());
    p.laps.assign(1, Lap{});
    p.frames(150);
    REQUIRE(p.laps.size() >= 3);
    for (const Lap& lap : p.laps) {
        CHECK(lap.loudest > 0.2f);
    }
}

TEST_CASE("The sound obeys a speed changed while the song plays", "[app][audio][loop][adr3526]") {
    Played p(4 * kRate);
    SECTION("no loop") {}
    SECTION("a loop over a part of the song") {
        p.engine.transport().setLoop(app::TransportLoop{true, 0.5, 1.25});
        p.engine.seekSeconds(0.5);
    }
    SECTION("a loop over the whole song") {
        p.engine.transport().setLoop(app::TransportLoop{true, 0.0, p.engine.durationSeconds()});
    }
    const app::TransportLoop loop = p.engine.transport().loop();
    REQUIRE(p.engine.play().has_value());
    p.frames(20);
    REQUIRE(p.laps.back().loudest > 0.2f);

    const double before = p.engine.positionSeconds();
    p.engine.transport().setRate(2.0);
    p.laps.assign(1, Lap{});
    p.frames(60);
    for (const Lap& lap : p.laps) {
        CHECK(lap.loudest == 0.0f); // ADR-102
    }
    double want = before + 2.0;
    if (loop.enabled) {
        want = loop.startSeconds + std::fmod(want - loop.startSeconds, loop.endSeconds - loop.startSeconds);
    }
    CHECK(std::abs(p.engine.positionSeconds() - want) < 0.05);

    p.engine.transport().setRate(1.0);
    p.frame(); // the block that was asked for in the middle of a frame
    p.heard = false;
    p.laps.assign(1, Lap{});
    for (int i = 0; i < 60; ++i) {
        p.frame();
        CHECK(p.apart() <= kFrameSamples + p.block);
    }
    for (const Lap& lap : p.laps) {
        CHECK(lap.loudest > 0.2f);
        CHECK(lap.longestGap <= kOneSample);
    }
}

TEST_CASE("A speed changed on the song's last block is obeyed", "[app][audio][loop][adr3526]") {
    const int left = GENERATE(1, 50, 400, 513, 799, 801, 1500, 2400); // samples of the song not yet played
    const int after = GENERATE(0, 1, 2, 3);                           // frames played of them before the change
    const bool loops = GENERATE(false, true);
    INFO(left << " samples before the end, after " << after << " frames, " << (loops ? "looping" : "once"));
    Played p(kRate + 100);
    p.engine.transport().setLoop(app::TransportLoop{loops, 0.0, p.engine.durationSeconds()});
    SECTION("to 2") {
        p.engine.seekSeconds(p.engine.durationSeconds() - static_cast<double>(left) / kRate);
        REQUIRE(p.engine.play().has_value());
        p.frames(after);
        p.engine.transport().setRate(2.0);
        p.laps.assign(1, Lap{});
        p.frames(70);
        for (const Lap& lap : p.laps) {
            CHECK(lap.loudest == 0.0f);
        }
        CHECK(p.laps.size() >= (loops ? 2u : 1u));
    }
    SECTION("back to 1") {
        p.engine.transport().setRate(2.0);
        p.engine.seekSeconds(p.engine.durationSeconds() - static_cast<double>(left) / kRate);
        REQUIRE(p.engine.play().has_value());
        p.frames(after);
        p.engine.transport().setRate(1.0);
        p.frames(2);
        p.laps.assign(1, Lap{});
        p.frames(130);
        if (loops) {
            REQUIRE(p.laps.size() >= 2);
            for (std::size_t i = 0; i < p.laps.size(); ++i) {
                CHECK((i == 0 || p.laps[i].loudest > 0.2f)); // the first can end before its first block
                CHECK(p.laps[i].longestGap <= kOneSample);
            }
        }
    }
    CHECK(p.engine.isPlaying() == loops);
    if (!loops) {
        CHECK_FALSE(p.engine.player()->isPlaying());
        p.engine.transport().setRate(1.0);
        REQUIRE(p.engine.play().has_value());
        p.frames(5);
        CHECK(p.laps.back().loudest > 0.2f);
    }
}

TEST_CASE("A song with no loop still stops at its end, and plays again from the start", "[app][audio][loop][adr3520]") {
    Played p(kRate + 100);
    p.engine.transport().setLoop(app::TransportLoop{});
    REQUIRE(p.engine.play().has_value());
    p.frames(90);
    CHECK_FALSE(p.engine.isPlaying());
    CHECK_FALSE(p.engine.player()->isPlaying());
    p.laps.assign(1, Lap{});
    p.engine.seekSeconds(0.2); // a place looked at while stopped makes no sound
    p.frames(10);
    CHECK(p.laps.back().loudest == 0.0f);
    REQUIRE(p.engine.play().has_value());
    p.frames(10);
    CHECK(p.laps.back().loudest > 0.2f);
    CHECK(p.engine.player()->isPlaying());
}

TEST_CASE("A player whose song ran out plays on when it is moved back", "[audio][player][adr3520]") {
    audio::AudioPlayer player(audio::AudioPlayer::Output::Pulled);
    REQUIRE(player.setSource(steady(1000)).has_value());
    REQUIRE(player.play().has_value());
    std::vector<float> out(2 * 600);
    player.pull(out);
    player.pull(out);
    CHECK(player.atEnd());
    CHECK_FALSE(player.isPlaying());
    CHECK(player.positionFrames() == 1000);

    player.seekFrames(300);
    CHECK_FALSE(player.atEnd());
    CHECK(player.isPlaying()); // nobody paused it
    CHECK(player.positionFrames() == 300);
    player.pull(out);
    CHECK(out[0] > 0.2f);
    CHECK(player.positionFrames() == 900);

    player.pause();
    player.seekFrames(100);
    CHECK_FALSE(player.isPlaying());
    player.pull(out);
    CHECK(out[0] == 0.0f);
    CHECK(player.positionFrames() == 100);
}

TEST_CASE("A seek while the song's last block is mixed is kept", "[audio][player][adr3520]") {
    audio::AudioPlayer player(audio::AudioPlayer::Output::Pulled);
    REQUIRE(player.setSource(steady(4096 + 64)).has_value());
    std::atomic<int> turn{0}; // n: mix the block of try n; -n: mixed
    std::atomic<bool> quit{false};
    std::thread callback([&] {
        std::vector<float> out(2 * 4096);
        int done = 0;
        while (!quit.load()) {
            const int n = turn.load();
            if (n <= done) {
                continue;
            }
            player.pull(out);
            done = n;
            turn.store(-n);
        }
    });
    int lost = 0;
    int moved = 0;
    int tries = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
    while (std::chrono::steady_clock::now() < until) {
        const int n = ++tries;
        player.seekFrames(1000);
        static_cast<void>(player.play());
        turn.store(n);
        for (int spin = n * 37 % 6000; spin > 0; --spin) {
            asm volatile("" ::: "memory");
        }
        const bool before = player.isPlaying();
        player.seekFrames(0);
        const bool after = player.isPlaying();
        while (turn.load() != -n) {
        }
        lost += before && after && !player.isPlaying() ? 1 : 0;
        // The block was mixed from 1000 (then the seek waits) or from 0 (then it has played on from there).
        const auto at = player.positionFrames();
        moved += at != 0 && at != 4096 ? 1 : 0;
    }
    quit = true;
    callback.join();
    INFO(tries << " tries");
    CHECK(lost == 0);
    CHECK(moved == 0);
}
