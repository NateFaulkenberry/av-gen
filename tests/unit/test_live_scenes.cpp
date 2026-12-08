// The live scene switcher's decisions (ADR-1063, ADR-2425): stepping, program change, and the
// performer's response carried across a switch as offsets from each scene's own defaults.

#include "app/live_scenes.hpp"
#include "params/parameter_set.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using namespace avgen;
using Catch::Approx;

namespace {

void addResponse(params::ParameterSet& p, float sensitivity, float release) {
    p.add(params::ParamDesc<float>{.path = "sonic/response/sensitivity", .defaultValue = sensitivity, .hardMin = 0,
                                   .hardMax = 1, .softMin = 0, .softMax = 1});
    p.add(params::ParamDesc<float>{.path = "sonic/response/transient", .defaultValue = 0.5f, .hardMin = 0,
                                   .hardMax = 1, .softMin = 0, .softMax = 1});
    p.add(params::ParamDesc<float>{.path = "sonic/response/sustain", .defaultValue = 0.5f, .hardMin = 0,
                                   .hardMax = 1, .softMin = 0, .softMax = 1});
    p.add(params::ParamDesc<float>{.path = "sonic/response/attack", .defaultValue = 1.0f, .hardMin = 0.25f,
                                   .hardMax = 4, .softMin = 0.25f, .softMax = 4});
    p.add(params::ParamDesc<float>{.path = "sonic/response/release", .defaultValue = release, .hardMin = 0.25f,
                                   .hardMax = 4, .softMin = 0.25f, .softMax = 4});
}

} // namespace

TEST_CASE("Stepping wraps, and a program change picks a scene", "[live][adr1063]") {
    CHECK(app::steppedLiveScene(0, 1, 3) == 1);
    CHECK(app::steppedLiveScene(2, 1, 3) == 0);
    CHECK(app::steppedLiveScene(0, -1, 3) == 2);
    CHECK(app::steppedLiveScene(-1, 1, 3) == 0);
    CHECK(app::steppedLiveScene(-1, -1, 3) == 2);
    CHECK(app::steppedLiveScene(0, 1, 0) == -1);
    CHECK(app::liveSceneForProgram(0, 5) == 0);
    CHECK(app::liveSceneForProgram(7, 5) == 2);
    CHECK(app::liveSceneForProgram(3, 0) == -1);
}

TEST_CASE("The performer's response carries as offsets from each scene's defaults", "[live][adr1063]") {
    params::ParameterSet from;
    addResponse(from, 0.5f, 1.0f);
    from.find("sonic/response/sensitivity")->setBaseComponent(0, 0.65f); // the room needs +0.15
    from.find("sonic/response/release")->setBaseComponent(0, 2.0f);      // and twice the release
    const auto carry = app::captureResponse(from);
    REQUIRE(carry);
    params::ParameterSet to;
    addResponse(to, 0.6f, 0.5f); // a scene authored hotter and tighter
    app::applyResponse(*carry, to);
    CHECK(to.find("sonic/response/sensitivity")->baseComponent(0) == Approx(0.75f));
    CHECK(to.find("sonic/response/release")->baseComponent(0) == Approx(1.0f));
    CHECK(to.find("sonic/response/transient")->baseComponent(0) == Approx(0.5f));
    // Clamped to the range.
    from.find("sonic/response/sensitivity")->setBaseComponent(0, 1.0f);
    const auto high = app::captureResponse(from);
    REQUIRE(high);
    app::applyResponse(*high, to);
    CHECK(to.find("sonic/response/sensitivity")->baseComponent(0) == 1.0f);
    // A project with no response parameters has nothing to carry.
    params::ParameterSet none;
    CHECK_FALSE(app::captureResponse(none).has_value());
}

TEST_CASE("The switcher steps through the set the open project belongs to", "[live][adr1074]") {
    // A fixture index, not the real one: two sets interleaved with everything else.
}
