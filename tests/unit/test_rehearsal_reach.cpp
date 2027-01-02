// ADR-3456: what a played control reaches, from the project's data alone.

#include "app/rehearsal_reach.hpp"
#include "params/modulation.hpp"
#include "signals/source.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <set>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;

namespace {

params::ModRoute route(const std::string& source, const std::string& target, const std::string& depth = {}) {
    params::ModRoute r;
    r.source = source;
    r.target = target;
    r.depthSource = depth;
    return r;
}

} // namespace

TEST_CASE("a control is followed through signals, gates, settings and loops", "[rehearsal][reach]") {
    signals::SourceRack rack;
    REQUIRE(rack.fromJson(json::array({
                              {{"kind", "signal"}, {"name", "a"}, {"settings", {{"inputs", {{{"source", "control.in"}}, {{"source", "signal.b"}}}}}}},
                              {{"kind", "signal"}, {"name", "b"}, {"settings", {{"inputs", {{{"source", "signal.a"}}}}}}},
                              {{"kind", "signal"}, {"name", "zero"}, {"settings", {{"inputs", {{{"source", "control.zero"}, {"amount", 0.0}}}}}}},
                              {{"kind", "lfo"}, {"name", "wave"}},
                          }))
                .has_value());
    std::vector<params::ModRoute> routes{route("signal.b", "x/one"),          route("lfo.wave", "x/two", "signal.a"),
                                         route("signal.zero", "x/three"),     route("control.in", "x/four"),
                                         route("control.speed", "sources/wave/rate"), route("control.off", "x/five")};
    routes[5].amount = 0.0f;
    const json scene{{"states", {{{"triggers", {{{"kind", "signal"}, {"signal", "control.scene"}}, {{"kind", "macro"}, {"signal", "push"}}}}}}},
                     {"routes", {{{"source", "control.alone"}}}},
                     {"control", {{"midi", "control.alone"}}}};
    const app::ControlReach reach(routes, rack, {scene});
    const auto from = [&](const std::string& signal) { return reach.from({signal}, {}, false); };

    CHECK(from("control.in").routes == std::set<std::size_t>{0, 1}); // round the loop once, and the gate
    CHECK(from("control.in").own == std::set<std::size_t>{3});       // judged by itself
    CHECK(from("control.speed").routes == std::set<std::size_t>{1}); // the setting of what route 1 reads
    CHECK_FALSE(from("control.zero").any());
    CHECK_FALSE(from("control.off").any());
    CHECK_FALSE(from("control.alone").any()); // a route and a mapping that name it are not another reader
    CHECK(from("control.scene").elsewhere);
    CHECK(from("macro.push").elsewhere);
    CHECK(reach.from({}, {"macros/push"}, false).elsewhere);
    CHECK_FALSE(from("control.in").elsewhere);
}
