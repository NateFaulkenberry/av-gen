// ADR-2427 (E-7, the Audio tab) and ADR-2428 (E-8, Timeline-lite): the ImGui-free logic -- what the tabs read, the
// patches they write, and the field edit that commits once.

#include "ui/edit/audio_logic.hpp"
#include "ui/edit/field_edit.hpp"
#include "ui/edit/timeline_logic.hpp"

#include <cctype>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

using namespace avgen::ui::edit;
using Catch::Matchers::WithinAbs;
using nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {
json stemsAnswer() {
    return json::parse(R"({"roles":["drums","bass","synth","vocal","other"],"stems":[
      {"key":"drums","label":"Drum bus","role":"drums","offsetSeconds":0.25,"gainDb":-3.0,"path":"/proj/assets/audio/stems/drums.wav","signalCount":22,
       "analysis":{"analysed":true,"silent":false,"durationSeconds":4.0,"diagnostics":[{"severity":"info","message":"fine"},{"severity":"warning","message":"clips at 0 dBFS"}]}},
      {"key":"bass","label":"bass","role":"bass","offsetSeconds":0,"gainDb":0,"path":"/proj/b.wav","signalCount":22,
       "analysis":{"analysed":false,"silent":true,"durationSeconds":0,"diagnostics":[]}}]})");
}
json projectDoc() {
    return json::parse(R"({"document":"project","hash":"sha256:x","content":{
      "feeds":{"beat":"stem.drums","levels":"role.bass"},
      "transport":{"tempo":{"bpm":120.0,"source":"user","anchor":0.5}},
      "sequence":{"duration":30,"shots":[{"name":"Intro","start":0,"duration":8,"scene":"a"},{"name":"Verse","start":8,"duration":12}],
        "markers":[{"time":0,"name":"INTRO","kind":"section"},{"time":1,"name":"b","kind":"beat"},{"time":2,"name":"b","kind":"beat"},{"time":12,"name":"hook","kind":"cue"}]},
      "timeline":{}}})");
}
// `audio.get_feeds`'s answer (ADR-2432).
json feedsAnswer() {
    return json::parse(R"({"feeds":{"beat":"stem.drums","levels":"role.bass"},"transport":{"tempo":{"bpm":120.0,"source":"user","anchor":0.5}},
      "tempoOverride":{"bpm":120.0,"source":"user"},"beatAnchor":0.5})");
}
// `sequencer.get_state {keys: true}`'s answer: tracks with their key times, and the ones the installed sequence owns.
json stateAnswer() {
    return json::parse(R"({"ownedBySequence":["cam/fov"],"tracks":[
      {"index":0,"target":"scene/fog","component":-1,"timeBase":"seconds","enabled":true,"keyDetails":[{"time":1,"value":[0.2],"interp":"linear"},{"time":4,"value":[0.5,0.1],"interp":"smooth"}]},
      {"index":1,"target":"cam/fov","component":0,"timeBase":"beats","keyDetails":[{"time":2,"value":[40],"interp":"linear"}]},
      {"index":2,"target":"no/keys"}]})");
}
TimelineView timeline(double minimum = 0.0) {
    return mergeTimeline(parseSequence(projectDoc(), minimum), parseTracks(stateAnswer()), minimum);
}
} // namespace

TEST_CASE("The stems list reads as rows with the index a patch needs", "[ui][edit][audio][adr2427]") {
    const auto rows = parseStems(stemsAnswer());
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].index == 0);
    CHECK(rows[0].key == "drums");
    CHECK(rows[0].role == "drums");
    CHECK(rows[0].file == "drums.wav");
    CHECK_THAT(rows[0].gainDb, WithinAbs(-3.0, 1e-9));
    CHECK_THAT(rows[0].offsetSeconds, WithinAbs(0.25, 1e-9));
    CHECK(rows[0].analysed);
    CHECK(rows[0].diagnostic == "clips at 0 dBFS"); // the first warning, not the info line
    CHECK(rows[1].index == 1);
    CHECK_FALSE(rows[1].analysed);
    CHECK(rows[1].silent);
    CHECK(parseStems(json::object()).empty());
}

TEST_CASE("A stem key comes from the file name and is unique", "[ui][edit][audio][adr2427]") {
    std::vector<StemRow> taken;
    CHECK(stemKeyFromFile("/x/Kick Drum (2).wav", taken) == "kick_drum_2");
    CHECK(stemKeyFromFile("/x/___.wav", taken) == "stem");
    CHECK(stemKeyFromFile("/x/Bass.flac", taken) == "bass");
    StemRow bass;
    bass.key = "bass";
    taken.push_back(bass);
    CHECK(stemKeyFromFile("/x/BASS.wav", taken) == "bass_2");
    bass.key = "bass_2";
    taken.push_back(bass);
    CHECK(stemKeyFromFile("/x/bass.mp3", taken) == "bass_3");
}

TEST_CASE("Gain is held to the engine's range, in tenths of a dB", "[ui][edit][audio][adr2427]") {
    CHECK_THAT(clampGainDb(40.0), WithinAbs(24.0, 1e-9));
    CHECK_THAT(clampGainDb(-99.0), WithinAbs(-24.0, 1e-9));
    CHECK_THAT(clampGainDb(-3.04), WithinAbs(-3.0, 1e-9));
    CHECK_THAT(clampGainDb(std::nan("")), WithinAbs(0.0, 1e-9));
}

TEST_CASE("Meters read the analysis and fall slowly", "[ui][edit][audio][adr2427]") {
    const Meters m = parseMeters(json::parse(R"({"hasAudio":true,"hasFrame":true,"bands":[0.9,0.5,2.0,0.1,0.0],"rms":0.3,"peak":0.8,"tempoBpm":118.5,"beatPhase":0.25,"timeSeconds":12.0})"));
    CHECK(m.hasAudio);
    CHECK_THAT(m.bands[2], WithinAbs(1.0, 1e-6)); // clamped
    CHECK_THAT(m.tempoBpm, WithinAbs(118.5, 1e-9));
    CHECK_THAT(meterStep(0.2f, 0.9f, 0.1), WithinAbs(0.9, 1e-6)); // rises at once
    CHECK_THAT(meterStep(0.9f, 0.1f, 0.1), WithinAbs(0.65, 1e-6)); // falls 2.5 per second
    CHECK_THAT(meterStep(0.3f, 0.1f, 1.0), WithinAbs(0.1, 1e-6)); // never below the target
    const Meters both = meterStep(m, Meters{}, 0.2);
    CHECK_THAT(both.bands[0], WithinAbs(0.4, 1e-6));
    CHECK_FALSE(parseMeters(json::object()).hasAudio);
}

TEST_CASE("The Audio tab's meter line says what the music/meter settings resolved to, and where it came from", "[ui][edit][audio]") {
    const Meters m = parseMeters(json::parse(
        R"({"hasAudio":true,"musical":{"beatsPerBar":4,"phraseBars":8,"downbeatBeat":1,"downbeatDetected":true,"phraseDetected":false}})"));
    CHECK(meterText(m) == "meter 4 beats a bar, 8-bar phrases (not detected), downbeat on beat 1 (detected)");
    // Control: an analysis with no musical block says nothing rather than "0 beats a bar".
    CHECK(meterText(parseMeters(json::object())).empty());
}

TEST_CASE("audio.get_feeds gives the feeds, the tempo override and the anchor", "[ui][edit][audio][adr2427]") {
    const AudioDocument d = parseAudioFeeds(feedsAnswer());
    REQUIRE(d.feeds.size() == 2);
    CHECK(d.feeds.at("beat") == "stem.drums");
    CHECK(d.hasTempo);
    CHECK_THAT(d.tempoBpm, WithinAbs(120.0, 1e-9));
    REQUIRE(d.anchor.has_value());
    CHECK_THAT(*d.anchor, WithinAbs(0.5, 1e-9));
    CHECK(feedsOfStem(d, "drums") == "beat");
    CHECK(feedsOfStem(d, "bass").empty()); // a role feed is not a stem feed
    CHECK_FALSE(parseAudioFeeds(json::object()).hasTempo);
}

TEST_CASE("Feed choices are the mix, each stem and each role", "[ui][edit][audio][adr2427]") {
    const auto stems = parseStems(stemsAnswer());
    const auto choices = feedChoices(stems);
    REQUIRE(choices.size() == 1 + stems.size() + kStemRoles.size());
    CHECK(choices[0].value == "audio");
    CHECK(choices[1].value == "stem.drums");
    CHECK(choices[1].label == "Drum bus (stem)");
    CHECK(feedLabel("role.bass", stems) == "Any bass");
    CHECK(feedLabel("", stems) == "Mix");
    CHECK(feedLabel("stem.gone", stems) == "gone (stem)");
}

TEST_CASE("Stem and feed edits are patches that test what they replace", "[ui][edit][audio][adr2427]") {
    const json gain = stemFieldPatch(1, "bass", "gainDb", -6.5);
    REQUIRE(gain.size() == 2);
    CHECK(gain[0] == json::parse(R"({"op":"test","path":"/assets/stems/1/key","value":"bass"})"));
    CHECK(gain[1] == json::parse(R"({"op":"add","path":"/assets/stems/1/gainDb","value":-6.5})"));

    const AudioDocument d = parseAudioFeeds(feedsAnswer());
    CHECK(feedPatch(d, "beat", "stem.bass") == json::parse(R"([{"op":"add","path":"/feeds/beat","value":"stem.bass"}])"));
    CHECK(feedPatch(d, "beat", "audio") == json::parse(R"([{"op":"remove","path":"/feeds/beat"}])"));
    CHECK(feedPatch(d, "history", "audio").empty()); // already the mix: nothing to write
}

TEST_CASE("Tempo and anchor edits keep what they do not touch", "[ui][edit][audio][adr2427]") {
    const AudioDocument d = parseAudioFeeds(feedsAnswer());
    const json tempo = tempoPatch(d, 128.0);
    CHECK(tempo[0].at("path") == "/transport/tempo");
    CHECK(tempo[0].at("value") == json::parse(R"({"bpm":128.0,"source":"user","anchor":0.5})")); // the anchor stays
    const json anchor = anchorPatch(d, 1.25);
    CHECK(anchor[0].at("value") == json::parse(R"({"bpm":120.0,"source":"user","anchor":1.25})"));
    CHECK(anchorPatch(d, -3.0)[0].at("value").at("anchor") == 0.0);
    CHECK(clearTempoPatch(d) == json::parse(R"([{"op":"remove","path":"/transport/tempo"}])"));
    AudioDocument none;
    CHECK(clearTempoPatch(none).empty());
    CHECK(tempoPatch(none, 100.0)[0].at("value") == json::parse(R"({"bpm":100.0,"source":"user"})"));
}

TEST_CASE("The timeline reads shots, markers and keys with the indexes edits need", "[ui][edit][timeline][adr2428]") {
    const TimelineView v = timeline();
    REQUIRE(v.haveDocument);
    REQUIRE(v.shots.size() == 2);
    CHECK(v.shots[1].name == "Verse");
    CHECK(v.shots[1].index == 1);
    CHECK_THAT(v.shots[1].end(), WithinAbs(20.0, 1e-9));
    REQUIRE(v.markers.size() == 2); // the beat markers are counted, not listed
    CHECK(v.beatMarkers == 2);
    CHECK(v.markers[1].name == "hook");
    CHECK(v.markers[1].index == 3); // its place among ALL markers: that is what a patch addresses
    CHECK(v.markers[1].kind == "cue");
    REQUIRE(v.tracks.size() == 2); // a track with no keyDetails is skipped
    CHECK(v.tracks[0].keys.size() == 2);
    CHECK_THAT(v.tracks[0].keys[1].time, WithinAbs(4.0, 1e-9));
    CHECK(v.tracks[0].keys[0].value == "0.2");
    CHECK(v.tracks[0].keys[1].value == "[0.5, 0.1]");
    CHECK(v.tracks[0].keys[1].interp == "smooth");
    CHECK_FALSE(v.tracks[0].ownedBySequence);
    CHECK(v.tracks[1].ownedBySequence);
    CHECK(v.tracks[1].timeBase == "beats");
    CHECK(v.totalKeys() == 3);
    CHECK_THAT(v.duration, WithinAbs(30.0, 1e-9)); // the sequence's own length
    CHECK_FALSE(parseSequence(json::object()).haveDocument);
    CHECK(parseTracks(json::object()).empty());
}

TEST_CASE("A key is named by its track and time, and a bad move is said before it is sent", "[ui][edit][timeline][adr2428]") {
    const TimelineView v = timeline();
    const TrackRow& t = v.tracks[0];
    CHECK(moveKeyArgs(t, 1.0, 2.5) == json::parse(R"({"target":"scene/fog","component":-1,"time":1.0,"newTime":2.5})"));
    CHECK(deleteKeyArgs(t, 4.0) == json::parse(R"({"target":"scene/fog","component":-1,"time":4.0})"));
    CHECK(moveRefusal(t, 1.0, 2.5).empty());
    CHECK(moveRefusal(t, 1.0, 1.0).empty());           // not moving at all
    CHECK(moveRefusal(t, 1.0, 4.0).find("already a key") != std::string::npos);
    CHECK(moveRefusal(t, 1.0, -1.0).find("before the start") != std::string::npos);
    CHECK(deleteRefusal(t).empty());
    CHECK(deleteRefusal(v.tracks[1]).find("only key") != std::string::npos);
}

TEST_CASE("Shot and marker edits are patches that test the name at the index", "[ui][edit][timeline][adr2428]") {
    const TimelineView v = timeline();
    CHECK(shotFieldPatch(v.shots[1], "duration", 6.5) ==
          json::parse(R"([{"op":"test","path":"/sequence/shots/1/name","value":"Verse"},{"op":"add","path":"/sequence/shots/1/duration","value":6.5}])"));
    CHECK(removeShotPatch(v.shots[0]) ==
          json::parse(R"([{"op":"test","path":"/sequence/shots/0/name","value":"Intro"},{"op":"remove","path":"/sequence/shots/0"}])"));
    CHECK(removeMarkerPatch(v.markers[1]) ==
          json::parse(R"([{"op":"test","path":"/sequence/markers/3/name","value":"hook"},{"op":"remove","path":"/sequence/markers/3"}])"));
    CHECK(shotFieldRefusal("duration", 0.0).find("length") != std::string::npos);
    CHECK(shotFieldRefusal("start", -1.0).find("before") != std::string::npos);
    CHECK(shotFieldRefusal("name", "").find("name") != std::string::npos);
    CHECK(shotFieldRefusal("duration", 4.0).empty());
}

TEST_CASE("The add buttons build their calls and default names", "[ui][edit][timeline][adr2428]") {
    const TimelineView v = timeline();
    CHECK(addMarkerArgs(12.5, "drop", true) == json::parse(R"({"time":12.5,"name":"drop","kind":"cue"})"));
    CHECK(addMarkerArgs(-2.0, "x", false).at("time") == 0.0);
    CHECK(addShotArgs(3.0, 0.0, "s").at("duration") == 8.0);
    CHECK(defaultShotName(v) == "Shot 3");
    CHECK(defaultMarkerName(v, true) == "Cue 3");
}

TEST_CASE("The ruler maps seconds to width and back", "[ui][edit][timeline][adr2428]") {
    CHECK_THAT(rulerX(15.0, 30.0, 600.0), WithinAbs(300.0, 1e-9));
    CHECK_THAT(rulerX(99.0, 30.0, 600.0), WithinAbs(600.0, 1e-9));
    CHECK_THAT(rulerX(5.0, 0.0, 600.0), WithinAbs(0.0, 1e-9));
    CHECK_THAT(rulerSeconds(150.0, 30.0, 600.0), WithinAbs(7.5, 1e-9));
    CHECK_THAT(rulerSeconds(-9.0, 30.0, 600.0), WithinAbs(0.0, 1e-9));
    CHECK(keyTimeText(2.0, "beats") == "2.00 beats");
    CHECK(keyTimeText(62.5, "seconds") == "1:02.50");
}

TEST_CASE("A numeric field commits once, on release, and holds the value until the read catches up", "[ui][edit][field][adr2427]") {
    FieldEdit f;
    const auto t0 = Clock::now();
    CHECK_THAT(f.shown("g", 1.0, t0), WithinAbs(1.0, 1e-12));
    f.begin("g", 1.0);
    CHECK(f.active());
    f.move("g", 2.0);
    f.move("g", 3.5);
    CHECK_THAT(f.shown("g", 1.0, t0), WithinAbs(3.5, 1e-12)); // the drag shows
    const auto due = f.end("g", 1.0, t0);
    REQUIRE(due.has_value());
    CHECK_THAT(*due, WithinAbs(3.5, 1e-12));
    CHECK_FALSE(f.active());
    CHECK_THAT(f.shown("g", 1.0, t0 + std::chrono::milliseconds{200}), WithinAbs(3.5, 1e-12)); // held: the read is behind
    CHECK_THAT(f.shown("g", 3.5, t0 + std::chrono::milliseconds{300}), WithinAbs(3.5, 1e-12));  // the read agrees: let go
    CHECK_THAT(f.shown("g", 1.0, t0 + std::chrono::milliseconds{310}), WithinAbs(1.0, 1e-12));
}

TEST_CASE("A field that ends where it began, or is cancelled, commits nothing", "[ui][edit][field][adr2427]") {
    FieldEdit f;
    const auto t0 = Clock::now();
    f.begin("a", 2.0);
    f.move("a", 5.0);
    f.move("a", 2.0);
    CHECK_FALSE(f.end("a", 2.0, t0).has_value());
    f.begin("b", 2.0);
    f.move("b", 9.0);
    f.cancel("b");
    CHECK_FALSE(f.end("b", 2.0, t0).has_value());
    CHECK_THAT(f.shown("b", 2.0, t0), WithinAbs(2.0, 1e-12));
    // a refused commit: the hold runs out and the engine's value shows again
    f.begin("c", 1.0);
    f.move("c", 4.0);
    REQUIRE(f.end("c", 1.0, t0).has_value());
    CHECK_THAT(f.shown("c", 1.0, t0 + std::chrono::seconds{2}), WithinAbs(1.0, 1e-12));
}

TEST_CASE("Ruler labels that would overprint each other are dropped", "[ui][timeline]") {
    // a hundred markers of one name, 10 px apart, each label 30 px wide: about one in four fits with a gap
    std::vector<float> xs, ws;
    for (int i = 0; i < 100; ++i) {
        xs.push_back(10.0f * static_cast<float>(i));
        ws.push_back(30.0f);
    }
    const std::vector<bool> shown = rulerLabelsShown(xs, ws, 6.0f);
    REQUIRE(shown.size() == 100);
    CHECK(shown[0]);
    int count = 0;
    float lastEnd = -1.0f;
    for (std::size_t i = 0; i < shown.size(); ++i) {
        if (shown[i]) {
            ++count;
            CHECK(xs[i] >= lastEnd);
            lastEnd = xs[i] + ws[i];
        }
    }
    CHECK(count == 25);
    // well-spaced labels all show, and an empty strip is empty
    CHECK(rulerLabelsShown({0.0f, 100.0f, 200.0f}, {30.0f, 30.0f, 30.0f}, 6.0f) == std::vector<bool>{true, true, true});
    CHECK(rulerLabelsShown({}, {}, 6.0f).empty());
}

TEST_CASE("No label the Timeline or Audio tab shows for a key or a feed is a raw dotted or slashed name", "[ui][edit][timeline][audio][adr2434]") {
    const TimelineView v = timeline();
    REQUIRE(v.tracks.size() == 2);
    CHECK(trackName(v.tracks[0]) == "Fog");
    CHECK(trackName(v.tracks[1]) == "Field of view [0]"); // the humaniser's own spelling, with the component
    for (const TrackRow& t : v.tracks) {
        const std::string name = trackName(t);
        INFO(name);
        CHECK(name.find('/') == std::string::npos);
        CHECK(name.find('.') == std::string::npos);
        CHECK(std::isupper(static_cast<unsigned char>(name[0])) != 0);
    }
    const auto stems = parseStems(stemsAnswer());
    for (const char* feed : {"stem.drums", "stem.gone", "role.bass", "role.nobody", "audio", ""}) {
        const std::string label = feedLabel(feed, stems);
        INFO(feed << " -> " << label);
        CHECK(label.find("stem.") == std::string::npos);
        CHECK(label.find("role.") == std::string::npos);
    }
    for (const FeedChoice& c : feedChoices(stems)) {
        CHECK(c.label.find('.') == std::string::npos);
    }
}

TEST_CASE("Ruler labels that would overprint each other are dropped", "[ui][timeline]") {
    // a hundred markers of one name, 10 px apart, each label 30 px wide: about one in four fits with a gap
    std::vector<float> xs, ws;
    for (int i = 0; i < 100; ++i) {
        xs.push_back(10.0f * static_cast<float>(i));
        ws.push_back(30.0f);
    }
    const std::vector<bool> shown = rulerLabelsShown(xs, ws, 6.0f);
    REQUIRE(shown.size() == 100);
    CHECK(shown[0]);
    int count = 0;
    float lastEnd = -1.0f;
    for (std::size_t i = 0; i < shown.size(); ++i) {
        if (shown[i]) {
            ++count;
            CHECK(xs[i] >= lastEnd);
            lastEnd = xs[i] + ws[i];
        }
    }
    CHECK(count == 25);
    // well-spaced labels all show, and an empty strip is empty
    CHECK(rulerLabelsShown({0.0f, 100.0f, 200.0f}, {30.0f, 30.0f, 30.0f}, 6.0f) == std::vector<bool>{true, true, true});
    CHECK(rulerLabelsShown({}, {}, 6.0f).empty());
}
