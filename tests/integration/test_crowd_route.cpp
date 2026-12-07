// ADR-2225 amendment (115 B3b part 2, piece C): a route or a timeline track onto `crowds/<group>/speedScale` reaches the
// offline crowd through the engine's one route record, and the crowd it makes is the same on a play and on a seek.
// Without the record a route onto the parameter moved nothing offline (the crowd reads inputs on its 1/60 grid, and a
// route's output is history). The control: the same scene with no route is a different crowd, and a route that
// integrates is refused and so is the same crowd as no route.
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "core/time.hpp"
#include "params/modulation.hpp"
#include "params/timeline.hpp"
#include "scene/composition.hpp"
#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

using namespace avgen;

namespace {

constexpr std::uint32_t kRate = 44100;

std::filesystem::path songWav() {
    static const std::filesystem::path path = [] {
        const std::size_t frames = 12 * kRate;
        auto tone = testsupport::sine(55.0f, kRate, frames, 0.5f);
        auto clicks = testsupport::clickTrack(120.0f, kRate, frames);
        std::vector<float> mono(frames);
        for (std::size_t i = 0; i < frames; ++i) {
            const float swell = 0.5f + 0.5f * std::sin(static_cast<float>(i) / static_cast<float>(kRate) * 1.57f);
            mono[i] = tone[i] * swell + clicks[i] * 0.6f;
        }
        auto file = audio::AudioFile::fromInterleaved(testsupport::interleave(mono, 2), 2, kRate);
        const auto p = testsupport::processTempDir() / "crowd_route_song.wav";
        REQUIRE(file.writeWav(p).has_value());
        return p;
    }();
    return path;
}

// Eight bodies wandering a plaza: plain orbs, so no asset is needed.
nlohmann::json scene() {
    nlohmann::json nodes = nlohmann::json::array();
    for (int i = 0; i < 8; ++i) {
        nodes.push_back({{"name", "w" + std::to_string(i)},
                         {"kind", "orb"},
                         {"position", {-3.0 + 0.8 * i, 0.0, 0.0}},
                         {"animation", {{"crowd", "g"}}}});
    }
    return {{"format", "avgen-scene"},
            {"version", 1},
            {"name", "crowd-route"},
            {"nodes", nodes},
            {"crowd",
             {{"groups",
               nlohmann::json::array({{{"name", "g"},
                                       {"radius", 0.3},
                                       {"speed", {1.0, 1.2}},
                                       {"speedBuckets", 3},
                                       {"maxSpeed", 1.8},
                                       {"seed", 5}}})},
              {"schedule",
               nlohmann::json::array({{{"at", 0.2},
                                       {"group", "g"},
                                       {"command", "wander"},
                                       {"area", {{"center", {0.0, 0.0}}, {"halfExtents", {12.0, 9.0}}}},
                                       {"stagger", 1.0},
                                       {"dwell", {0.5, 2.0}}}})}}}};
}

enum class Arm { None, Smoothing, Integrating, Track };

struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    explicit Rig(Arm arm) {
        REQUIRE(engine.setCompositionJson(scene()).has_value());
        REQUIRE(engine.loadAudio(songWav()).has_value());
        REQUIRE(engine.params().find("crowds/g/speedScale") != nullptr);
        if (arm == Arm::Smoothing || arm == Arm::Integrating) {
            params::ModRoute r;
            r.source = "audio.bass";
            r.target = "crowds/g/speedScale";
            r.amount = 0.6f;
            r.chain.attackMs = 40.0f;
            r.chain.decayMs = 500.0f;
            r.chain.integrate = arm == Arm::Integrating;
            engine.modulator().addRoute(std::move(r));
            engine.rebind();
        }
        if (arm == Arm::Track) {
            params::Track t;
            t.target = "crowds/g/speedScale";
            t.component = 0;
            t.keys.push_back({0.0, {1.0f, 0, 0, 0}, params::KeyInterp::Linear, {}, {}});
            t.keys.push_back({4.0, {1.5f, 0, 0, 0}, params::KeyInterp::Linear, {}, {}});
            t.keys.push_back({8.0, {0.6f, 0, 0, 0}, params::KeyInterp::Linear, {}, {}});
            engine.timeline().addTrack(std::move(t));
            REQUIRE(engine.timeline().bind(engine.params()).has_value());
        }
    }
    void frame(long long k, double rate) {
        engine.update(FrameTime{static_cast<double>(k) / rate, k == 0 ? 0.0 : 1.0 / rate, static_cast<std::uint64_t>(k)});
    }
    void landing(long long k, double rate) { engine.update(FrameTime{static_cast<double>(k) / rate, 0.0, 0}); }
    [[nodiscard]] std::uint64_t hash() { return engine.composition()->navigatedCrowd().stateHash(); }
};

std::uint64_t played(Arm arm, long long frames, double rate) {
    Rig rig(arm);
    for (long long k = 0; k <= frames; ++k) {
        rig.frame(k, rate);
    }
    return rig.hash();
}

std::uint64_t sought(Arm arm, long long frames, double rate) {
    Rig rig(arm);
    rig.engine.setSeekFrameRate(rate);
    rig.engine.seekSeconds(static_cast<double>(frames) / rate);
    rig.landing(frames, rate);
    return rig.hash();
}

} // namespace

TEST_CASE("crowd route: a route onto speedScale reaches the offline crowd, and a seek equals a play", "[crowd][route][adr2225]") {
    const std::uint64_t none = played(Arm::None, 300, 60.0); // 5 s
    const std::uint64_t routed = played(Arm::Smoothing, 300, 60.0);
    CHECK(routed != none); // the route moves the crowd offline
    CHECK(sought(Arm::Smoothing, 300, 60.0) == routed);
    CHECK(sought(Arm::None, 300, 60.0) == none);
    // A render at 30 fps: two crowd steps a frame, and the crowd's seek lands on the same 1/60 instant.
    const std::uint64_t routed30 = played(Arm::Smoothing, 165, 30.0); // 5.5 s
    CHECK(sought(Arm::Smoothing, 165, 30.0) == routed30);
}

TEST_CASE("crowd route: a route that integrates is refused, so the crowd is the one with no route", "[crowd][route][adr2225]") {
    CHECK(played(Arm::Integrating, 240, 60.0) == played(Arm::None, 240, 60.0));
}

TEST_CASE("crowd route: a timeline track onto speedScale moves the crowd, the same on a play and a seek", "[crowd][route][adr2225]") {
    const std::uint64_t none = played(Arm::None, 420, 60.0);
    const std::uint64_t keyed = played(Arm::Track, 420, 60.0); // 7 s
    CHECK(keyed != none);
    CHECK(sought(Arm::Track, 420, 60.0) == keyed);
}
