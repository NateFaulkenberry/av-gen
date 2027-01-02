// C1 notes (ADR-2277 amendment, ADR-2368 amendment): notes pinned to the scene, which feed the next revision.
// What is checked, without a window:
//   - a gesture is a pin or a box (clamped, corners in any order); a note has a number, a node link, a moment;
//   - snap and unsnap: a note keeps its words and its place, a removed node reads "node removed" and is never re-pointed;
//   - persistence: every command is one journal record; the journal folds back to the same notes after a reopen, a
//     delete is a status (not a rewrite), and a torn or unknown record never loses a note;
//   - the pick on a result image: the smallest `render.probe` rectangle under the point;
//   - the overlay's rule (what shows at a moment) and a result's moment from its manifest;
//   - the revision briefing: compact, structured, one line per note, with the removed node, the result, the moment;
//   - sent, resolved and reopened notes; the revision gate;
//   - openNote: a note's node opens in Inspect through the one selection;
//   - end to end with the fake `claude`: Request revision carries the open notes in the first turn's briefing, marks them
//     sent with the new iteration, offers them to resolve when it is Done, and the journal brings them back.

#include "ui/workspace/notes_model.hpp"

#include "ui/inspect/selection_logic.hpp"
#include "ui/workspace/create_logic.hpp"

#include "ai/control_plane.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>

using namespace avgen;
using namespace avgen::ui::workspace;
using nlohmann::json;
using avgen::ui::session::GateState;

namespace {

std::filesystem::path scratch(const char* label) {
    const auto p = std::filesystem::temp_directory_path() / ("avgen-notes-" + std::string(label) + "-" + std::to_string(::getpid()));
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p;
}

ui::session::SessionInfoView openProject(const std::filesystem::path& folder) {
    ui::session::SessionInfoView v;
    v.project.state = "open";
    v.project.file = (folder / "project.json").string();
    v.project.folder = folder.string();
    v.project.writable = true;
    v.revisions = {1, 1, 1, false};
    v.apiLevel = 3;
    return v;
}

NoteDraft pin(double x, double y, double t, std::string text, std::string node = {}) {
    NoteDraft d = draftFromGesture(x, y, x, y, 0.01, "viewport", t);
    d.text = std::move(text);
    d.node = std::move(node);
    return d;
}

const auto kAllNodesExist = [](const std::string&) { return true; };

} // namespace

TEST_CASE("A gesture is a pin or a box, clamped, corners in any order", "[ui][notes]") {
    const NoteDraft p = draftFromGesture(0.4, 0.5, 0.401, 0.502, 0.01, "viewport", 3.0);
    CHECK(p.kind == "pin");
    CHECK(p.x == 0.4);
    CHECK(p.y == 0.5);
    REQUIRE(p.time);
    CHECK(*p.time == 3.0);

    const NoteDraft box = draftFromGesture(0.6, 0.9, 0.2, 0.3, 0.01, "result", std::nullopt);
    CHECK(box.kind == "region");
    CHECK(box.source == "result");
    CHECK(box.x == 0.2);
    CHECK(box.y == 0.3);
    CHECK(box.x2 == 0.6);
    CHECK(box.y2 == 0.9);
    CHECK_FALSE(box.time);

    const NoteDraft out = draftFromGesture(-1.0, 0.5, 2.0, 0.6, 0.01, "viewport", std::nullopt); // dragged off the picture
    CHECK(out.x == 0.0);
    CHECK(out.x2 == 1.0);
    // A snap asks about a pin's point and a box's centre.
    CHECK(snapPoint(box).x == 0.4);
    CHECK(snapPoint(box).y == 0.6);
    CHECK(snapPoint(p).x == 0.4);
}

TEST_CASE("Snap and unsnap keep the note's words and place; a removed node reads 'node removed'", "[ui][notes][snap]") {
    NotesModel m;
    const auto added = m.add(pin(0.3, 0.4, 12.0, "too white", "Snare_Glow"), "s-1", "s-1/task-1", "2026-12-06T10:00:00Z");
    REQUIRE(added);
    const std::string id = (*added)["id"].get<std::string>();
    const Note* n = m.find(id);
    REQUIRE(n != nullptr);
    CHECK(n->node == "Snare_Glow");
    CHECK(m.numberOf(id) == 1);

    const std::function<bool(const std::string&)> present = [](const std::string& s) { return s == "Snare_Glow"; };
    CHECK(nodeLink(*n, present) == NodeLink::Snapped);
    CHECK(nodeLabel(*n, present) == "Snare_Glow");

    // The node leaves the scene: the note says so and keeps what it knew.
    const std::function<bool(const std::string&)> gone = [](const std::string&) { return false; };
    CHECK(nodeLink(*n, gone) == NodeLink::Removed);
    CHECK(nodeLabel(*n, gone) == "node removed");
    CHECK(n->node == "Snare_Glow");
    CHECK(n->text == "too white");

    // Unsnap: no node, same words and place. Snap again to another node.
    const auto un = m.unsnap(id);
    REQUIRE(un);
    CHECK((*un)["node"] == "");
    CHECK(m.find(id)->node.empty());
    CHECK(m.find(id)->x == 0.3);
    CHECK(nodeLabel(*m.find(id), gone) == "no node");
    const auto again = m.snap(id, "Heart_Core");
    REQUIRE(again);
    CHECK(m.find(id)->node == "Heart_Core");
    CHECK_FALSE(m.snap("no-such-note", "x"));
}

TEST_CASE("Notes persist as journal records and fold back after a reopen", "[ui][notes][journal]") {
    const auto folder = scratch("persist");
    const auto file = app::journalPath(folder);
    NotesModel m;
    std::vector<json> records;
    NoteDraft region = draftFromGesture(0.1, 0.2, 0.5, 0.6, 0.01, "result", 8.0);
    region.text = "blows out";
    region.outputJob = "job-5";
    region.outputFile = "renders/it1/onKick.png";
    region.outputSha = "abc";
    region.outputCurrent = false;
    region.node = "Heart_Core";
    NoteDraft time;
    time.kind = "time";
    time.time = 20.0;
    time.timeEnd = 24.5;
    time.text = "build-up too early";
    records.push_back(*m.add(pin(0.42, 0.31, 12.0, "too white", "Snare_Glow"), "s-1", "s-1/task-1", "t1"));
    records.push_back(*m.add(region, "s-1", "s-1/task-1", "t2"));
    records.push_back(*m.add(time, "s-1", "", "t3"));
    const std::string first = m.all()[0].id;
    records.push_back(*m.unsnap(first));
    records.push_back(*m.setText(first, "much too white"));
    records.push_back(*m.resolve(m.all()[1].id));
    records.push_back(*m.remove(m.all()[2].id));
    for (const json& r : records) {
        REQUIRE(app::appendJournalRecord(file, r));
    }

    auto read = app::readJournal(file);
    REQUIRE(read);
    CHECK(read->report.skipped() == 0);
    REQUIRE(read->notes.size() == 3); // a restated note is one note; a deleted one stays in the fold
    NotesModel back;
    back.reset(std::move(read->notes));
    REQUIRE(back.all().size() == 3);
    const Note& a = back.all()[0];
    CHECK(a.text == "much too white");
    CHECK(a.node.empty());
    CHECK(a.kind == "pin");
    CHECK(a.x == 0.42);
    CHECK(a.y == 0.31);
    CHECK(*a.time == 12.0);
    CHECK(a.iteration == "s-1/task-1");
    CHECK(a.status == "open");
    const Note& b = back.all()[1];
    CHECK(b.kind == "region");
    CHECK(b.status == "resolved");
    CHECK(b.outputJob == "job-5");
    CHECK(b.outputFile == "renders/it1/onKick.png");
    CHECK(b.outputSha == "abc");
    REQUIRE(b.outputCurrent);
    CHECK_FALSE(*b.outputCurrent);
    CHECK(b.node == "Heart_Core");
    CHECK(b.x2 == 0.5);
    CHECK(back.all()[2].status == "deleted");
    // Numbers count the live notes only; the deleted one has none; ids stay unique after a reopen.
    CHECK(back.live().size() == 2);
    CHECK(back.numberOf(a.id) == 1);
    CHECK(back.numberOf(b.id) == 2);
    CHECK(back.numberOf(back.all()[2].id) == 0);
    CHECK(back.openCount() == 1);
    const auto fresh = back.add(pin(0.1, 0.1, 1.0, "new"), "s-1", "", "t4"); // the same run token as before
    REQUIRE(fresh);
    for (const Note& n : back.all()) {
        CHECK(std::count_if(back.all().begin(), back.all().end(), [&](const Note& o) { return o.id == n.id; }) == 1);
    }
    // A time note keeps its range.
    CHECK(momentLabel(back.all()[2]) == "20.0-24.5 s");
    CHECK(momentLabel(a) == "12.0 s");

    // A torn last line never loses the notes before it.
    {
        std::ofstream out(file, std::ios::app);
        out << R"({"v":1,"type":"note","id":"s-1/n9","kind":"pi)";
    }
    auto torn = app::readJournal(file);
    REQUIRE(torn);
    CHECK(torn->notes.size() == 3);
    CHECK(torn->report.torn == 1);
    // A note record with a kind this build does not know is invalid, not fatal.
    auto folded = app::foldJournal(R"({"v":1,"type":"note","id":"x","kind":"lasso"})" "\n");
    CHECK(folded.notes.empty());
    CHECK(folded.report.invalid == 1);
}

TEST_CASE("What the overlay shows at a moment", "[ui][notes]") {
    NotesModel m;
    (void)m.add(pin(0.5, 0.5, 12.0, "a"), "s", "", "t");
    NoteDraft range;
    range.kind = "time";
    range.time = 20.0;
    range.timeEnd = 24.0;
    (void)m.add(range, "s", "", "t");
    NoteDraft none = pin(0.1, 0.1, 0.0, "no moment");
    none.time.reset();
    (void)m.add(none, "s", "", "t");
    const Note& p = m.all()[0];
    const Note& r = m.all()[1];
    const Note& w = m.all()[2];
    CHECK(visibleAt(p, 12.0));
    CHECK(visibleAt(p, 12.9));
    CHECK_FALSE(visibleAt(p, 14.0));
    CHECK(visibleAt(r, 22.0));
    CHECK(visibleAt(r, 24.8));
    CHECK_FALSE(visibleAt(r, 26.0));
    CHECK(visibleAt(w, 999.0));         // no moment: always
    CHECK(visibleAt(p, 500.0, 1e12));   // a result image shows its notes whatever the time
    CHECK(onViewport(p));
    NoteDraft res = pin(0.5, 0.5, 1.0, "r");
    res.source = "result";
    res.outputJob = "job-7";
    (void)m.add(res, "s", "", "t");
    CHECK(onResult(m.all()[3], "job-7"));
    CHECK_FALSE(onResult(m.all()[3], "job-8"));
    CHECK_FALSE(onViewport(m.all()[3]));
}

TEST_CASE("A pin on a result image takes the smallest rectangle under it", "[ui][notes][snap]") {
    const json probe = json::parse(R"({"camera":{},"visible":[
        {"node":"Ground","onScreen":true,"frame":{"left":0.0,"right":1.0,"top":0.5,"bottom":1.0}},
        {"node":"Heart_Group","onScreen":true,"frame":{"left":0.3,"right":0.7,"top":0.3,"bottom":0.9}},
        {"node":"Heart_Core","onScreen":true,"frame":{"left":0.4,"right":0.6,"top":0.5,"bottom":0.7}},
        {"node":"Hidden","onScreen":false,"frame":{"left":0.0,"right":1.0,"top":0.0,"bottom":1.0}},
        {"name":"no node key"}]})");
    const auto rects = parseProbeRects(probe);
    REQUIRE(rects.size() == 3); // the off-screen one and the malformed one are skipped
    CHECK(nodeAtPoint(rects, 0.5, 0.6) == "Heart_Core");   // inside all three: the smallest wins
    CHECK(nodeAtPoint(rects, 0.35, 0.8) == "Heart_Group"); // inside the group and the ground
    CHECK(nodeAtPoint(rects, 0.1, 0.9) == "Ground");
    CHECK(nodeAtPoint(rects, 0.1, 0.1).empty());           // the sky: no node
    CHECK(parseProbeRects(json::object()).empty());
}

TEST_CASE("A result's moment comes from its manifest", "[ui][notes]") {
    const json capture = json::parse(R"({"request":{"start":12.5,"fps":24}})");
    CHECK(momentFromManifest(capture, std::nullopt) == 12.5);
    CHECK(momentFromManifest(capture, 0) == 12.5);
    const auto later = momentFromManifest(capture, 48);
    REQUIRE(later);
    CHECK(*later == 14.5);
    CHECK_FALSE(momentFromManifest(json::object(), std::nullopt));
    CHECK_FALSE(momentFromManifest(json::parse(R"({"request":{}})"), std::nullopt));
}

TEST_CASE("The revision briefing is a compact block with one line per note", "[ui][notes][briefing]") {
    NotesModel m;
    (void)m.add(pin(0.42, 0.31, 12.0, "too white", "Snare_Glow"), "s", "s/task-1", "t");
    NoteDraft region = draftFromGesture(0.1, 0.2, 0.5, 0.6, 0.01, "result", 8.0);
    region.text = "should flare";
    region.outputJob = "job-5";
    region.outputFile = "/p/renders/it1/onKick.png";
    region.outputCurrent = false;
    region.node = "Old_Heart";
    (void)m.add(region, "s", "s/task-1", "t");
    NoteDraft time;
    time.kind = "time";
    time.time = 20.0;
    time.text = "too early";
    (void)m.add(time, "s", "s/task-2", "t");
    (void)m.resolve(m.all()[2].id); // resolved notes are not sent

    BriefingFacts facts;
    facts.nodeExists = [](const std::string& n) { return n != "Old_Heart"; };
    facts.iterationNumbers = {{"s/task-1", 1}, {"s/task-2", 2}};
    facts.parentNumber = 2;
    facts.parentSummary = "Thickened the fog.";
    const std::string text = revisionBriefing(m.open(), facts);
    INFO(text);
    CHECK(text.find("Review notes from the person (2 open)") == 0);
    CHECK(text.find("The previous iteration (#2) said: Thickened the fog.") != std::string::npos);
    CHECK(text.find("1. [pin] \"too white\" | node Snare_Glow | at 12.0 s | pin (0.42, 0.31) | on the editor viewport") !=
          std::string::npos);
    CHECK(text.find("| made on #1") != std::string::npos);
    CHECK(text.find("2. [region] \"should flare\" | node Old_Heart (removed from the scene) | at 8.0 s | region x 0.10-0.50, "
                    "y 0.20-0.60 | on result onKick.png (job-5), made from an earlier state of the scene") !=
          std::string::npos);
    CHECK(text.find("too early") == std::string::npos); // the resolved one
    CHECK(revisionBriefing({}, facts).empty());
    // One line per note plus the header, the summary and "notes:".
    CHECK(std::count(text.begin(), text.end(), '\n') == 5);
}

TEST_CASE("Sent notes are resolved or reopened with their iteration", "[ui][notes]") {
    NotesModel m;
    (void)m.add(pin(0.1, 0.1, 1.0, "a"), "s", "", "t");
    (void)m.add(pin(0.2, 0.2, 2.0, "b"), "s", "", "t");
    (void)m.add(pin(0.3, 0.3, 3.0, "c"), "s", "", "t");
    (void)m.resolve(m.all()[2].id);
    const std::vector<std::string> ids{m.all()[0].id, m.all()[1].id, m.all()[2].id};
    const auto sent = m.markSent(ids, "s/task-4");
    CHECK(sent.size() == 2); // the resolved one is not open, so it is not sent
    CHECK(m.openCount() == 0);
    CHECK(m.sentWith("s/task-4").size() == 2);
    CHECK(m.find(ids[0])->sentIn == "s/task-4");
    CHECK(m.reopenSentWith("s/task-4").size() == 2);
    CHECK(m.openCount() == 2);
    CHECK(m.find(ids[0])->sentIn.empty());
    (void)m.markSent(ids, "s/task-5");
    CHECK(m.resolveSentWith("s/task-5").size() == 2);
    CHECK(m.find(ids[1])->status == "resolved");
    CHECK(m.openCount() == 0);
}

TEST_CASE("Send carries open notes: it needs no words when notes are open, and never queues them", "[ui][notes][gate]") {
    ComposerFacts f;
    f.hasPlane = true;
    f.configured = true;
    f.projectOpen = true;
    CHECK(sendGate(f).state == GateState::Disabled); // no words, no notes
    f.openNotes = 2;
    CHECK(sendGate(f).enabled()); // the notes alone are a request
    f.taskRunning = true;
    CHECK(sendGate(f).state == GateState::Disabled); // while it runs, only words queue; the notes wait for it to end
    f.hasText = true;
    CHECK(sendGate(f).enabled());
}

TEST_CASE("A note's node opens in Inspect through the one selection (openNote)", "[ui][notes][inspect]") {
    ui::studio::StudioStore store;
    // No project: Inspect cannot be shown and the selection is left alone.
    CHECK_FALSE(ui::openNodeInInspect(store, "Heart_Core"));
    CHECK(store.workspace.project.selection.empty());

    ui::session::SessionInfoView info;
    info.project.state = "open";
    info.project.file = "/p/a.json";
    info.project.folder = "/p";
    info.revisions = {1, 1, 1, false};
    store.applyInfo(info);
    REQUIRE(store.setWorkspace(ui::shell::WorkspaceId::Create));
    CHECK_FALSE(ui::openNodeInInspect(store, "")); // an unsnapped note has nothing to open
    REQUIRE(ui::openNodeInInspect(store, "Heart_Core"));
    CHECK(store.workspace.current == ui::shell::WorkspaceId::Inspect);
    const ui::SelectionRef& primary = store.workspace.project.selection.primaryRef();
    CHECK(primary.kind == ui::SelectionRef::Kind::Node);
    CHECK(primary.name == "Heart_Core");
    (void)store.syncSelection();
    CHECK(store.workspace.project.subject.kind == ui::studio::InspectedSubject::Kind::Scene);
    CHECK(store.workspace.project.subject.ref.name == "Heart_Core");
}

TEST_CASE("Notes end to end: Request revision carries them, they are sent, offered to resolve, and survive a reopen",
          "[ui][notes][create][integration]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadComposition(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json")
                .has_value());
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane(engine, &jobs);
    rig.apply(plane);
    rig.script(std::vector<fake::Turn>{fake::Turn{"Dimmed the glow.", {}}, fake::Turn{"Dimmed the glow.", {}}});

    ui::studio::StudioStore store;
    CreateModel model("s-rev");
    model.plane = &plane;
    model.store = &store;
    const auto now = std::chrono::system_clock::now();
    const auto folder = scratch("revision");
    store.applyInfo(openProject(folder));
    model.update(now);

    // No notes yet: nothing to send.
    model.host.facts = [] {
        BriefingFacts facts;
        facts.nodeExists = kAllNodesExist;
        return facts;
    };
    CHECK_FALSE(model.sendWithWaiting("", now));

    // Two notes, made before any iteration, one snapped.
    const std::string snapped = model.addNote(pin(0.42, 0.31, 12.0, "too white", "Snare_Glow"), now);
    const std::string loose = model.addNote(pin(0.7, 0.2, 14.0, "flatten the sky"), now);
    REQUIRE_FALSE(snapped.empty());
    CHECK(model.notes().openCount() == 2);
    CHECK(app::readJournal(app::journalPath(folder))->notes.size() == 2); // written the moment they were made

    REQUIRE(model.sendWithWaiting("", now));
    REQUIRE(model.log().iterations().size() == 1);
    const Iteration& it = model.log().iterations().front();
    REQUIRE(it.task != nullptr);
    // The words default to the notes' request; the briefing carries the notes.
    CHECK(it.request == kRevisionDefaultRequest);
    CHECK(model.notes().find(snapped)->status == "sent");
    CHECK(model.notes().find(snapped)->sentIn == it.id);
    CHECK(model.notes().openCount() == 0);
    CHECK_FALSE(model.sendWithWaiting("again", now)); // no open notes, and one task at a time

    const auto task = it.task;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    while (!task->finished() && std::chrono::steady_clock::now() < deadline) {
        plane.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    plane.pump();
    REQUIRE(task->state() == ai::TaskState::Completed);
    model.update(now);

    const std::vector<std::string> sentToModel = rig.userMessages();
    REQUIRE_FALSE(sentToModel.empty());
    INFO(sentToModel.front());
    CHECK(sentToModel.front().find(kRevisionDefaultRequest) != std::string::npos);
    CHECK(sentToModel.front().find("Review notes from the person (2 open)") != std::string::npos);
    CHECK(sentToModel.front().find("\"too white\" | node Snare_Glow | at 12.0 s | pin (0.42, 0.31)") != std::string::npos);
    CHECK(sentToModel.front().find("\"flatten the sky\" | node none") != std::string::npos);

    // Done: the notes it was sent are offered to resolve.
    const auto addressed = model.addressed();
    REQUIRE(addressed.size() == 1);
    CHECK(addressed[0].iteration == it.id);
    CHECK(addressed[0].n == 1);
    CHECK(addressed[0].notes.size() == 2);
    model.record(model.notes().resolve(loose));
    CHECK(model.addressed()[0].notes.size() == 1);

    // Reopen: the notes come back from the journal, in the same state, with the iteration that took them.
    CreateModel again("s-rev2");
    again.store = &store; // no control plane: this is the journal's reader
    again.update(now);
    REQUIRE(again.notes().all().size() == 2);
    CHECK(again.notes().find(snapped)->status == "sent");
    CHECK(again.notes().find(snapped)->node == "Snare_Glow");
    CHECK(again.notes().find(loose)->status == "resolved");
    CHECK(again.addressed().size() == 1);
    CHECK(again.addressed()[0].notes.size() == 1);
}

TEST_CASE("A revision that did not finish gives its notes back", "[ui][notes][create]") {
    ui::studio::StudioStore store;
    CreateModel model("s-back");
    model.store = &store;
    const auto folder = scratch("giveback");
    store.applyInfo(openProject(folder));
    const auto now = std::chrono::system_clock::now();
    model.update(now);
    const std::string id = model.addNote(pin(0.5, 0.5, 1.0, "x"), now);
    // The notes were sent with an iteration the log does not hold (the run that sent it ended without an outcome).
    model.record(model.notes().markSent({id}, "s-gone/task-9"));
    CHECK(model.notes().find(id)->status == "sent");
    model.update(now);
    CHECK(model.notes().find(id)->status == "open");
    CHECK(model.notes().find(id)->sentIn.empty());
    // ...and that is what a reopen reads too.
    CHECK(app::readJournal(app::journalPath(folder))->notes.front().status == "open");
}

TEST_CASE("A scene note keeps its world anchor through the journal and tells the agent where it is", "[notes][inspect]") {
    using namespace avgen::ui::workspace;
    NotesModel model;
    NoteDraft d;
    d.kind = "pin";
    d.source = "scene";
    d.text = "move this left";
    d.node = "Boat";
    d.world = std::array<double, 3>{1.5, -2.0, 30.25};
    d.x = 0.4;
    d.y = 0.6;
    const auto record = model.add(d, "s1", "", "2026-12-15T00:00:00Z");
    REQUIRE(record.has_value());
    REQUIRE(record->at("anchor").contains("world"));
    // The journal's record is the whole of it: a reopen folds it back to the same place.
    const auto back = avgen::app::parseNote(*record);
    REQUIRE(back.has_value());
    REQUIRE(back->world.has_value());
    CHECK((*back->world)[0] == 1.5);
    CHECK((*back->world)[1] == -2.0);
    CHECK((*back->world)[2] == 30.25);
    CHECK(back->node == "Boat");
    // A note with no world has none after the round trip either.
    NoteDraft plain;
    plain.text = "x";
    const auto plainRecord = model.add(plain, "s1", "", "2026-12-15T00:00:00Z");
    REQUIRE(plainRecord.has_value());
    CHECK_FALSE(plainRecord->at("anchor").contains("world"));
    CHECK_FALSE(avgen::app::parseNote(*plainRecord)->world.has_value());
    // The revision briefing says where in the scene, not "a spot on the screen".
    const std::string briefing = revisionBriefing({model.find(back->id)}, BriefingFacts{});
    CHECK(briefing.find("world position (1.50, -2.00, 30.25)") != std::string::npos);
    CHECK(briefing.find("not tied to any camera") != std::string::npos);
    CHECK(whereLabel(*model.find(back->id)) == "scene");
}

TEST_CASE("A note on a result goes with a renamed project", "[ui][notes][moved][follow]") {
    NotesModel m;
    NoteDraft region = draftFromGesture(0.1, 0.2, 0.5, 0.6, 0.01, "result", 8.0);
    region.text = "should flare";
    region.outputJob = "job-5";
    region.outputFile = "/p/Show.avgen/renders/onKick.png";
    (void)m.add(region, "s", "s/task-1", "t");
    (void)m.add(pin(0.42, 0.31, 12.0, "too white", "Snare_Glow"), "s", "s/task-1", "t");
    const auto records = m.projectMoved({"/p/Show.avgen", "/p/Late.avgen"});
    REQUIRE(records.size() == 1); // only the note that names a file is written again
    CHECK(m.all()[0].outputFile == "/p/Late.avgen/renders/onKick.png");
    CHECK(records[0].dump().find("/p/Late.avgen/renders/onKick.png") != std::string::npos);
    CHECK(records[0].dump().find("Show.avgen") == std::string::npos);
}
