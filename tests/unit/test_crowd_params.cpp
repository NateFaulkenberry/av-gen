// ADR-2225 amendment (115 B3b part 2): the crowd's simulation parameters. `crowds/<group>/speedScale` steers the
// navigated crowd, which is replayed from checkpoints, so it has to be a pure function of the step; a route that
// integrates is refused. Environments are the committed Crowd Lab ones.
#include "crowd/crowd_desc.hpp"
#include "crowd/crowd_world.hpp"

#include "assets/asset_registry.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "signals/signal_bus.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <memory>
#include <cmath>
#include <random>

using namespace avgen;
namespace fs = std::filesystem;
using Catch::Matchers::ContainsSubstring;

namespace {

fs::path labDir() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "labs" / "crowd"; }
bool alienPresent() { return fs::is_regular_file(fs::path(AVGEN_SOURCE_DIR) / "assets" / "imported" / "alien.gltf"); }

struct Lab {
    params::ParameterSet parameters;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> composition;
};

std::unique_ptr<Lab> loadLab(const std::string& env) {
    std::ifstream in(labDir() / (env + ".scene.json"));
    nlohmann::json doc = nlohmann::json::parse(in);
    assets::AssetRegistry registry{labDir()};
    auto loaded = scene::Composition::fromJson(doc, registry);
    if (!loaded) {
        FAIL(loaded.error().message);
    }
    auto lab = std::make_unique<Lab>();
    lab->composition = std::move(*loaded);
    lab->composition->attach(lab->parameters, lab->modulator);
    lab->composition->setViewport(960, 540);
    REQUIRE_FALSE(lab->composition->navigatedCrowd().empty());
    return lab;
}

// A scale that changes over the song, as a track would: a pure function of the step.
float wobble(std::int64_t step) { return 1.0f + 0.4f * std::sin(static_cast<float>(step) / 90.0f); }

} // namespace

TEST_CASE("crowd params: the speed scale is clamped and snapped to 0.05", "[crowd][params][adr2225]") {
    CHECK(crowd::quantiseSpeedScale(1.0f) == 1.0f);
    CHECK(crowd::quantiseSpeedScale(0.0f) == 0.5f);
    CHECK(crowd::quantiseSpeedScale(9.0f) == 1.5f);
    CHECK(crowd::quantiseSpeedScale(1.02f) == 1.0f);
    CHECK(std::fabs(crowd::quantiseSpeedScale(1.03f) - 1.05f) < 1e-5f);
    CHECK(crowd::quantiseSpeedScale(std::nanf("")) == 1.0f);
}

TEST_CASE("crowd params: which paths steer the crowd", "[crowd][params][adr2225]") {
    CHECK(params::isCrowdSimulationParameter("crowds/walkers/speedScale"));
    CHECK(params::isCrowdSimulationParameter("scene/crowds/walkers/gather"));
    CHECK(params::isCrowdSimulationParameter("a/b/crowds/g/density"));
    CHECK_FALSE(params::isCrowdSimulationParameter("crowds/walkers/look"));
    CHECK_FALSE(params::isCrowdSimulationParameter("crowds/walkers/sway"));
    CHECK_FALSE(params::isCrowdSimulationParameter("nodes/crowds/speedScale"));
    CHECK_FALSE(params::isCrowdSimulationParameter("speedScale"));
}

TEST_CASE("crowd params: a route that integrates onto the crowd is refused, one that smooths is not", "[crowd][params][adr2225]") {
    signals::SignalBus bus;
    bus.declare("audio.bass");
    params::ParameterSet set;
    set.add(params::ParamDesc<float>{.path = "crowds/g/speedScale", .defaultValue = 1.0f, .hardMin = 0.5f, .hardMax = 1.5f});
    set.add(params::ParamDesc<float>{.path = "orb/scale", .defaultValue = 1.0f, .hardMin = 0.0f, .hardMax = 4.0f});
    params::Modulator mod;
    params::ModRoute integrating;
    integrating.source = "audio.bass";
    integrating.target = "crowds/g/speedScale";
    integrating.chain.integrate = true;
    mod.addRoute(integrating);
    params::ModRoute smoothing = integrating;
    smoothing.chain.integrate = false;
    smoothing.chain.attackMs = 20.0f;
    smoothing.chain.decayMs = 400.0f;
    mod.addRoute(smoothing);
    params::ModRoute elsewhere = integrating;
    elsewhere.target = "orb/scale";
    mod.addRoute(elsewhere);
    const auto bound = mod.bind(bus, set);
    REQUIRE_FALSE(bound);
    CHECK_THAT(bound.error().message, ContainsSubstring("route 0"));
    CHECK_THAT(bound.error().message, ContainsSubstring("refused"));
    CHECK(mod.routes()[0].targetParam == nullptr);
    CHECK(mod.routes()[1].targetParam != nullptr);
    CHECK(mod.routes()[2].targetParam != nullptr);
}

TEST_CASE("crowd params: scale 1 changes nothing, and a scale moves the crowd", "[crowd][params][adr2225]") {
    if (!alienPresent()) {
        SKIP("the CC0 alien is not present");
    }
    auto plain = loadLab("e08-replay");
    auto unit = loadLab("e08-replay");
    auto fast = loadLab("e08-replay");
    unit->composition->navigatedCrowd().setInputs([](int, std::int64_t) { return crowd::GroupInput{}; }, 7);
    fast->composition->navigatedCrowd().setInputs([](int, std::int64_t) { return crowd::GroupInput{1.5f}; }, 8);
    for (auto* lab : {plain.get(), unit.get(), fast.get()}) {
        lab->composition->navigatedCrowd().advanceTo(12.0);
    }
    CHECK(plain->composition->navigatedCrowd().stateHash() == unit->composition->navigatedCrowd().stateHash());
    CHECK(plain->composition->navigatedCrowd().stateHash() != fast->composition->navigatedCrowd().stateHash());
    // Faster legs go farther in the same time.
    const auto travelled = [](const crowd::CrowdWorld& w) {
        double sum = 0.0;
        for (std::size_t i = 0; i < w.size(); ++i) {
            sum += glm::length(w.state().pos[i] - w.agents()[i].position);
        }
        return sum;
    };
    CHECK(travelled(fast->composition->navigatedCrowd()) > travelled(plain->composition->navigatedCrowd()));
}

TEST_CASE("crowd params: a changing scale is the same on a checkpointed seek and a replay from zero", "[crowd][params][determinism][adr2225]") {
    if (!alienPresent()) {
        SKIP("the CC0 alien is not present");
    }
    auto reference = loadLab("e08-replay");
    crowd::CrowdWorld& ref = reference->composition->navigatedCrowd();
    ref.setInputs([](int g, std::int64_t k) { return crowd::GroupInput{g == 0 ? wobble(k) : 1.0f}; }, 11);
    ref.setCheckpoints(false);
    auto seeker = loadLab("e08-replay");
    crowd::CrowdWorld& w = seeker->composition->navigatedCrowd();
    w.setInputs([](int g, std::int64_t k) { return crowd::GroupInput{g == 0 ? wobble(k) : 1.0f}; }, 11);
    w.advanceTo(30.0);
    std::mt19937 rng(2227);
    std::uniform_real_distribution<double> pick(0.0, 30.0);
    for (int i = 0; i < 6; ++i) {
        const double t = pick(rng);
        w.advanceTo(t);
        ref.advanceToStep(0);
        ref.advanceTo(t);
        INFO("t = " << t);
        CHECK(w.stateHash() == ref.stateHash());
    }
    // A different key is different inputs: the checkpoints go, and the state is what the new inputs give.
    const std::size_t before = w.checkpointCount();
    CHECK(before > 0);
    w.setInputs([](int, std::int64_t) { return crowd::GroupInput{0.5f}; }, 12);
    CHECK(w.checkpointCount() <= 1); // only the fresh step-0 checkpoint
    CHECK(w.step() == 0);
}

TEST_CASE("crowd params: the composition registers speedScale per crowd and reads its base", "[crowd][params][adr2225]") {
    if (!alienPresent()) {
        SKIP("the CC0 alien is not present");
    }
    auto base = loadLab("e08-replay");
    auto slow = loadLab("e08-replay");
    auto* p = slow->parameters.findAs<float>("crowds/wanderA/speedScale");
    REQUIRE(p != nullptr);
    CHECK(p->flags().modulatable);
    CHECK(p->baseComponent(0) == 1.0f);
    REQUIRE(slow->parameters.findAs<float>("crowds/wanderA/gather") != nullptr);
    REQUIRE(slow->parameters.findAs<float>("crowds/wanderA/density") != nullptr);
    CHECK(slow->parameters.findAs<float>("crowds/wanderA/gather")->baseComponent(0) == 0.0f);
    CHECK(slow->parameters.findAs<float>("crowds/wanderA/density")->baseComponent(0) == 1.0f);
    p->setBase(0.5f);
    signals::SignalBus bus;
    FrameTime time;
    for (auto* lab : {base.get(), slow.get()}) {
        time.frameIndex = 600;
        time.renderTime = 10.0;
        time.deltaTime = 1.0 / 60.0;
        lab->parameters.resetFinals();
        lab->composition->updateBehaviour(time, bus);
    }
    CHECK(base->composition->navigatedCrowd().stateHash() != slow->composition->navigatedCrowd().stateHash());
}

TEST_CASE("crowd params: gather draws arrivals toward the destination, density spreads or packs the slots", "[crowd][params][adr2225]") {
    if (!alienPresent()) {
        SKIP("the CC0 alien is not present");
    }
    // e08: group wanderA is sent to an area at (-12, 10), 8 x 6 m, at 30 s; by 70 s every member has arrived.
    const auto spread = [](float gather, float density, std::uint64_t key) {
        auto lab = loadLab("e08-replay");
        crowd::CrowdWorld& w = lab->composition->navigatedCrowd();
        w.setInputs([=](int, std::int64_t) { return crowd::GroupInput{1.0f, gather, density}; }, key);
        w.advanceTo(70.0);
        double sum = 0.0;
        std::size_t n = 0;
        for (std::size_t i = 0; i < w.size(); ++i) {
            if (w.agents()[i].group == 0) {
                sum += glm::length(w.state().pos[i] - glm::vec2(-12.0f, 10.0f));
                ++n;
            }
        }
        return sum / static_cast<double>(n);
    };
    const double neutral = spread(0.0f, 1.0f, 21);
    CHECK(spread(1.0f, 1.0f, 22) < neutral);   // everyone is drawn to the centre
    CHECK(spread(0.0f, 0.5f, 23) < neutral);   // packed slots
    CHECK(spread(0.0f, 2.0f, 24) > neutral);   // spread slots
}

TEST_CASE("crowd params: gather and density at their defaults change nothing, and out-of-range values are clamped", "[crowd][params][adr2225]") {
    CHECK(crowd::clampGather(-1.0f) == 0.0f);
    CHECK(crowd::clampGather(7.0f) == 1.0f);
    CHECK(crowd::clampGather(std::nanf("")) == 0.0f);
    CHECK(crowd::clampDensity(0.0f) == crowd::kDensityMin);
    CHECK(crowd::clampDensity(99.0f) == crowd::kDensityMax);
    CHECK(crowd::clampDensity(std::nanf("")) == 1.0f);
    if (!alienPresent()) {
        SKIP("the CC0 alien is not present");
    }
    auto plain = loadLab("e09-formations");
    auto unit = loadLab("e09-formations");
    unit->composition->navigatedCrowd().setInputs([](int, std::int64_t) { return crowd::GroupInput{1.0f, 0.0f, 1.0f}; }, 31);
    plain->composition->navigatedCrowd().advanceTo(60.0);
    unit->composition->navigatedCrowd().advanceTo(60.0);
    CHECK(plain->composition->navigatedCrowd().stateHash() == unit->composition->navigatedCrowd().stateHash());
}

TEST_CASE("crowd params: changing gather and density are the same on a checkpointed seek and a replay from zero",
          "[crowd][params][determinism][adr2225]") {
    if (!alienPresent()) {
        SKIP("the CC0 alien is not present");
    }
    for (const char* env : {"e08-replay", "e09-formations"}) {
        const auto inputs = [](int, std::int64_t k) {
            const float t = static_cast<float>(k) / 60.0f;
            return crowd::GroupInput{1.0f, 0.5f + 0.5f * std::sin(t / 7.0f), 1.0f + 0.5f * std::sin(t / 5.0f)};
        };
        auto reference = loadLab(env);
        crowd::CrowdWorld& ref = reference->composition->navigatedCrowd();
        ref.setInputs(inputs, 41);
        ref.setCheckpoints(false);
        auto seeker = loadLab(env);
        crowd::CrowdWorld& w = seeker->composition->navigatedCrowd();
        w.setInputs(inputs, 41);
        w.advanceTo(50.0);
        std::mt19937 rng(2228);
        std::uniform_real_distribution<double> pick(0.0, 50.0);
        for (int i = 0; i < 5; ++i) {
            const double t = pick(rng);
            w.advanceTo(t);
            ref.advanceToStep(0);
            ref.advanceTo(t);
            INFO(env << " t = " << t);
            CHECK(w.stateHash() == ref.stateHash());
        }
    }
}
