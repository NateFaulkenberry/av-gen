// ADR-2462 (E-14): the three rows the E-15 audit found missing. Render settings (codec, quality, supersample, AOVs),
// the project's effects including a light's stack, and the camera's direction and shot spans are each editable in Edit
// through `document.patch {project}`: one history entry per edit, named for what changed, refused whole when stale or
// during a show, and undone by Cmd+Z. And every pointer the pointer table routes to Edit lands on a drawn row.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "ui/edit/direction_logic.hpp"
#include "ui/edit/document_edit.hpp"
#include "ui/edit/effects_logic.hpp"
#include "ui/edit/handoff_logic.hpp"
#include "ui/edit/landing_logic.hpp"
#include "ui/edit/pointer_editor.hpp"
#include "ui/edit/render_edit_logic.hpp"
#include "ui/effects_panel_logic.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/tool_id.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "world/effects/effect_stack.hpp"

#include <fstream>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <regex>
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
    const fs::path dir = fs::temp_directory_path() / ("avgen_e14_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    api::LocalHost host{engine};
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    ed::DocumentEditor editor;

    explicit Rig(const std::string& name) : root(freshDir(name)), editor(makeClient()) {}
    ~Rig() {
        client.reset();
        op.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    us::SessionClient& makeClient() {
        edits.attach(&engine);
        us::OperatorRoots roots;
        roots.granted = {root / "work"};
        fs::create_directories(roots.granted.front());
        auto made = us::OperatorSession::create(host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump();
        client = std::make_unique<us::SessionClient>(op->session());
        const us::CallHandle h = client->call(tool::project_create, json{{"path", (root / "work" / "p").string()}, {"scene", "empty"}});
        settle(h);
        REQUIRE(h.result().success);
        while (edits.history().undoSize() > 0 && edits.execute(app::EditAction::Undo, engine)) {
        }
        return *client;
    }
    void settle(const us::CallHandle& h) {
        for (int i = 0; i < 400 && !h.done(); ++i) {
            op->session().pump();
            client->beginFrame();
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        REQUIRE(h.done());
    }
    [[nodiscard]] json content() {
        const us::CallHandle h = client->call(tool::document_get, json{{"document", "project"}});
        settle(h);
        REQUIRE(h.result().success);
        return h.result().result.at("content");
    }
    [[nodiscard]] std::size_t entries() { return edits.history().undoSize(); }
    void undo() { REQUIRE(edits.execute(app::EditAction::Undo, engine)); }
    void redo() { REQUIRE(edits.execute(app::EditAction::Redo, engine)); }
    // One patch through the same editor the UI uses.
    ed::EditOutcome patch(const std::string& label, json ops) { return editor.patch(us::Gate::ok(), label, std::move(ops)); }
};

us::Gate showGateOf(const us::ToolId& t) {
    REQUIRE(t.tierFor() != us::LiveTier::Safe);
    return us::Gate{us::GateState::Busy, "Not during a show: " + std::string(t.whyFor()), "Waits for the show to stop"};
}

// A history label is what a person reads: no dotted tool or parameter name in it.
bool rawName(const std::string& label) {
    static const std::regex dotted("[a-z][A-Za-z0-9_]*\\.[a-z][A-Za-z]*");
    return std::regex_search(label, dotted);
}

} // namespace

// ---- render settings ----------------------------------------------------------------------------------------------

TEST_CASE("E-14 render: the value clamps and the AOV list stays canonical", "[ui][edit][render][adr2462]") {
    CHECK(ed::clampQuality(-5) == 0);
    CHECK(ed::clampQuality(250) == 100);
    CHECK(ed::clampQuality(72.4) == 72);
    CHECK(ed::clampSupersample(0.2) == 1.0);
    CHECK(ed::clampSupersample(9) == 2.0);
    CHECK(ed::clampSupersample(1.4999) == 1.5);
    const std::vector<std::string> all = ed::aovChoices();
    REQUIRE(all.size() >= 2);
    // Switching on in any order gives the canonical order; a name this build does not know is dropped; off removes it.
    std::string list = ed::aovsWith("", all[1], true);
    list = ed::aovsWith(list, all[0], true);
    CHECK(list == all[0] + "," + all[1]);
    CHECK(ed::aovsSelected(list + ",not-a-pass").size() == 2);
    CHECK(ed::aovsWith(list, all[0], false) == all[1]);
    CHECK(ed::aovsWith(all[0], all[0], false).empty());
    for (const std::string& l : {ed::renderCodecLabel("h264"), ed::renderQualityLabel(80), ed::renderSupersampleLabel(1.5), ed::renderAovLabel(all[0], true)}) {
        INFO(l);
        CHECK_FALSE(rawName(l));
    }
}

TEST_CASE("E-14 render: codec, quality, supersample and AOVs are one entry each and each undoes", "[ui][edit][render][adr2462]") {
    Rig r("render");
    const app::RenderSettings was = r.engine.renderSettings();
    const std::string aov = ed::aovChoices().front();
    const std::size_t base = r.entries();

    REQUIRE(r.patch(ed::renderCodecLabel("hevc"), ed::renderFieldPatch("codec", was.codec, "hevc")).ok);
    REQUIRE(r.patch(ed::renderQualityLabel(55), ed::renderFieldPatch("quality", was.quality, 55)).ok);
    REQUIRE(r.patch(ed::renderSupersampleLabel(1.5), ed::renderFieldPatch("supersample", static_cast<double>(was.supersample), 1.5)).ok);
    CHECK(r.engine.renderSettings().supersample == 1.5f);
    // AOVs and supersampling above 1 cannot stand together: the panel says so first, and the engine refuses it too.
    CHECK_FALSE(ed::aovSupersampleConflict(aov, 1.5).empty());
    CHECK(ed::aovSupersampleConflict(aov, 1.0).empty());
    CHECK(ed::aovSupersampleConflict("", 2.0).empty());
    CHECK_FALSE(r.patch(ed::renderAovLabel(aov, true), ed::renderFieldPatch("aovs", was.aovs, ed::aovsWith(was.aovs, aov, true))).ok);
    CHECK(r.entries() == base + 3);
    REQUIRE(r.patch(ed::renderSupersampleLabel(1.0), ed::renderFieldPatch("supersample", 1.5, 1.0)).ok);
    REQUIRE(r.patch(ed::renderAovLabel(aov, true), ed::renderFieldPatch("aovs", was.aovs, ed::aovsWith(was.aovs, aov, true))).ok);
    CHECK(r.entries() == base + 5);
    CHECK(r.engine.renderSettings().codec == "hevc");
    CHECK(r.engine.renderSettings().quality == 55);
    CHECK(r.engine.renderSettings().supersample == 1.0f);
    CHECK(r.engine.renderSettings().aovs == aov);
    CHECK(r.edits.history().undoLabel() == ed::renderAovLabel(aov, true)); // the label a person reads
    CHECK(r.content().at("render").at("quality") == 55);

    r.undo();
    CHECK(r.engine.renderSettings().aovs == was.aovs);
    r.undo();
    CHECK(r.engine.renderSettings().supersample == 1.5f);
    r.undo();
    CHECK(r.engine.renderSettings().supersample == was.supersample);
    r.undo();
    r.undo();
    CHECK(r.engine.renderSettings().codec == was.codec);
    CHECK(r.engine.renderSettings().quality == was.quality);
    r.redo();
    CHECK(r.engine.renderSettings().codec == "hevc");
}

TEST_CASE("G-4b render: draw distance, video backend, mux audio and encoder threads are one entry each and each undoes",
          "[ui][edit][render][adr2467]") {
    Rig r("render_g4b");
    const app::RenderSettings was = r.engine.renderSettings();
    const std::size_t base = r.entries();
    CHECK(ed::clampEncoderThreads(-3) == 0);
    CHECK(ed::clampEncoderThreads(99) == ed::kMaxEncoderThreads);
    CHECK(ed::clampEncoderThreads(3.4) == 3);
    // Every word the control offers is one the engine accepts (the render block validates on load).
    for (const std::string& limits : ed::drawDistanceChoices()) {
        CHECK_FALSE(ed::drawDistanceName(limits).empty());
    }
    CHECK(ed::videoBackendChoices() == std::vector<std::string>{"auto", "native", "ffmpeg"});

    REQUIRE(r.patch(ed::renderDrawDistanceLabel("unlimited"), ed::renderFieldPatch("limits", was.limits, "unlimited")).ok);
    REQUIRE(r.patch(ed::renderBackendLabel("ffmpeg"), ed::renderFieldPatch("backend", was.backend, "ffmpeg")).ok);
    REQUIRE(r.patch(ed::renderMuxAudioLabel(!was.muxAudio), ed::renderFieldPatch("muxAudio", was.muxAudio, !was.muxAudio)).ok);
    REQUIRE(r.patch(ed::renderEncoderThreadsLabel(3), ed::renderFieldPatch("encoderThreads", was.encoderThreads, 3)).ok);
    CHECK(r.entries() == base + 4);
    CHECK(r.engine.renderSettings().limits == "unlimited");
    CHECK(r.engine.renderSettings().backend == "ffmpeg");
    CHECK(r.engine.renderSettings().muxAudio == !was.muxAudio);
    CHECK(r.engine.renderSettings().encoderThreads == 3);
    CHECK(r.content().at("render").at("limits") == "unlimited");
    CHECK(r.edits.history().undoLabel() == ed::renderEncoderThreadsLabel(3));
    CHECK_FALSE(rawName(ed::renderEncoderThreadsLabel(3)));
    CHECK_FALSE(rawName(ed::renderMuxAudioLabel(true)));

    // A word the engine does not know is refused whole, and nothing is recorded.
    const std::size_t after = r.entries();
    CHECK_FALSE(r.patch("Render draw distance: far", ed::renderFieldPatch("limits", "unlimited", "far")).ok);
    CHECK_FALSE(r.patch("Render video backend: x", ed::renderFieldPatch("backend", "ffmpeg", 7)).ok);
    CHECK(r.entries() == after);

    r.undo();
    CHECK(r.engine.renderSettings().encoderThreads == was.encoderThreads);
    r.undo();
    CHECK(r.engine.renderSettings().muxAudio == was.muxAudio);
    r.undo();
    CHECK(r.engine.renderSettings().backend == was.backend);
    r.undo();
    CHECK(r.engine.renderSettings().limits == was.limits);
}

TEST_CASE("E-14 render: a stale value, a value the engine refuses and a show change nothing", "[ui][edit][render][live][adr2462]") {
    Rig r("render_refused");
    const std::size_t base = r.entries();
    // The read said h264; the project is no longer so: refused whole.
    const auto stale = r.patch("Render codec: hevc", ed::renderFieldPatch("codec", "prores4444", "hevc"));
    CHECK_FALSE(stale.ok);
    CHECK_FALSE(stale.say.empty());
    const auto bad = r.patch("Render quality: nonsense", ed::renderFieldPatch("quality", r.engine.renderSettings().quality, "high"));
    CHECK_FALSE(bad.ok);
    CHECK(r.entries() == base);
    const auto show = r.editor.patch(showGateOf(tool::document_patch), "Render codec: hevc", ed::renderFieldPatch("codec", "h264", "hevc"));
    CHECK_FALSE(show.ok);
    CHECK(show.say.find("Not during a show") != std::string::npos);
    CHECK(r.entries() == base);
    CHECK(r.engine.renderSettings().codec == "h264");
}

// ---- camera direction and spans -----------------------------------------------------------------------------------

TEST_CASE("E-14 direction: every row is a key the engine writes, and the engine's refusal comes first", "[ui][edit][direction][adr2462]") {
    const json defaults = ed::directionDefaults();
    for (const ed::DirectionRow& row : ed::directionRows()) {
        INFO(row.key);
        CHECK(defaults.contains(row.key));
        CHECK_FALSE(row.label.empty());
        CHECK_FALSE(rawName(row.label));
        if (row.kind == ed::DirectionKind::Choice) {
            CHECK(row.choices.size() == row.shown.size());
        }
    }
    CHECK(ed::directionRows().size() == defaults.size()); // no key the engine writes is left without a row
    CHECK(ed::directionRefusal(defaults, "minShot", 8.0).empty());
    CHECK_FALSE(ed::directionRefusal(defaults, "minShot", -1.0).empty());
    CHECK_FALSE(ed::directionRefusal(defaults, "maxShot", 1.0).empty());  // shorter than the shortest shot
    CHECK_FALSE(ed::directionRefusal(defaults, "dwell", 40).empty());
    CHECK_FALSE(ed::directionRefusal(defaults, "mode", "waltz").empty());
    CHECK(ed::directionLabel(ed::directionRows().front(), "song") == "Direction Shot mode: Song");
    CHECK(ed::clampSpanEnd(2.0, 1.0) > 2.0);
    CHECK(ed::clampSpanStart(5.0, 4.0) < 4.0);
}

TEST_CASE("E-14 direction: each row is one entry, reads back, undoes and is refused when stale", "[ui][edit][direction][adr2462]") {
    Rig r("direction");
    const std::size_t base = r.entries();
    json dir = ed::parseDirection(r.content());
    CHECK(dir == ed::directionDefaults()); // a project nobody directed shows the engine's defaults
    for (const ed::DirectionRow& row : ed::directionRows()) {
        if (row.key == "mode") {
            REQUIRE(r.patch(ed::directionLabel(row, "song"), ed::directionPatch(dir, "mode", "song")).ok);
        } else if (row.key == "maxShot") {
            REQUIRE(r.patch(ed::directionLabel(row, 20.0), ed::directionPatch(dir, "maxShot", 20.0)).ok);
        } else if (row.key == "dwell") {
            REQUIRE(r.patch(ed::directionLabel(row, 3), ed::directionPatch(dir, "dwell", 3)).ok);
        } else if (row.key == "autonomy") {
            REQUIRE(r.patch(ed::directionLabel(row, "locked"), ed::directionPatch(dir, "autonomy", "locked")).ok);
        }
        dir = ed::parseDirection(r.content());
    }
    CHECK(r.entries() == base + 4);
    CHECK(r.engine.autoDirector().mode == app::DirectorMode::Song);
    CHECK(r.engine.autoDirector().maxShotSeconds == 20.0);
    CHECK(r.engine.autoDirector().dwellShots == 3);
    CHECK(r.engine.autoDirector().autonomy == app::Autonomy::Locked);
    CHECK(r.edits.history().undoLabel() == "Direction Song freedom: Locked");

    // a stale read: the patch tests the old value and is refused whole
    json old = dir;
    old["maxShot"] = 11.0;
    const auto stale = r.patch("Direction Longest shot: 30", ed::directionPatch(old, "maxShot", 30.0));
    CHECK_FALSE(stale.ok);
    CHECK(r.engine.autoDirector().maxShotSeconds == 20.0);
    // a value the engine refuses leaves nothing in the history
    const std::size_t before = r.entries();
    CHECK_FALSE(r.patch("Direction Shortest shot: -2", ed::directionPatch(dir, "minShot", -2.0)).ok);
    CHECK(r.entries() == before);

    for (int i = 0; i < 4; ++i) {
        r.undo();
    }
    CHECK(r.engine.autoDirector() == app::AutoDirectorSettings{});
    CHECK(ed::parseDirection(r.content()) == ed::directionDefaults());
    CHECK_FALSE(r.content().contains("autoDirector")); // a save writes it only when it differs, so an untouched project stays byte-stable
}

TEST_CASE("E-14 spans: a span is added, edited and removed with one entry each, and each undoes", "[ui][edit][direction][adr2462]") {
    Rig r("spans");
    const std::size_t base = r.entries();
    REQUIRE(ed::parseSpans(r.content()).empty());
    REQUIRE(r.patch("Add a shot span at 2.00 s", ed::spanAddPatch(2.0, 4.0)).ok);
    auto spans = ed::parseSpans(r.content());
    REQUIRE(spans.size() == 1);
    CHECK(spans[0].start == 2.0);
    CHECK(spans[0].end == 6.0);
    const ed::SpanRow s = spans[0];
    REQUIRE(r.patch(ed::spanLabel(s, "ends at 9.00 s"), ed::spanFieldPatch(s, "end", ed::clampSpanEnd(s.start, 9.0))).ok);
    REQUIRE(r.patch(ed::spanLabel(s, "travels"), ed::spanFieldPatch(s, "travel", true)).ok);
    spans = ed::parseSpans(r.content());
    REQUIRE(spans.size() == 1);
    CHECK(spans[0].end == 9.0);
    CHECK(spans[0].travel);
    CHECK(r.engine.shotSpans().size() == 1);
    CHECK(r.entries() == base + 3);
    CHECK_FALSE(rawName(r.edits.history().undoLabel()));

    // the row is gone from where the read saw it: refused whole
    const ed::SpanRow stale{.index = 0, .start = 2.0, .end = 5.0};
    CHECK_FALSE(r.patch("stale", ed::spanRemovePatch(stale)).ok);
    CHECK(r.engine.shotSpans().size() == 1);
    REQUIRE(r.patch(ed::spanLabel(spans[0], "removed"), ed::spanRemovePatch(spans[0])).ok);
    CHECK(r.engine.shotSpans().empty());
    r.undo();
    CHECK(r.engine.shotSpans().size() == 1);
    r.undo();
    r.undo();
    r.undo();
    CHECK(r.engine.shotSpans().empty());
}

TEST_CASE("E-14 direction: during a show the direction and span writes are refused with the reason", "[ui][edit][direction][live][adr2462]") {
    Rig r("direction_show");
    const std::size_t base = r.entries();
    const auto out = r.editor.patch(showGateOf(tool::document_patch), "Direction Shot mode: Song", ed::directionPatch(ed::directionDefaults(), "mode", "song"));
    CHECK_FALSE(out.ok);
    CHECK(out.say.find("Not during a show") != std::string::npos);
    CHECK(r.entries() == base);
    CHECK(r.engine.autoDirector().mode == app::DirectorMode::ContinuousShot);
}

// ---- effects -------------------------------------------------------------------------------------------------------

TEST_CASE("E-14 effects: the owner an inspector selection has, and what each owner may take", "[ui][edit][effects][adr2462]") {
    CHECK_FALSE(ed::effectOwnerOf({}).has_value());
    CHECK(ed::effectOwnerOf({ed::OwnerKind::Environment, {}})->isWorld());
    CHECK(ed::effectOwnerOf({ed::OwnerKind::Node, "Fern"})->kind == world::EffectTarget::Entity);
    CHECK(ed::effectOwnerOf({ed::OwnerKind::Light, "Key Light"})->kind == world::EffectTarget::Light);
    CHECK(ed::effectOwnerOf({ed::OwnerKind::Camera, {}})->kind == world::EffectTarget::Camera);
    for (const world::EffectTarget t : {world::EffectTarget::World, world::EffectTarget::Entity, world::EffectTarget::Camera, world::EffectTarget::Light}) {
        CHECK_FALSE(world::effectKindsFor(t).empty()); // the Add menu is never empty for a thing that can be selected
    }
    CHECK(ed::ownerPhrase(world::EffectOwner::world()) == "the World");
    CHECK(ed::ownerPhrase(world::EffectOwner::light("Key")) == "light Key");
}

TEST_CASE("E-14 effects: add, reorder and remove are one entry each, undo, and a light has its own stack", "[ui][edit][effects][adr2462]") {
    Rig r("effects");
    const std::size_t base = r.entries();
    const auto parsed = [&] { return ed::parseEffects(r.content()); };
    const world::EffectOwner worldOwner = world::EffectOwner::world();
    const std::vector<world::EffectKind> worldKinds = world::effectKindsFor(world::EffectTarget::World);
    REQUIRE(worldKinds.size() >= 2);

    const ed::EffectPatch first = ed::addEffectPatch(parsed(), worldOwner, worldKinds[0]);
    REQUIRE(first.error.empty());
    REQUIRE(r.patch(first.label, first.ops).ok);
    const ed::EffectPatch second = ed::addEffectPatch(parsed(), worldOwner, worldKinds[1]);
    REQUIRE(r.patch(second.label, second.ops).ok);
    CHECK(r.engine.effects().size() == 2);
    CHECK(r.entries() == base + 2);
    auto stack = ed::stackOf(parsed(), worldOwner);
    REQUIRE(stack.size() == 2);
    CHECK(stack[0].id == first.id);
    CHECK(stack[1].id == second.id);
    CHECK_FALSE(stack[0].canMoveUp);
    CHECK(stack[0].canMoveDown);
    CHECK_FALSE(rawName(first.label));

    // the rows an effect draws are registered parameters the property row can read
    const auto added = parsed();
    for (const world::EffectInstance& e : added.list) {
        const std::vector<ed::EffectRow> rows = ed::effectRows(e);
        REQUIRE_FALSE(rows.empty());
        CHECK(rows.front().path == "fx/" + e.id + "/enabled");
        const us::CallHandle h = r.client->call(tool::parameter_get, json{{"paths", json::array({rows.front().path})}});
        r.settle(h);
        REQUIRE(h.result().success);
        CHECK(h.result().result.at("parameters").size() == 1);
    }

    // reorder: down moves the top one under the second; at the bottom it is refused with a reason
    REQUIRE(r.patch(ed::moveEffectPatch(parsed(), first.id, +1).label, ed::moveEffectPatch(parsed(), first.id, +1).ops).ok);
    stack = ed::stackOf(parsed(), worldOwner);
    CHECK(stack[0].id == second.id);
    CHECK(stack[1].id == first.id);
    CHECK_FALSE(ed::moveEffectPatch(parsed(), first.id, +1).error.empty());
    CHECK_FALSE(ed::moveEffectPatch(parsed(), "no-such-effect", -1).error.empty());
    CHECK(r.entries() == base + 3);

    // remove
    const ed::EffectPatch gone = ed::removeEffectPatch(parsed(), second.id);
    REQUIRE(r.patch(gone.label, gone.ops).ok);
    CHECK(r.engine.effects().size() == 1);
    CHECK(r.entries() == base + 4);
    CHECK(r.edits.history().undoLabel() == gone.label);

    // a stale block (another edit landed between the read and the write) is refused whole
    const ed::EffectsParsed old = parsed();
    const ed::EffectPatch another = ed::addEffectPatch(old, worldOwner, worldKinds[0]);
    REQUIRE(r.patch(another.label, another.ops).ok);
    CHECK_FALSE(r.patch(another.label, another.ops).ok);
    CHECK(r.engine.effects().size() == 2);

    // undo walks it all back
    r.undo();
    r.undo();
    CHECK(r.engine.effects().size() == 2); // the removal is undone
    r.undo();
    r.undo();
    r.undo();
    CHECK(r.engine.effects().empty());
    r.redo();
    CHECK(r.engine.effects().size() == 1);
}

TEST_CASE("E-14 effects: an effect added in Edit has the routes Advanced's Add gives it, in one undo entry", "[ui][edit][effects][adr2462]") {
    Rig r("effects_routes");
    const world::EffectOwner owner = world::EffectOwner::world();
    // Every World kind whose defaults carry audio routes, compared with the Effects panel's own add on a second engine.
    int withRoutes = 0;
    for (const world::EffectKind kind : world::effectKindsFor(world::EffectTarget::World)) {
        app::Engine other{app::EngineMode::Offline};
        REQUIRE(other.loadFile(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
        // an empty world on both sides: the same list, so the same id
        std::vector<world::EffectInstance> none;
        REQUIRE(other.setEffects(none).has_value());
        other.modulator().routes().clear();
        const auto id = ui::addEffectTo(other, nullptr, owner, kind);
        REQUIRE(id.has_value());
        std::vector<std::pair<std::string, std::string>> advanced;
        for (const params::ModRoute& m : other.modulator().routes()) {
            if (m.target.starts_with("fx/" + *id + "/")) {
                advanced.emplace_back(m.source, m.target);
            }
        }
        if (advanced.empty()) {
            continue;
        }
        ++withRoutes;
        const std::size_t before = r.entries();
        const std::size_t routesBefore = r.engine.modulator().routes().size();
        const ed::EffectPatch add = ed::addEffectPatch(ed::parseEffects(r.content()), owner, kind);
        REQUIRE(add.error.empty());
        REQUIRE(add.id == *id);
        REQUIRE(r.editor.patch(us::Gate::ok(), add.label, add.ops, {add.id}).ok); // what Edit's Add sends
        std::vector<std::pair<std::string, std::string>> edit;
        for (const params::ModRoute& m : r.engine.modulator().routes()) {
            if (m.target.starts_with("fx/" + add.id + "/")) {
                edit.emplace_back(m.source, m.target);
            }
        }
        INFO(add.label);
        CHECK(edit == advanced);
        CHECK(r.entries() == before + 1); // the effect and its routes are one entry
        r.undo();
        CHECK(r.engine.effects().empty());
        CHECK(r.engine.modulator().routes().size() == routesBefore); // no route left aimed at a parameter that is gone
        if (withRoutes >= 3) {
            break;
        }
    }
    CHECK(withRoutes >= 1);
}

namespace {
std::vector<std::string> routeList(app::Engine& e) {
    std::vector<std::string> out;
    for (const params::ModRoute& m : e.modulator().routes()) {
        out.push_back(m.source + " -> " + m.target);
    }
    return out;
}
} // namespace

TEST_CASE("E-14 effects: a patch that names no routes attaches none, and a remove undone and redone leaves the routes as they were", "[ui][edit][effects][adr2462]") {
    Rig r("effects_noroutes");
    const world::EffectOwner owner = world::EffectOwner::world();
    world::EffectKind kind = world::effectKindsFor(world::EffectTarget::World).front();
    for (const world::EffectKind k : world::effectKindsFor(world::EffectTarget::World)) {
        if (k == world::EffectKind::Aurora) {
            kind = k;
        }
    }
    const auto routes0 = routeList(r.engine);
    // no flag: the block is written and nothing else (the path a restore or an agent takes)
    const ed::EffectPatch plain = ed::addEffectPatch(ed::parseEffects(r.content()), owner, kind);
    REQUIRE(r.patch(plain.label, plain.ops).ok);
    CHECK(routeList(r.engine) == routes0);
    r.undo();
    // with Edit's flag the routes come, in the same entry
    const ed::EffectPatch add = ed::addEffectPatch(ed::parseEffects(r.content()), owner, kind);
    REQUIRE(r.editor.patch(us::Gate::ok(), add.label, add.ops, {add.id}).ok);
    const auto withRoutes = routeList(r.engine);
    CHECK(withRoutes.size() > routes0.size());
    // remove it, undo, redo: the route list is the same each way, with no duplicates
    const ed::EffectPatch gone = ed::removeEffectPatch(ed::parseEffects(r.content()), add.id);
    REQUIRE(r.patch(gone.label, gone.ops).ok);
    const auto afterRemove = routeList(r.engine);
    r.undo();
    CHECK(routeList(r.engine) == withRoutes);
    r.redo();
    CHECK(routeList(r.engine) == afterRemove);
    r.undo();
    CHECK(routeList(r.engine) == withRoutes);
}

TEST_CASE("E-14 effects: a light's own stack is separate from the World's", "[ui][edit][effects][adr2462]") {
    Rig r("effects_light");
    const world::EffectOwner key = world::EffectOwner::light("Key Light");
    const std::vector<world::EffectKind> kinds = world::effectKindsFor(world::EffectTarget::Light);
    REQUIRE_FALSE(kinds.empty());
    const ed::EffectPatch add = ed::addEffectPatch(ed::parseEffects(r.content()), key, kinds[0]);
    REQUIRE(add.error.empty());
    CHECK(add.label.find("light Key Light") != std::string::npos);
    REQUIRE(r.patch(add.label, add.ops).ok);
    const ed::EffectsParsed now = ed::parseEffects(r.content());
    CHECK(ed::stackOf(now, key).size() == 1);
    CHECK(ed::stackOf(now, world::EffectOwner::world()).empty());
    CHECK(ed::stackOf(now, world::EffectOwner::light("Fill Light")).empty());
    // the inspector names a light by its name; a light renamed to the same id still owns it
    CHECK(ed::stackOf(now, world::EffectOwner::light("Key_Light")).size() == 1);
    // an effect a light cannot take is not made
    for (const world::EffectKind k : world::effectKindsFor(world::EffectTarget::World)) {
        if (!world::effectAllowedOn(k, world::EffectTarget::Light)) {
            CHECK_FALSE(ed::addEffectPatch(now, key, k).error.empty());
            break;
        }
    }
}

TEST_CASE("E-14 effects: during a show an effect edit is refused with the reason", "[ui][edit][effects][live][adr2462]") {
    Rig r("effects_show");
    const ed::EffectPatch add = ed::addEffectPatch(ed::parseEffects(r.content()), world::EffectOwner::world(),
                                                   world::effectKindsFor(world::EffectTarget::World).front());
    const std::size_t base = r.entries();
    const auto out = r.editor.patch(showGateOf(tool::document_patch), add.label, add.ops);
    CHECK_FALSE(out.ok);
    CHECK(out.say.find("Not during a show") != std::string::npos);
    CHECK(r.entries() == base);
    CHECK(r.engine.effects().empty());
}

// ---- where a pointer lands --------------------------------------------------------------------------------------

TEST_CASE("E-14 landing: the pointer table's Edit and Render rules each land on a drawn row", "[ui][edit][handoff][adr2462]") {
    int checked = 0;
    for (const ed::PointerExample& ex : ed::pointerExamples()) {
        const ed::PointerContext ctx;
        const ed::EditorTarget target = ed::editorFor(ex.document, ex.pointer, ctx);
        INFO(ex.document << " " << ex.pointer << " -> " << ed::workspaceName(target.workspace) << " " << ed::sectionName(target.section));
        REQUIRE(target.known);
        if ((target.workspace == ed::Workspace::Inspect && target.section != ed::Section::Assets) ||
            target.workspace == ed::Workspace::Render) {
            const ed::Landing landing = ed::landingFor(target, ex.document, ex.pointer);
            CHECK(landing.drawn);
            ++checked;
        }
    }
    CHECK(checked >= 20);
}

TEST_CASE("E-14 landing: the three dead ends are closed, and a section with no row for a pointer is caught", "[ui][edit][handoff][adr2462]") {
    for (const char* pointer : {"/autoDirector", "/autoDirector/maxShot", "/cameraShotSpans", "/cameraShotSpans/0/end"}) {
        const ed::EditorTarget t = ed::editorFor("project", pointer);
        INFO(pointer);
        CHECK(t.workspace == ed::Workspace::Inspect);
        CHECK(t.section == ed::Section::Camera);
        CHECK(t.editsNow);
        CHECK(ed::landingFor(t, "project", pointer).drawn);
    }
    for (const char* doc : {"project", "scene"}) {
        const ed::EditorTarget t = ed::editorFor(doc, "/effects/0");
        CHECK(t.workspace == ed::Workspace::Inspect);
        CHECK(t.section == ed::Section::Effects);
        CHECK(ed::landingFor(t, doc, "/effects/0").drawn);
        CHECK(ed::planGoTo(t).kind == ed::GoToPlan::Kind::SelectEnvironment);
    }
    for (const char* pointer : {"/render/codec", "/render/quality", "/render/supersample", "/render/aovs", "/render/limits",
                                "/render/backend", "/render/muxAudio", "/render/encoderThreads"}) {
        const ed::EditorTarget t = ed::editorFor("project", pointer);
        CHECK(t.workspace == ed::Workspace::Render);
        CHECK(t.editsNow);
        CHECK(ed::landingFor(t, "project", pointer).drawn);
    }
    // The class of bug: a pointer sent to a section that draws no row for it is reported, not drawn.
    ed::EditorTarget wrong = ed::editorFor("project", "/autoDirector");
    wrong.section = ed::Section::Audio;
    CHECK_FALSE(ed::landingFor(wrong, "project", "/autoDirector").drawn);
    CHECK_FALSE(ed::landingFor(ed::editorFor("project", "/nothing/here"), "project", "/nothing/here").drawn);
}

TEST_CASE("E-14 effects: an effect a scene file declares is in Edit's list, and an edit reaches the scene's own list", "[ui][edit][effects][adr2462]") {
    Rig r("effects_scene");
    // A scene document that declares a World effect itself (a project that names no effects of its own).
    const fs::path dir = r.root / "scenefx";
    fs::create_directories(dir);
    {
        std::ofstream(dir / "scene.json") << R"({"format":"avgen-scene","version":1,"name":"fx","nodes":[],"lights":[],
          "effects":[{"id":"s-cone","type":"tornado","name":"Scene cone","owner":{"kind":"world"},"enabled":true,"order":0,"activation":"always","parameters":{}}]})";
        std::ofstream(dir / "project.json") << R"({"format":"avgen-project","version":4,"app":{"name":"x"},
          "assets":{"scene":{"kind":"composition","path":"scene.json"}}})";
    }
    REQUIRE(r.engine.loadProject(dir / "project.json").has_value());
    INFO("composition " << (r.engine.composition() ? r.engine.composition()->effects().size() : 99) << " engine " << r.engine.effects().size());
    const ed::EffectsParsed parsed = ed::parseEffects(r.content());
    REQUIRE(ed::stackOf(parsed, world::EffectOwner::world()).size() == 1);
    CHECK(ed::stackOf(parsed, world::EffectOwner::world()).front().id == "s-cone");
    // An edit of it goes to the one engine list, which is the composition's own, so a save writes it to the scene.
    const ed::EffectPatch rm = ed::removeEffectPatch(parsed, "s-cone");
    REQUIRE(rm.error.empty());
    REQUIRE(r.patch(rm.label, rm.ops).ok);
    REQUIRE(r.engine.composition() != nullptr);
    CHECK(r.engine.composition()->effects().empty());
}
