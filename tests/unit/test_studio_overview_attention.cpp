// Overview's "Needs attention" lists each warning once (owner report, 2026-11-30): the open's warnings and the project
// state's warnings are the engine's one list seen twice, so the route-29 warning appeared two times.

#include "ui/studio/app_state.hpp"
#include "ui/studio/overview_model.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>

using nlohmann::json;
using namespace avgen::ui::studio;

TEST_CASE("Overview's Needs attention shows a warning the open and the project state both carry once",
          "[studio][overview]") {
    AppState state;
    state.phase = AppPhase::Project;
    const std::string route = "route 29 (beat.source -> procedural/cManual/material/emissive) does nothing";
    state.issues = {route, "audio: song.wav (missing)"};
    const json projectState = {{"warnings", json::array({route, "a warning only the project state has"})}};
    const OverviewModel m = buildOverview(state, projectState, "/home/someone", false);
    CHECK(std::ranges::count(m.attention, route) == 1);
    CHECK(m.attention.size() == 3);
    CHECK(m.attention.back() == "a warning only the project state has");
}
