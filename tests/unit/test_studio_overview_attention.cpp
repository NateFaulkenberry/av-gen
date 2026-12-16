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

TEST_CASE("Overview's Needs attention words a file that cannot be read apart from one that is missing, once each",
          "[studio][overview]") {
    AppState state;
    state.phase = AppPhase::Project;
    state.unresolved = {{"/assets/scene/path", "worlds/cave.glb", "scene", "undecodable", "bad glTF"},
                        {"/assets/audio", "song.wav", "audio", "missing", "file not found"}};
    state.issues = {"scene: worlds/cave.glb (can't be read: bad glTF)", "audio: song.wav (not found)"};
    const json projectState = {{"warnings", json::array({"scene: bad glTF in /p/worlds/cave.glb",
                                                          "audio: cannot open /p/song.wav",
                                                          "scene: an unrelated scene warning"})}};
    const OverviewModel m = buildOverview(state, projectState, "/home/someone", false);
    REQUIRE(m.attention.size() == 3);
    CHECK(m.attention[0] == "scene: worlds/cave.glb (can't be read: bad glTF)");
    CHECK(m.attention[1] == "audio: song.wav (not found)");
    CHECK(m.attention[2] == "scene: an unrelated scene warning");
}

TEST_CASE("Overview lists only files outside the project, once each, each with Import", "[studio][overview][self-contained]") {
    AppState state;
    state.phase = AppPhase::Project;
    state.external = {{"/p/a.wav", "/songs/Sabertooth.wav", "audio", "", ""},
                      {"/p/b.wav", "/songs/Kick.wav", "stem", "", ""},
                      {"/p/env", "/skies/dusk.hdr", "environment", "", ""}};
    state.externalCount = 5;
    // Under the project folder, outside assets/: inside the project, so not listed.
    state.unmanaged = {{"/p/c.wav", "audio/Kick.wav", "stem", "", ""}};
    state.unmanagedCount = 1;
    const OverviewModel m = buildOverview(state, json::object(), "/home/someone", false);
    REQUIRE(m.elsewhere.size() == 4);
    CHECK(m.elsewhere[0].path == "/songs/Sabertooth.wav");
    CHECK(m.elsewhere[0].importable);
    CHECK(m.elsewhere[1].importable);
    CHECK_FALSE(m.elsewhere[2].importable); // an environment map is not imported by this call
    CHECK(m.elsewhere[3].text == "and 2 more");
    CHECK(m.elsewhere[3].path.empty());
    for (const ElsewhereRow& row : m.elsewhere) {
        CHECK(row.text.find("In the project folder") == std::string::npos);
        CHECK(row.path != "audio/Kick.wav");
    }

    AppState none;
    none.phase = AppPhase::Project;
    CHECK(buildOverview(none, json::object(), "/home/someone", false).elsewhere.empty());
}

TEST_CASE("Overview puts a Fix on the line a repair answers, and on no other", "[studio][overview][self-contained]") {
    AppState state;
    state.phase = AppPhase::Project;
    const std::string lag = "Late: it lines up with the mix 100.0 ms later than its offset puts it (correlation 0.90 there, "
                            "0.01 at its offset); the offset that aligns it is 0.1000 s";
    const std::string far = "Other: it does not match the mix within +-500 ms of its offset (correlation 0.03)";
    state.issues = {lag, far, "This project's assets folder is missing: nothing has been imported into it yet."};
    const json fixes = json::array({{{"id", "stem_offset:late"}, {"kind", "stem_offset"}, {"label", "Set the Offset"},
                                     {"warning", lag}, {"target", "late"}, {"detail", "Sets the offset to 0.1000 s."}},
                                    {{"id", "assets_folder"}, {"kind", "assets_folder"}, {"label", "Create It"},
                                     {"warning", ""}, {"target", "assets"}, {"detail", "Creates the folder."}}});
    const OverviewModel m = buildOverview(state, json{{"fixes", fixes}}, "/home/someone", false);
    REQUIRE(m.attention.size() == 3);
    REQUIRE(m.attentionFix.size() == 3);
    CHECK(m.attentionFix[0].id == "stem_offset:late");
    CHECK(m.attentionFix[1].id.empty()); // a stem that matches nothing is only ever a warning
    CHECK(m.attentionFix[2].id == "assets_folder");
}
