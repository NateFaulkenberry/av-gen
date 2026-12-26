// Stepped analysis (ADR-3338): replaying a take runs the live analysis code on the caller's thread. These cases hold
// it to what the live threads produce from the same samples, frame for frame and value for value, and to being the
// same however busy the machine is.

#include "analysis/analysis_runner.hpp"
#include "analysis/channel_analysis.hpp"
#include "audio/analysis_stream.hpp"
#include "audio/audio_input.hpp"
#include "sonic/live.hpp"
#include "take/replay_input.hpp"
#include "take/take_reader.hpp"
#include "take/take_writer.hpp"

#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

using namespace avgen;

namespace {

constexpr std::uint32_t kRate = 48000;
constexpr take::FrameRate kFps{30, 1};
constexpr std::uint64_t kFrames = 120; // 4 s

// Tone bursts with noise attacks: onsets, a beat and changing timbre.
std::vector<float> testSignal() {
    const std::size_t n = kRate * 4;
    std::vector<float> out = testsupport::sine(110.0f, kRate, n, 0.2f);
    const std::vector<float> high = testsupport::sine(1760.0f, kRate, n, 0.3f);
    const std::vector<float> noise = testsupport::whiteNoise(n, 0.6f);
    for (std::size_t i = 0; i < n; ++i) {
        if ((i / 24000) % 2 == 1) {
            out[i] += high[i];
        }
        if (i % 24000 < 600) {
            out[i] += noise[i];
        }
    }
    return out;
}

struct Collect final : analysis::FrameTap {
    std::vector<analysis::AnalysisFrame> frames;
    sonic::LiveTimbre* next = nullptr;
    void onFrame(const analysis::AnalysisFrame& frame) override {
        frames.push_back(frame);
        if (next != nullptr) {
            next->onFrame(frame);
        }
    }
};

template <class Done>
bool waitFor(Done done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// The bus after every video frame, and what the render thread would have acquired on it.
struct History {
    std::vector<std::vector<float>> bus;
    std::vector<analysis::AnalysisFrame> acquired;
    std::vector<std::size_t> produced; // analysis frames per video frame
};

std::vector<float> snapshot(const signals::SignalBus& bus) {
    std::vector<float> out;
    for (std::size_t i = 0; i < bus.size(); ++i) {
        const auto id = static_cast<signals::SignalId>(i);
        out.push_back(bus.value(id));
        out.push_back(bus.event(id) ? 1.0f : 0.0f);
    }
    return out;
}

void play(sonic::LiveSonic& live, std::uint64_t frame) {
    const auto send = [&](control::MidiKind kind, std::uint8_t key, std::int64_t nanos, double now) {
        control::MidiMessage m;
        m.kind = kind;
        m.data1 = key;
        m.data2 = 90;
        m.timestampNs = take::replayHostNs(nanos);
        live.midi(m, now);
    };
    const std::int64_t t = take::frameNanos(frame, kFps);
    const double now = static_cast<double>(t) * 1e-9;
    if (frame == 10) {
        send(control::MidiKind::NoteOn, 48, t - 2'000'000, now);
        send(control::MidiKind::NoteOn, 55, t - 1'000'000, now);
    }
    if (frame == 40) { // a note pressed and released inside one frame
        send(control::MidiKind::NoteOn, 72, t - 3'000'000, now);
        send(control::MidiKind::NoteOff, 72, t - 1'000'000, now);
    }
    if (frame == 70) {
        send(control::MidiKind::NoteOff, 48, t - 1'000'000, now);
        send(control::MidiKind::NoteOff, 55, t - 1'000'000, now);
    }
}

// The same samples in the same per-frame groups through the runner, either on its own thread or pumped. `expected`
// (threaded only) is how many analysis frames each video frame must have before the render thread looks.
History runSonic(const std::vector<float>& samples, bool threaded, const std::vector<std::size_t>& expected) {
    analysis::AnalyzerConfig config;
    config.sampleRate = kRate;
    audio::AnalysisStream stream(1u << 16);
    analysis::AnalysisRunner runner(config, stream);
    sonic::LiveTimbre timbre(config);
    timbre.setEnabled(true);
    runner.setTap(&timbre);
    const sonic::SonicSetup setup;
    sonic::LiveSonic live;
    signals::SignalBus bus;
    live.declare(bus);
    live.beginAt(take::kReplayOriginNs);
    stream.markDiscontinuity(0);
    if (threaded) {
        runner.start();
    }

    History out;
    std::uint64_t written = 0;
    std::size_t total = 0;
    for (std::uint64_t f = 0; f < kFrames; ++f) {
        const std::int64_t t = take::frameNanos(f, kFps);
        const std::uint64_t until = std::min<std::uint64_t>(take::samplesAt(t, kRate), samples.size());
        stream.write(std::span<const float>(samples.data() + written, until - written));
        written = until;
        std::size_t made = 0;
        if (threaded) {
            total += expected[f];
            REQUIRE(waitFor([&] { return runner.framesProduced() >= total && timbre.queued() >= expected[f]; }));
            std::this_thread::sleep_for(std::chrono::milliseconds(1)); // the last publish
            made = expected[f];
        } else {
            made = runner.pump();
        }
        out.produced.push_back(made);
        runner.acquire();
        out.acquired.push_back(runner.latest());
        play(live, f);
        live.frame(setup, &timbre, bus, static_cast<double>(t) * 1e-9, take::replayHostNs(t));
        out.bus.push_back(snapshot(bus));
    }
    runner.stop(); // before the tap it feeds goes
    return out;
}

// A whole replay from a take on disk: the recorded blocks through the real AudioInput, analysis stepped.
History replay(const std::filesystem::path& dir) {
    const auto taken = take::loadTake(dir);
    REQUIRE(taken.has_value());
    take::WavReader wav;
    REQUIRE(wav.open(dir / take::kAudioFile).has_value());
    auto backend = std::make_unique<take::TakeCapture>(wav.sampleRate(), wav.channels());
    take::TakeCapture* capture = backend.get();
    audio::AudioInput input;
    input.setSources({{.key = "one", .label = "One", .channel = 0}});
    REQUIRE(input.openBackend(std::move(backend)).has_value());

    analysis::AnalyzerConfig config;
    config.sampleRate = input.sampleRate();
    analysis::AnalysisRunner runner(config, input.analysisStream());
    sonic::LiveTimbre timbre(config);
    timbre.setEnabled(true);
    runner.setTap(&timbre);
    analysis::ChannelAnalysis channels({{.stream = input.sourceStream(0), .hits = true}}, input.sampleRate(), config);
    const sonic::SonicSetup setup;
    sonic::LiveSonic live;
    signals::SignalBus bus;
    live.declare(bus);
    live.beginAt(take::kReplayOriginNs);
    take::AudioFeeder feeder(wav, *capture);

    History out;
    for (std::uint64_t f = 0; f < kFrames; ++f) {
        const std::int64_t t = take::frameNanos(f, kFps);
        std::size_t made = 0;
        feeder.advanceTo(take::samplesAt(t, wav.sampleRate()), [&] {
            channels.pump();
            made += runner.pump();
        });
        out.produced.push_back(made);
        runner.acquire();
        out.acquired.push_back(runner.latest());
        play(live, f);
        live.frame(setup, &timbre, bus, static_cast<double>(t) * 1e-9, take::replayHostNs(t));
        std::vector<float> values = snapshot(bus);
        if (channels.acquire(0)) {
            const analysis::StemFrame& s = channels.latest(0).frame;
            values.insert(values.end(), {s.rms, s.peak, s.level, s.onsetStrength, s.centroid, s.onset ? 1.0f : 0.0f});
        }
        out.bus.push_back(std::move(values));
    }
    return out;
}

} // namespace

TEST_CASE("The stepped runner makes the frames the threaded runner makes", "[take][analysis]") {
    const std::vector<float> samples = testSignal();
    analysis::AnalyzerConfig config;
    config.sampleRate = kRate;
    const auto run = [&](bool threaded, std::size_t expected) {
        audio::AnalysisStream stream(1u << 16);
        analysis::AnalysisRunner runner(config, stream);
        Collect collect;
        runner.setTap(&collect);
        stream.markDiscontinuity(0);
        if (threaded) {
            runner.start();
        }
        for (std::size_t at = 0; at < samples.size(); at += 4096) {
            if (at == 23 * 4096) {
                stream.markDiscontinuity(1'000'000); // a gap: both reset at it
            }
            const std::size_t n = std::min<std::size_t>(4096, samples.size() - at);
            std::size_t done = 0;
            REQUIRE(waitFor([&] {
                done += stream.write(std::span<const float>(samples.data() + at + done, n - done));
                if (!threaded) {
                    runner.pump();
                }
                return done == n;
            }));
        }
        if (threaded) {
            REQUIRE(waitFor([&] { return runner.framesProduced() >= expected; }));
            runner.stop();
        } else {
            runner.pump();
        }
        return collect.frames;
    };
    const auto stepped = run(false, 0);
    REQUIRE(stepped.size() > 300);
    const auto threaded = run(true, stepped.size());
    REQUIRE(threaded.size() == stepped.size());
    for (std::size_t i = 0; i < stepped.size(); ++i) {
        INFO("analysis frame " << i);
        REQUIRE(stepped[i] == threaded[i]);
    }
}

TEST_CASE("The stepped source analysis makes what its thread makes", "[take][analysis]") {
    const std::vector<float> samples = testSignal();
    analysis::AnalyzerConfig config;
    config.sampleRate = kRate;
    // `expected`: the hops the stepped run had made after each block, which the thread is waited for.
    const auto run = [&](bool threaded, const std::vector<std::uint64_t>& expected,
                         std::vector<std::uint64_t>& made) {
        audio::AnalysisStream stream(1u << 16);
        stream.markDiscontinuity(0);
        analysis::ChannelAnalysis channels({{.stream = &stream, .hits = true, .feed = true}}, kRate, config);
        if (threaded) {
            channels.start();
        }
        std::vector<analysis::TimedFeed> feeds;
        for (std::size_t at = 0; at + 4096 <= samples.size(); at += 4096) {
            REQUIRE(stream.write(std::span<const float>(samples.data() + at, 4096)) == 4096);
            if (threaded) {
                REQUIRE(waitFor([&] { return channels.hopsProduced() >= expected[at / 4096]; }));
                std::this_thread::sleep_for(std::chrono::milliseconds(1)); // the last publish
            } else {
                channels.pump();
            }
            made.push_back(channels.hopsProduced());
            analysis::TimedFeed f;
            while (channels.popFeed(0, f)) {
                feeds.push_back(f);
            }
        }
        channels.acquire(0);
        return std::pair(feeds, channels.latest(0).frame);
    };
    std::vector<std::uint64_t> steppedHops;
    std::vector<std::uint64_t> threadedHops;
    const auto stepped = run(false, {}, steppedHops);
    const auto threaded = run(true, steppedHops, threadedHops);
    REQUIRE(steppedHops == threadedHops);
    REQUIRE(stepped.first.size() > 200);
    REQUIRE(stepped.first.size() == threaded.first.size());
    for (std::size_t i = 0; i < stepped.first.size(); ++i) {
        INFO("hop " << i);
        REQUIRE(stepped.first[i].seconds == threaded.first[i].seconds);
        REQUIRE(stepped.first[i].feed == threaded.first[i].feed);
    }
    CHECK(stepped.second == threaded.second);
}

TEST_CASE("Stepped live Sonic publishes what the threaded path publishes", "[take][analysis]") {
    const std::vector<float> samples = testSignal();
    const History stepped = runSonic(samples, false, {});
    const History threaded = runSonic(samples, true, stepped.produced);
    REQUIRE(stepped.bus.size() == threaded.bus.size());
    for (std::size_t f = 0; f < stepped.bus.size(); ++f) {
        INFO("video frame " << f);
        REQUIRE(stepped.bus[f] == threaded.bus[f]);
        REQUIRE(stepped.acquired[f] == threaded.acquired[f]);
    }
}

TEST_CASE("A take replays the same on a busy machine as on a quiet one", "[take][analysis]") {
    const std::filesystem::path takes = testsupport::processTempDir() / "takes_replay";
    std::filesystem::remove_all(takes);
    take::TakeWriterOptions o;
    o.takesDir = takes;
    o.name = "replay";
    o.startHostNs = take::kReplayOriginNs;
    o.sampleRate = kRate;
    o.channels = 2;
    o.startThread = false;
    o.bufferSeconds = 8.0;
    auto writer = take::TakeWriter::create(o);
    REQUIRE(writer.has_value());
    const std::vector<float> samples = testSignal();
    (*writer)->audioInterleaved(samples.data(), 2, static_cast<std::uint32_t>(samples.size() / 2));
    (*writer)->service();
    REQUIRE((*writer)->stop(take::kReplayOriginNs + 2'000'000'000ull).has_value());

    const History quiet = replay(takes / "replay");
    std::atomic<bool> stop{false};
    std::vector<std::thread> load;
    for (unsigned i = 0; i < 2 * std::max(std::thread::hardware_concurrency(), 2u); ++i) {
        load.emplace_back([&stop] {
            volatile double x = 1.0;
            while (!stop.load(std::memory_order_relaxed)) {
                x = x * 1.0000001;
            }
        });
    }
    const History busy = replay(takes / "replay");
    stop.store(true);
    for (std::thread& t : load) {
        t.join();
    }
    REQUIRE(quiet.bus.size() == busy.bus.size());
    CHECK(quiet.produced == busy.produced);
    for (std::size_t f = 0; f < quiet.bus.size(); ++f) {
        INFO("video frame " << f);
        REQUIRE(quiet.bus[f] == busy.bus[f]);
        REQUIRE(quiet.acquired[f] == busy.acquired[f]);
    }
}

TEST_CASE("The replay clock counts whole frames and the samples that have arrived", "[take]") {
    CHECK(take::frameNanos(30, {30, 1}) == 1'000'000'000ll);
    CHECK(take::frameNanos(30000, {30000, 1001}) == 1'001'000'000'000ll);
    CHECK(take::samplesAt(take::frameNanos(1, {60, 1}), 48000) == 799); // 16.666666 ms: the 800th has not landed
    CHECK(take::samplesAt(take::frameNanos(3, {60, 1}), 48000) == 2400);
}
