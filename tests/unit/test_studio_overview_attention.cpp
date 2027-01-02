// Overview's "Needs attention" lists each warning once (owner report, 2026-11-30): the open's warnings and the project
// state's warnings are the engine's one list seen twice, so the route-29 warning appeared two times.

#include "ui/warning_words.hpp"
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
    CHECK(std::ranges::count(m.attention, route, &AttentionRow::text) == 1);
    CHECK(m.attention.size() == 3);
    CHECK(m.attention.back().text == "a warning only the project state has");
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
    CHECK(m.attention[0].text == "scene: worlds/cave.glb (can't be read: bad glTF)");
    CHECK(m.attention[1].text == "audio: song.wav (not found)");
    CHECK(m.attention[2].text == "scene: an unrelated scene warning");
    CHECK(m.attention[0].title == "The scene file can't be read");
    CHECK(m.attention[0].under == "worlds/cave.glb: bad glTF");
    CHECK(m.attention[1].title == "The music is missing");
    CHECK(m.attention[1].under == "song.wav");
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
    CHECK(m.attention[0].fix.id == "stem_offset:late");
    CHECK(m.attention[1].fix.id.empty()); // a stem that matches nothing is only ever a warning
    CHECK(m.attention[2].fix.id == "assets_folder");
    CHECK(m.attention[2].fix.label == "Make it");
    CHECK(m.attention[2].title == "The assets folder is missing");
}

TEST_CASE("Overview says in plain words what the project holds, and that a new one holds nothing", "[studio][overview]") {
    AppState state;
    state.phase = AppPhase::Project;
    state.name = "Night Harbor";
    state.file = "/home/someone/Documents/AV Gen/Night Harbor/Night Harbor.json";
    state.dirty = true;
    state.hasComposition = true;
    const json full{{"nodeCount", 48}, {"hasAudio", true}, {"modulationRoutes", 1}, {"lights", 5}, {"timelineTracks", 6}};
    const OverviewModel m = buildOverview(state, full, "/home/someone", false);
    REQUIRE(m.facts.size() == 5);
    CHECK(m.facts[0].value == "48 objects");
    CHECK(m.facts[1].value == "Yes");
    CHECK(m.facts[2].value == "1 follows the music");
    CHECK(m.facts[3].value == "5");
    CHECK(m.facts[4].value == "6 tracks");
    CHECK_FALSE(m.fresh);
    CHECK(m.state == "unsaved changes");
    REQUIRE(m.next.size() == 4);
    CHECK(m.next[0].label == "Describe a change...");

    const OverviewModel empty = buildOverview(state, json{{"nodeCount", 0}, {"hasAudio", false}, {"modulationRoutes", 6}, {"lights", 1}}, "/home/someone", false);
    REQUIRE(empty.facts.size() == 5);
    CHECK(empty.facts[0].value == "Empty");
    CHECK(empty.facts[4].value == "None");
    CHECK(empty.facts[4].none);
    CHECK(empty.fresh);
    CHECK(empty.next[0].label == "Describe your world...");
    // Made of effects only, as a visualizer is.
    const json effects{{"nodeCount", 0}, {"shaderLayers", 31}, {"hasAudio", false}, {"modulationRoutes", 632}, {"lights", 1}};
    CHECK(buildOverview(state, effects, "/home/someone", false).facts[0].value == "31 effects");
    CHECK_FALSE(buildOverview(state, effects, "/home/someone", false).facts[0].none);
    CHECK(buildOverview(state, json{{"nodeCount", 0}, {"shaderLayers", 1}}, "/home/someone", false).facts[0].value == "1 effect");
    CHECK(buildOverview(state, nullptr, "/home/someone", false).facts.empty()); // not read yet
    CHECK(buildOverview(state, full, "/home/someone", true).next[0].id == "save"); // no assistants
}

TEST_CASE("Overview says the engine's warnings in plain words, and keeps the engine's own for agents", "[studio][overview]") {
    struct Case {
        const char* line;
        const char* title;
        const char* under;
    };
    AppState state;
    state.phase = AppPhase::Project;
    for (const Case& c : {
             Case{"stem 'Lamp' (lamp.wav): it does not match the mix within +-10 s of its offset (correlation 0.00): another song's stem, or "
                  "an offset further out; check its offset",
                  "Stem 'Lamp' (lamp.wav)", "This stem doesn't line up with the song. It may belong to another song, or start at another time."},
             Case{"stem 'Lamp' (lamp.wav): it covers 0.000..10.000 s and the mix 0..20.000 s; outside its own span it publishes nothing (its "
                  "signals read 0)",
                  "Stem 'Lamp' (lamp.wav)", "This stem doesn't play for the whole song. Where it has no sound, nothing follows it."},
             Case{"stem 'Lamp': the key 'a b' is not valid or is used twice; it is 'lamp' (routes on stem.lamp.* follow the key)", "Stem 'Lamp'",
                  "Its short name was taken or can't be used, so it has a new one. Reactions that used the old name may follow another stem."},
             Case{"the stems added together do not fit the mix (match 0.02) anywhere within 10 s of their offsets: they may belong to another song",
                  "The stems", "They don't line up with the song. They may belong to another song or version, or start at another time."},
             Case{"feeds.beat: no beat was found in stem 'lamp'; the beat clock follows the mix", "The beat follows the whole song",
                  "No beat was found in the stem it was set to."},
             Case{"route 29 (beat.source -> Lamp glow) does nothing: node 'lamp' names no emissiveField, so its light-wave depth multiplies nothing "
                  "[no-field]",
                  "A reaction does nothing", "From the beat to Lamp glow"},
             Case{"route 30 (beat.source -> procedural/lamp/material/emissive) does nothing: the chain settles to one value [flat-chain]",
                  "A reaction does nothing", "From the beat to lamp's Emissive. Its settings give the same value whatever it hears."},
             Case{"route 3: cannot open", "Route 3", "cannot open"}}) {
        CAPTURE(c.line);
        state.issues = {c.line};
        const OverviewModel m = buildOverview(state, json::object(), "/home/someone", false);
        REQUIRE(m.attention.size() == 1);
        CHECK(m.attention[0].title == c.title);
        CHECK(m.attention[0].under == c.under);
        CHECK(m.attention[0].text == c.line); // what a repair is matched by, whole
    }
}

TEST_CASE("A reaction that does nothing is one sentence in the names a person sees", "[studio][overview]") {
    const auto said = [](const char* line) {
        const auto w = avgen::ui::warningWords(line);
        return w ? w->sentence : std::string();
    };
    CHECK(said("route 29 (beat.source -> procedural/cManual/material/emissive) does nothing: the chain settles to one value [flat-chain]") ==
          "A reaction from the beat to cManual's Emissive does nothing. Its settings give the same value whatever it hears.");
    CHECK(said("route 2 (audio.bass -> scene/brightness) does nothing: something else [no-such-rule]") ==
          "A reaction from the bass to the scene's Brightness does nothing.");
    CHECK(said("route 2 (stem.vocals.rms -> nodes/heart/noiseAmount) does nothing: its amount is 0 [zero-amount]") ==
          "A reaction from the stem vocals to heart's Noise amount does nothing. Its amount is zero.");
    CHECK(said("track 4 (nodes/heart/noiseAmount) does nothing: it is written over [other]") ==
          "A timeline track on heart's Noise amount does nothing.");
    CHECK(said("modulation: 1 modulation route(s) could not be bound: route 0: no parameter 'nodes/gone/scale'") ==
          "A reaction doesn't work: What it follows, or what it changes, is not in this project.");
    CHECK(said("timeline: unknown targets: camera/position, camera/target") == "2 timeline tracks don't work: What they change is not in this project.");
    CHECK(said("something nobody has plainer words for").empty());
}

TEST_CASE("A scene that can't be read says which file it needs, and a warning said twice is one row", "[studio][overview]") {
    using avgen::ui::fileTroubleInWords;
    CHECK(fileTroubleInWords("scene file 'a.scene.json': scene file '/x/My Show.avgen/a.scene.json': material program: cannot read material file "
                             "'/x/My Show.avgen/../materials/steel.material.json'") == "It needs steel.material.json, and that file can't be read.");
    CHECK(fileTroubleInWords("scene file 'a.scene.json': a node has no name") == "a node has no name");
    CHECK(fileTroubleInWords("damaged").starts_with("damaged"));
    AppState state;
    state.phase = AppPhase::Project;
    state.issues = {"modulation: 2 modulation route(s) could not be bound: route 0", "project: 2 modulation route(s) could not be bound: route 1"};
    const OverviewModel m = buildOverview(state, json::object(), "/home/someone", false);
    REQUIRE(m.attention.size() == 1);
    CHECK(m.attention[0].title == "2 reactions don't work");
    CHECK(m.attention[0].text == state.issues[0] + "\n" + state.issues[1]);
}

TEST_CASE("Overview lists what is off in a project from someone else, one row for each kind", "[studio][overview][adr3500]") {
    AppState state;
    state.phase = AppPhase::Project;
    state.file = "/p/Night Harbor/Night Harbor.json";
    state.leftOut = {{"file", "tide.wav", "/home/someone/Music/tide.wav", "/home/someone/Music/tide.wav"},
                     {"shader", "ripple.wgsl", "/p/Night Harbor/shaders/ripple.wgsl", "a loop with no end"},
                     {"shader", "wave.wgsl", "/p/Night Harbor/shaders/wave.wgsl", "a loop with no end"},
                     {"sending", "10.0.0.5:9000", "", ""},
                     {"waiting", "glow.wgsl", "/p/Night Harbor/shaders/glow.wgsl", ""}};
    const OverviewModel m = buildOverview(state, json::object(), "/home/someone", false);
    REQUIRE(m.attention.size() == 4);
    CHECK(m.attention[0].title == "It wants another file on this Mac");
    CHECK(m.attention[0].under.ends_with("Music/tide.wav"));
    CHECK(m.attention[0].allow == "file");
    CHECK(m.attention[1].title == "2 effects could freeze this Mac");
    CHECK(m.attention[1].under == "shaders/ripple.wgsl and 1 more");
    CHECK(m.attention[1].allow == "shader");
    CHECK(m.attention[2].title == "It wants to send to another device");
    CHECK(m.attention[2].under == "10.0.0.5, port 9000");
    CHECK(m.attention[3].title == "A new effect is waiting for the show to end");
    CHECK(m.attention[3].allow.empty());
}
