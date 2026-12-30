// ADR-3395: the window of sound a shader layer draws: where it starts, what it holds, and that a song gives the same one
// played, scrubbed and rendered. No device is opened: the synthetic capture stands in for one.

#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "audio/audio_input.hpp"
#include "audio/stereo_history.hpp"
#include "audio/synthetic_capture.hpp"
#include "audio/waveform_window.hpp"
#include "core/time.hpp"
#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <numbers>
#include <thread>
#include <vector>

using namespace avgen;
using audio::WaveformReader;
using audio::WaveformWindow;
using Catch::Approx;

namespace {

constexpr std::uint32_t kRate = 48000;

audio::AudioFile stereoFile(const std::vector<float>& left, const std::vector<float>& right, std::uint32_t rate = kRate) {
    std::vector<float> both;
    for (std::size_t i = 0; i < left.size(); ++i) {
        both.push_back(left[i]);
        both.push_back(right[i]);
    }
    return audio::AudioFile::fromInterleaved(std::move(both), 2, rate);
}

// A bass note with a strong second harmonic: two rising crossings a cycle, of different size.
std::vector<float> twoHumps(float hz, std::uint32_t rate, std::size_t n) {
    std::vector<float> out(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double w = 2.0 * std::numbers::pi * hz * static_cast<double>(i) / rate;
        out[i] = static_cast<float>(0.3 * std::sin(w) + 0.35 * std::sin(2.0 * w + 0.4));
    }
    return out;
}

float largestDifference(const std::array<float, WaveformWindow::kSamples>& a,
                        const std::array<float, WaveformWindow::kSamples>& b) {
    float worst = 0.0f;
    for (std::size_t i = 0; i < a.size(); ++i) {
        worst = std::max(worst, std::fabs(a[i] - b[i]));
    }
    return worst;
}

bool same(const WaveformWindow& a, const WaveformWindow& b) {
    return a.left == b.left && a.right == b.right && a.mono == b.mono && a.stereo == b.stereo && a.silent == b.silent;
}

} // namespace

TEST_CASE("The drawn window of a steady note stands still from frame to frame", "[audio][waveform][adr3395]") {
    const std::vector<float> note = twoHumps(97.0f, kRate, kRate * 2);
    const audio::AudioFile file = stereoFile(note, note);
    WaveformReader reader;
    WaveformWindow first;
    reader.read(file, 0.5, first);
    REQUIRE_FALSE(first.silent);
    CHECK(first.mono[0] >= 0.0f);
    CHECK(first.mono[0] < 0.02f);
    CHECK(first.mono[8] > first.mono[0]);
    for (int frame = 1; frame <= 60; ++frame) {
        WaveformWindow w;
        reader.read(file, 0.5 + frame / 60.0, w);
        INFO("frame " << frame);
        // One sample of the steepest part of this note is about 0.012.
        CHECK(largestDifference(first.mono, w.mono) < 0.03f);
    }
}

TEST_CASE("Hiss on a bass note does not move the window", "[audio][waveform][adr3395]") {
    std::vector<float> note = twoHumps(55.0f, kRate, kRate * 2);
    const std::vector<float> hiss = testsupport::whiteNoise(note.size(), 0.02f);
    for (std::size_t i = 0; i < note.size(); ++i) {
        note[i] += hiss[i];
    }
    const audio::AudioFile file = stereoFile(note, note);
    WaveformReader reader;
    WaveformWindow first;
    reader.read(file, 0.5, first);
    for (int frame = 1; frame <= 30; ++frame) {
        WaveformWindow w;
        reader.read(file, 0.5 + frame / 60.0, w);
        INFO("frame " << frame);
        CHECK(largestDifference(first.mono, w.mono) < 0.12f); // 0.04 of it the hiss itself
    }
}

TEST_CASE("The window is left, right and their mean, newest last, and says how wide it is", "[audio][waveform][adr3395]") {
    const std::size_t n = kRate;
    const std::vector<float> a = testsupport::sine(220.0f, kRate, n, 0.5f);
    const std::vector<float> b = testsupport::sine(331.0f, kRate, n, 0.5f);
    WaveformReader reader;
    WaveformWindow w;

    reader.read(stereoFile(a, b), 0.5, w);
    // Where in the song the window ends: within the slack of the instant.
    std::size_t end = 0;
    for (std::size_t e = 24000 - WaveformReader::kSlack; e <= 24000; ++e) {
        if (std::equal(w.left.begin(), w.left.end(), a.begin() + static_cast<std::ptrdiff_t>(e - WaveformWindow::kSamples))) {
            end = e;
        }
    }
    REQUIRE(end != 0);
    CHECK(std::equal(w.right.begin(), w.right.end(), b.begin() + static_cast<std::ptrdiff_t>(end - WaveformWindow::kSamples)));
    for (std::size_t i = 0; i < w.mono.size(); ++i) {
        REQUIRE(w.mono[i] == Approx(0.5f * (w.left[i] + w.right[i])).margin(1e-6));
    }
    CHECK(w.stereo == Approx(0.5f).margin(0.05)); // unrelated channels

    reader.read(stereoFile(a, a), 0.5, w);
    CHECK(w.stereo == 0.0f);
    std::vector<float> flipped = a;
    std::ranges::for_each(flipped, [](float& s) { s = -s; });
    reader.read(stereoFile(a, flipped), 0.5, w);
    CHECK(w.stereo == Approx(1.0f).margin(1e-4));
    CHECK_FALSE(w.silent);
    CHECK(std::fabs(w.left[0]) < 0.04f); // triggered on the left: there is no mono
}

TEST_CASE("No sound is silence: before the start, after the end, and in a pause", "[audio][waveform][adr3395]") {
    const std::vector<float> note = testsupport::sine(220.0f, kRate, kRate, 0.5f);
    const audio::AudioFile file = stereoFile(note, note);
    WaveformReader reader;
    WaveformWindow w;
    const auto quiet = [&] {
        return w.silent && w.stereo == 0.0f && std::ranges::all_of(w.left, [](float s) { return s == 0.0f; }) &&
               std::ranges::all_of(w.right, [](float s) { return s == 0.0f; });
    };
    reader.read(file, 0.0, w);
    CHECK(quiet());
    reader.read(file, -3.0, w);
    CHECK(quiet());
    reader.read(file, 60.0, w);
    CHECK(quiet());
    reader.read(file, std::numeric_limits<double>::quiet_NaN(), w);
    CHECK(quiet());
    reader.read(file, 0.01, w); // the first 480 samples and nothing before them
    CHECK_FALSE(w.silent);
    CHECK(w.left[0] == 0.0f);
    reader.read(stereoFile(testsupport::silence(kRate), testsupport::silence(kRate)), 0.5, w);
    CHECK(quiet());
}

TEST_CASE("At 96 and 192 kHz the window covers the time it does at 48", "[audio][waveform][adr3395]") {
    WaveformReader reader;
    WaveformWindow at48;
    reader.read(stereoFile(twoHumps(97.0f, 48000, 48000), twoHumps(97.0f, 48000, 48000)), 0.6, at48);
    CHECK(WaveformReader::step(44100) == 1);
    for (const std::uint32_t rate : {96000u, 192000u}) {
        INFO(rate);
        CHECK(WaveformReader::step(rate) == rate / 48000);
        WaveformWindow w;
        const std::vector<float> note = twoHumps(97.0f, rate, rate);
        reader.read(stereoFile(note, note, rate), 0.6, w);
        CHECK(largestDifference(at48.mono, w.mono) < 0.04f);
    }
}

TEST_CASE("A folded frame's middle is the average the analysis hears, for any number of channels", "[audio][waveform][adr3395]") {
    const std::vector<float> samples{0.9f, -0.4f, 0.3f, 0.7f, -0.8f};
    for (std::size_t count = 1; count <= samples.size(); ++count) {
        float mean = 0.0f;
        for (std::size_t c = 0; c < count; ++c) {
            mean += samples[c] / static_cast<float>(count);
        }
        float left = 0.0f;
        float right = 0.0f;
        audio::foldToStereo(count, [&](std::size_t c) { return samples[c]; }, left, right);
        INFO(count << " channels");
        CHECK(0.5f * (left + right) == Approx(mean).margin(1e-6));
        if (count == 1) {
            CHECK(left == samples[0]);
            CHECK(right == samples[0]);
        }
        if (count == 2) {
            CHECK(left == samples[0]);
            CHECK(right == samples[1]);
        }
    }
}

TEST_CASE("The live history gives the newest frames in order, over its end too", "[audio][waveform][adr3395]") {
    audio::StereoHistory history;
    std::vector<float> left(1000);
    std::vector<float> right(1000);
    REQUIRE(history.latest(left, right));
    CHECK(left.front() == 0.0f);
    std::uint64_t at = 0;
    const auto write = [&](std::size_t frames) {
        history.begin(frames);
        for (std::size_t i = 0; i < frames; ++i, ++at) {
            history.put(i, static_cast<float>(at + 1), -static_cast<float>(at + 1));
        }
        history.end();
    };
    write(300);
    REQUIRE(history.latest(left, right));
    CHECK(left[699] == 0.0f); // before the first frame
    CHECK(left[700] == 1.0f);
    CHECK(left[999] == 300.0f);
    while (at < 2 * audio::StereoHistory::kCapacity + 77) {
        write(479);
    }
    REQUIRE(history.latest(left, right));
    for (std::size_t i = 0; i < left.size(); ++i) {
        REQUIRE(left[i] == static_cast<float>(at - 1000 + i + 1));
        REQUIRE(right[i] == -left[i]);
    }
    REQUIRE(history.latest(left, right, 4)); // on a grid of four
    CHECK(left.back() == static_cast<float>(at - at % 4));
    history.clear();
    REQUIRE(history.latest(left, right));
    CHECK(left.back() == 0.0f);
}

TEST_CASE("A window read while the input writes is never torn", "[audio][waveform][threading][adr3395]") {
    audio::StereoHistory history;
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        std::uint32_t at = 0;
        while (!stop.load()) {
            history.begin(128);
            for (std::size_t i = 0; i < 128; ++i) {
                const auto v = static_cast<float>(at++ & 0xFFFFF);
                history.put(i, v, v);
            }
            history.end();
        }
    });
    std::vector<float> left(3072);
    std::vector<float> right(3072);
    int whole = 0;
    bool torn = false;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (whole < 1000 && std::chrono::steady_clock::now() < until) {
        if (history.written() < left.size() || !history.latest(left, right)) {
            continue;
        }
        ++whole;
        for (std::size_t i = 1; i < left.size(); ++i) {
            const float step = left[i] - left[i - 1];
            torn = torn || (step != 1.0f && left[i] != 0.0f) || left[i] != right[i];
        }
    }
    stop = true;
    writer.join();
    CHECK(whole > 100);
    CHECK_FALSE(torn);
}

TEST_CASE("The capture keeps left and right, and the analysis hears what it heard", "[audio][waveform][adr3395]") {
    struct Out {
        std::vector<float> mono, left, right;
    };
    const auto run = [](std::uint32_t channels, std::vector<std::uint32_t> main, float gain) {
        Out out;
        audio::SyntheticCaptureConfig config;
        config.channels = channels;
        config.impulses = false;
        audio::AudioInput input;
        input.setMainChannels(std::move(main));
        input.setGain(gain);
        auto backend = std::make_unique<audio::SyntheticCapture>(config);
        audio::SyntheticCapture* device = backend.get();
        REQUIRE(input.openBackend(std::move(backend)).has_value());
        device->pump(40); // 5120 frames
        out.mono.resize(5120);
        REQUIRE(input.analysisStream().read(out.mono).count == 5120);
        out.left.resize(5120);
        out.right.resize(5120);
        REQUIRE(input.history().latest(out.left, out.right));
        return out;
    };
    const std::vector<Out> all{run(2, {}, 1.0f), run(3, {}, 0.5f), run(8, {}, 1.0f), run(8, {6, 7}, 2.0f), run(8, {3}, 1.0f)};
    for (const Out& out : all) {
        for (std::size_t i = 0; i < out.mono.size(); ++i) {
            REQUIRE(0.5f * (out.left[i] + out.right[i]) == Approx(out.mono[i]).margin(1e-6));
        }
    }
    CHECK(all[0].left != all[0].right);
    const Out mono = run(1, {}, 1.0f);
    CHECK(mono.left == mono.right);
    CHECK(mono.left == mono.mono);
    CHECK(std::ranges::max(mono.left) > 0.1f);
}

TEST_CASE("A song's window is the same played, scrubbed and rendered", "[audio][waveform][engine][adr3395]") {
    const std::vector<float> a = twoHumps(97.0f, kRate, kRate * 3);
    const std::vector<float> b = testsupport::sine(311.0f, kRate, kRate * 3, 0.3f);
    const auto path = testsupport::processTempDir() / "waveform_song.wav";
    REQUIRE(stereoFile(a, b).writeWav(path).has_value());

    app::Engine played(app::EngineMode::Offline);
    REQUIRE(played.loadAudio(path).has_value());
    FixedStepClock clock(60.0);
    for (int i = 0; i <= 90; ++i) {
        played.update(played.tick(clock));
    }
    const double at = played.positionSeconds();
    REQUIRE(at > 1.0);
    REQUIRE_FALSE(played.waveform().silent);
    CHECK(played.waveform().stereo > 0.2f);
    const auto stereo = played.signals().find("audio.stereo");
    REQUIRE(stereo.has_value());
    CHECK(played.signals().value(*stereo) == Approx(played.waveform().stereo).margin(0.08));

    app::Engine scrubbed(app::EngineMode::Offline);
    REQUIRE(scrubbed.loadAudio(path).has_value());
    scrubbed.seekSeconds(0.02); // the window reaches back over the start; a steady note alone stands still
    scrubbed.update(FrameTime{0.02, 0.0, 0});
    CHECK_FALSE(same(scrubbed.waveform(), played.waveform()));
    scrubbed.seekSeconds(at);
    scrubbed.update(FrameTime{at, 0.0, 1});
    CHECK(same(scrubbed.waveform(), played.waveform()));
    CHECK(scrubbed.signals().value(*stereo) == played.signals().value(*stereo));

    // The live engine, stopped at the same position.
    app::Engine live(app::EngineMode::Live);
    live.setLiveControl(false);
    live.setAudioPlayer(std::make_unique<audio::AudioPlayer>(audio::AudioPlayer::Output::Pulled));
    REQUIRE(live.loadAudio(path).has_value());
    live.seekSeconds(at);
    live.update(FrameTime{at, 0.0, 0});
    INFO("live position " << live.positionSeconds() << " played " << at);
    CHECK(same(live.waveform(), played.waveform()));
}

TEST_CASE("A live input's window is stereo, and a device that stops or goes is silence", "[audio][waveform][engine][adr3395]") {
    app::Engine engine(app::EngineMode::Live);
    engine.setLiveControl(false);
    engine.update(FrameTime{0.0, 0.0, 0});
    CHECK(engine.waveform().silent);
    audio::SyntheticCaptureConfig config;
    config.channels = 2;
    auto backend = std::make_unique<audio::SyntheticCapture>(config);
    audio::SyntheticCapture* device = backend.get();
    REQUIRE(engine.useAudioInputBackend(std::move(backend)).has_value());
    device->pump(100);
    engine.update(FrameTime{0.1, 0.1, 1});
    REQUIRE_FALSE(engine.waveform().silent);
    CHECK(engine.waveform().left != engine.waveform().right);
    const auto stereo = engine.signals().find("audio.stereo");
    REQUIRE(stereo.has_value());
    CHECK(engine.signals().value(*stereo) == engine.waveform().stereo);
    CHECK(engine.waveform().stereo > 0.3f);

    // Nothing arrives for longer than a source may be stale.
    std::this_thread::sleep_for(std::chrono::milliseconds(320));
    engine.update(FrameTime{0.5, 0.4, 2});
    CHECK(engine.waveform().silent);
    CHECK(engine.signals().value(*stereo) == 0.0f);
    device->pump(100);
    engine.update(FrameTime{0.6, 0.1, 3});
    CHECK_FALSE(engine.waveform().silent);
    engine.stopAudioInput();
    engine.update(FrameTime{0.7, 0.1, 4});
    CHECK(engine.waveform().silent);
}
