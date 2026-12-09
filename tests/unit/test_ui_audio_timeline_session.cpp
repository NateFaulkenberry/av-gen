// ADR-2427 (E-7) and ADR-2428 (E-8) against a real engine and the operator session: every edit the Audio and
// Timeline tabs make is ONE entry of the one undo history, undoes, and is refused whole when it is stale or the show
// is on.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "support/synth.hpp"
#include "ui/edit/audio_logic.hpp"
#include "ui/edit/document_edit.hpp"
#include "ui/edit/timeline_logic.hpp"
#include "ui/session/tool_id.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <thread>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace ed = avgen::ui::edit;
namespace us = avgen::ui::session;
namespace tool = avgen::ui::session::tool;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_atl_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

fs::path writeWav(const fs::path& path) {
    constexpr std::uint32_t rate = 48000;
    const std::size_t frames = rate;
    auto mono = testsupport::mix(testsupport::clickTrack(120.0f, rate, frames), testsupport::sine(60.0f, rate, frames, 0.4f));
    auto file = audio::AudioFile::fromInterleaved(testsupport::interleave(mono, 2), 2, rate);
    REQUIRE(file.writeWav(path).has_value());
    return path;
}

struct Rig {
    fs::path root;
    fs::path wav;
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    api::LocalHost host{engine};
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;

    explicit Rig(const std::string& name) : root(freshDir(name)) {
        fs::create_directories(root / "in");
        wav = writeWav(root / "in" / "Drum Bus.wav");
        edits.attach(&engine);
        us::OperatorRoots roots;
        roots.readRoots = {root / "in"};
        roots.projectsFolder = root / "work";
        fs::create_directories(roots.projectsFolder);
        auto made = us::OperatorSession::create(host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump();
        client = std::make_unique<us::SessionClient>(op->session());
        const us::CallHandle h = client->call(tool::project_create, json{{"path", (root / "work" / "p").string()}, {"scene", "empty"}});
        settle(h);
        REQUIRE(h.result().success);
        // The project's own creation is not an edit to count.
        while (edits.history().undoSize() > 0 && edits.execute(app::EditAction::Undo, engine)) {
        }
    }
    ~Rig() {
        client.reset();
        op.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    // A deferred call completes when the host thread pumps it: this thread is the host thread.
    void settle(const us::CallHandle& h) {
        for (int i = 0; i < 400 && !h.done(); ++i) {
            op->session().pump();
            client->beginFrame();
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        REQUIRE(h.done());
    }
    ed::EditOutcome single(const std::string& label, const us::ToolId& t, json args, const us::Gate& gate = us::Gate::ok()) {
        ed::DocumentEditor editor(*client);
        ed::EditOutcome out;
        bool done = false;
        (void)editor.single(gate, label, t, std::move(args), [&](const ed::EditOutcome& o) {
            out = o;
            done = true;
        });
        for (int i = 0; i < 400 && !done; ++i) {
            op->session().pump();
            client->beginFrame();
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        REQUIRE(done);
        return out;
    }
    [[nodiscard]] json project() {
        const us::CallHandle h = client->call(tool::document_get, json{{"document", "project"}});
        settle(h);
        REQUIRE(h.result().success);
        return h.result().result;
    }
    // `audio.get_feeds`: what the Audio tab reads (ADR-2434).
    [[nodiscard]] ed::AudioDocument feeds() {
        const us::CallHandle h = client->call(tool::audio_get_feeds, json::object());
        settle(h);
        REQUIRE(h.result().success);
        return ed::parseAudioFeeds(h.result().result);
    }
    // The Timeline tab's two reads: the document for shots and markers, `sequencer.get_state {keys}` for the keys.
    [[nodiscard]] ed::TimelineView view() {
        const us::CallHandle h = client->call(tool::sequencer_get_state, json{{"keys", true}});
        settle(h);
        REQUIRE(h.result().success);
        return ed::mergeTimeline(ed::parseSequence(project()), ed::parseTracks(h.result().result));
    }
    [[nodiscard]] std::size_t entries() { return edits.history().undoSize(); }
};

// The gate the UI draws for a tool while a show runs (availability.cpp's showGate, from the catalogue tier).
us::Gate showGateOf(const us::ToolId& t) {
    REQUIRE(t.tierFor() != us::LiveTier::Safe);
    return us::Gate{us::GateState::Busy, "Not during a show: " + std::string(t.whyFor()), "Waits for the show to stop"};
}

} // namespace

TEST_CASE("E-7: a stem imports, edits and removes as one history entry each, and each undoes", "[ui][edit][audio][adr2427]") {
    Rig r("stem");
    ed::DocumentEditor editor(*r.client);
    const std::vector<ed::StemRow> none;
    const std::string key = ed::stemKeyFromFile(r.wav.string(), none);
    REQUIRE(key == "drum_bus");

    // import: one undoable tool call (ADR-2434), no explicit transaction
    const auto imported = r.single("Import stem " + key, tool::audio_import_stem, json{{"file", r.wav.string()}, {"key", key}});
    INFO(imported.say);
    REQUIRE(imported.ok);
    REQUIRE(r.engine.stems().size() == 1);
    CHECK(r.entries() == 1);
    CHECK(r.edits.history().undoLabel() == "Import an analysis stem"); // the implicit transaction is named for the tool's title, never its dotted name (ADR-2434)

    // gain, offset, role and label: each one patch, one entry
    const auto stems = [&] {
        const us::CallHandle h = r.client->call(tool::audio_list_stems);
        r.settle(h);
        REQUIRE(h.result().success);
        return ed::parseStems(h.result().result);
    };
    REQUIRE(stems().size() == 1);
    const us::Gate ok = us::Gate::ok();
    REQUIRE(editor.patch(ok, "Stem drum_bus gain -4.5 dB", ed::stemFieldPatch(0, key, "gainDb", -4.5)).ok);
    REQUIRE(editor.patch(ok, "Stem drum_bus offset 0.25 s", ed::stemFieldPatch(0, key, "offset", 0.25)).ok);
    REQUIRE(editor.patch(ok, "Stem drum_bus role: drums", ed::stemFieldPatch(0, key, "role", "drums")).ok);
    REQUIRE(editor.patch(ok, "Rename stem drum_bus", ed::stemFieldPatch(0, key, "label", "Drums")).ok);
    CHECK(r.entries() == 5);
    CHECK(r.engine.stems()[0].source.gainDb == -4.5f);
    CHECK(r.engine.stems()[0].source.offsetSeconds == 0.25);
    CHECK(r.engine.stems()[0].source.label == "Drums");
    const auto row = stems().front();
    CHECK(row.role == "drums");
    CHECK(row.label == "Drums");

    // undo walks them back, one at a time
    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    CHECK(r.engine.stems()[0].source.label != "Drums");
    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    CHECK(r.engine.stems()[0].source.offsetSeconds == 0.0);
    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    CHECK(r.engine.stems()[0].source.gainDb == 0.0f);
    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    CHECK(r.engine.stems().empty()); // the import itself is undoable
    REQUIRE(r.edits.execute(app::EditAction::Redo, r.engine));
    CHECK(r.engine.stems().size() == 1);
}

TEST_CASE("E-7: a stale stem index is refused whole and nothing is recorded", "[ui][edit][audio][adr2427]") {
    Rig r("stale");
    ed::DocumentEditor editor(*r.client);
    REQUIRE(r.single("Import stem a", tool::audio_import_stem, json{{"file", r.wav.string()}, {"key", "a"}}).ok);
    const std::size_t before = r.entries();
    const auto out = editor.patch(us::Gate::ok(), "Stem b gain", ed::stemFieldPatch(0, "b", "gainDb", 6.0)); // index 0 is "a"
    CHECK_FALSE(out.ok);
    CHECK_FALSE(out.say.empty());
    CHECK(r.entries() == before);
    CHECK(r.engine.stems()[0].source.gainDb == 0.0f);
    const auto range = editor.patch(us::Gate::ok(), "Stem a tempo", ed::tempoPatch(ed::AudioDocument{}, 9999.0));
    CHECK_FALSE(range.ok); // the engine's reader refuses a tempo that is not a tempo
    CHECK(r.entries() == before);
}

TEST_CASE("E-7: the feeds and the tempo override are one entry each and read back", "[ui][edit][audio][adr2427]") {
    Rig r("feeds");
    ed::DocumentEditor editor(*r.client);
    REQUIRE(r.single("Import stem a", tool::audio_import_stem, json{{"file", r.wav.string()}, {"key", "a"}}).ok);
    const std::size_t base = r.entries();
    ed::AudioDocument doc = r.feeds();
    REQUIRE(editor.patch(us::Gate::ok(), "Beat feed: a", ed::feedPatch(doc, "beat", "stem.a")).ok);
    REQUIRE(editor.patch(us::Gate::ok(), "Tempo 126", ed::tempoPatch(doc, 126.0)).ok);
    doc = r.feeds();
    CHECK(doc.feeds.at("beat") == "stem.a");
    CHECK(doc.hasTempo);
    CHECK(r.entries() == base + 2);
    REQUIRE(editor.patch(us::Gate::ok(), "Beat anchor", ed::anchorPatch(doc, 0.5)).ok);
    doc = r.feeds();
    REQUIRE(doc.anchor.has_value());
    CHECK(*doc.anchor == 0.5);
    REQUIRE(editor.patch(us::Gate::ok(), "Use detected", ed::clearTempoPatch(doc)).ok);
    CHECK_FALSE(r.feeds().hasTempo);
    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine)); // back to the override, anchor and all
    doc = r.feeds();
    CHECK(doc.hasTempo);
    REQUIRE(doc.anchor.has_value());
}

TEST_CASE("E-7: a stem is removed as one entry and its removal undoes", "[ui][edit][audio][adr2427]") {
    Rig r("remove");
    ed::DocumentEditor editor(*r.client);
    REQUIRE(r.single("Import stem a", tool::audio_import_stem, json{{"file", r.wav.string()}, {"key", "a"}}).ok);
    const std::size_t base = r.entries();
    REQUIRE(r.single("Remove stem a", tool::audio_remove_stem, json{{"key", "a"}}).ok);
    CHECK(r.engine.stems().empty());
    CHECK(r.entries() == base + 1);
    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    CHECK(r.engine.stems().size() == 1);
}

TEST_CASE("E-7 and E-8: during a show every write is refused with the reason and nothing changes", "[ui][edit][audio][timeline][live][adr2427][adr2428]") {
    Rig r("show");
    ed::DocumentEditor editor(*r.client);
    const std::size_t base = r.entries();
    const auto patch = editor.patch(showGateOf(tool::document_patch), "Stem a gain", ed::stemFieldPatch(0, "a", "gainDb", 3.0));
    CHECK_FALSE(patch.ok);
    CHECK(patch.say.find("Not during a show") != std::string::npos);
    const auto imported = r.single("Import", tool::audio_import_stem, json{{"file", r.wav.string()}}, showGateOf(tool::audio_import_stem));
    CHECK_FALSE(imported.ok);
    CHECK(imported.say.find("Not during a show") != std::string::npos);
    bool refused = false;
    CHECK_FALSE(editor.single(showGateOf(tool::sequencer_move_key), "Move key", tool::sequencer_move_key, json::object(),
                              [&](const ed::EditOutcome& o) { refused = !o.ok && o.say.find("Not during a show") != std::string::npos; }));
    CHECK(refused);
    CHECK(r.entries() == base);
    CHECK(r.engine.stems().empty());
}

TEST_CASE("E-8: a key is added, moved and deleted with one entry each, and a bad move changes nothing", "[ui][edit][timeline][adr2428]") {
    Rig r("keys");
    // The empty project has no parameter to key; a node-less scene still has the environment's.
    const us::CallHandle found = r.client->call(tool::parameter_search, json{{"query", "fog"}, {"limit", 1}});
    r.settle(found);
    REQUIRE(found.result().success);
    REQUIRE_FALSE(found.result().result.at("parameters").empty());
    const std::string path = found.result().result.at("parameters")[0].at("path");

    const std::size_t base = r.entries();
    REQUIRE(r.single("Add key", tool::sequencer_add_keyframe, json{{"target", path}, {"time", 1.0}, {"value", 0.2}}).ok);
    REQUIRE(r.single("Add key", tool::sequencer_add_keyframe, json{{"target", path}, {"time", 3.0}, {"value", 0.6}}).ok);
    CHECK(r.entries() == base + 2);

    ed::TimelineView view = r.view();
    REQUIRE(view.tracks.size() == 1);
    const ed::TrackRow track = view.tracks[0];
    REQUIRE(track.keys.size() == 2);
    CHECK(ed::moveRefusal(track, 1.0, 3.0).find("already a key") != std::string::npos); // said before it is sent

    const auto moved = r.single("Move key", tool::sequencer_move_key, ed::moveKeyArgs(track, 1.0, 2.0));
    INFO(moved.say);
    REQUIRE(moved.ok);
    CHECK(r.entries() == base + 3);
    view = r.view();
    CHECK(view.tracks[0].keys[0].time == 2.0);
    CHECK(view.tracks[0].keys[0].value == "0.2"); // the value went with it
    CHECK(view.tracks[0].keys[0].interp == "smooth");

    const auto onto = r.single("Move key", tool::sequencer_move_key, ed::moveKeyArgs(view.tracks[0], 2.0, 3.0));
    CHECK_FALSE(onto.ok); // the engine refuses it too: a move never replaces a key
    CHECK(r.entries() == base + 3);

    REQUIRE(r.single("Delete key", tool::sequencer_delete_key, ed::deleteKeyArgs(view.tracks[0], 2.0)).ok);
    CHECK(r.entries() == base + 4);
    view = r.view();
    REQUIRE(view.tracks[0].keys.size() == 1);
    CHECK(ed::deleteRefusal(view.tracks[0]).find("only key") != std::string::npos);
    CHECK_FALSE(r.single("Delete key", tool::sequencer_delete_key, ed::deleteKeyArgs(view.tracks[0], 3.0)).ok); // the engine agrees

    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine)); // the delete comes back
    view = r.view();
    CHECK(view.tracks[0].keys.size() == 2);
}

TEST_CASE("E-8: markers and shots are added, a shot is edited and removed, and a marker is removed, each as one entry", "[ui][edit][timeline][adr2428]") {
    Rig r("shots");
    const std::size_t base = r.entries();
    REQUIRE(r.single("Add marker", tool::sequence_add_marker, ed::addMarkerArgs(12.0, "hook", true)).ok);
    REQUIRE(r.single("Add shot", tool::sequence_add_shot, ed::addShotArgs(0.0, 8.0, "Intro")).ok);
    REQUIRE(r.single("Add shot", tool::sequence_add_shot, ed::addShotArgs(8.0, 6.0, "Verse")).ok);
    CHECK(r.entries() == base + 3);

    ed::TimelineView view = r.view();
    REQUIRE(view.shots.size() == 2);
    REQUIRE(view.markers.size() == 1);
    CHECK(view.markers[0].name == "hook");
    ed::DocumentEditor editor(*r.client);
    const us::Gate ok = us::Gate::ok();

    REQUIRE(editor.patch(ok, "Rename shot 2", ed::shotFieldPatch(view.shots[1], "name", "Chorus")).ok);
    const ed::ShotRow beforeRename = view.shots[1];
    view = r.view();
    REQUIRE(editor.patch(ok, "Shot 2 length", ed::shotFieldPatch(view.shots[1], "duration", 10.0)).ok);
    CHECK(r.entries() == base + 5);
    view = r.view();
    CHECK(view.shots[1].name == "Chorus");
    CHECK(view.shots[1].duration == 10.0);

    // a read made before the rename now names the wrong shot: refused, nothing changes
    ed::ShotRow stale = beforeRename; // still called "Verse" in the read that was made before the rename
    CHECK_FALSE(editor.patch(ok, "Remove shot Verse", ed::removeShotPatch(stale)).ok);
    CHECK(r.entries() == base + 5);

    REQUIRE(editor.patch(ok, "Remove shot", ed::removeShotPatch(view.shots[0])).ok);
    REQUIRE(editor.patch(ok, "Remove marker", ed::removeMarkerPatch(view.markers[0])).ok);
    view = r.view();
    CHECK(view.shots.size() == 1);
    CHECK(view.markers.empty());
    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    view = r.view();
    CHECK(view.markers.size() == 1); // the marker is back
}

TEST_CASE("E-7: the main track imports as one entry", "[ui][edit][audio][adr2427]") {
    Rig r("main");
    ed::DocumentEditor editor(*r.client);
    CHECK_FALSE(r.engine.hasAudio());
    const auto out = r.single("Import main track", tool::asset_import_audio, json{{"file", r.wav.string()}});
    INFO(out.say);
    REQUIRE(out.ok);
    CHECK(r.engine.hasAudio());
    CHECK(r.entries() == 1);
    CHECK(r.edits.history().undoLabel() == "Import audio"); // as above (ADR-2434)
    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    CHECK_FALSE(r.engine.hasAudio());
}
