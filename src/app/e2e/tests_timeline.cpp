// Studio E2E: the Advanced layout's timeline groups (ADR-2900, ADR-2901). Tracks are grouped, renamed, dragged into and
// between groups, folded and scrolled with the mouse and keyboard, on the fixture project given a cast of plain actors
// (no asset: an actor drives a node the scene does not have, which the strip draws all the same). The verdicts read the
// project document (`document.get`), not the picture.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "assets/image.hpp"
#include "seq/timeline_organise.hpp"
#include "ui/sequence_panel.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <sstream>

namespace avgen::app::e2e {

namespace {

using nlohmann::json;
constexpr const char* kSequence = "Sequence";

std::string actorId(int i) { return fmt::format("e2e_actor_{:03d}", i); }

json actorsJson(int n) {
    json actors = json::array();
    for (int i = 0; i < n; ++i) {
        actors.push_back(json{{"id", actorId(i)},
                              {"keys", json::array({json{{"time", 0.0}, {"position", {i * 1.0, 0.0, 0.0}}},
                                                    json{{"time", 8.0}, {"position", {i * 1.0, 0.0, 4.0}}}})},
                              {"clips", json::array({json{{"time", 1.0}, {"clip", "Walk"}}, json{{"time", 5.0}, {"clip", "Run"}}})}});
    }
    return actors;
}

json member(const char* kind, const std::string& id) { return json{{kind, id}}; }

json content(Driver& d) {
    std::string err;
    const json got = d.callTool("document.get", {{"document", "project"}}, &err);
    return got.is_object() ? got.value("content", json::object()) : json::object();
}

json groupsNow(Driver& d) { return content(d).value("timelineGroups", json::object()); }

std::vector<std::string> actorIdsNow(Driver& d) {
    std::vector<std::string> ids;
    const json c = content(d);
    if (c.contains("sequence") && c["sequence"].is_object()) {
        for (const json& a : c["sequence"].value("actors", json::array())) {
            ids.push_back(a.value("id", ""));
        }
    }
    return ids;
}

// The project's cast and groups, set as a script would (arranging the test, not under test).
StepResult arrangeCast(Driver& d, const json& cast, json groups) {
    const json c = content(d);
    json patch = json::array();
    if (c.contains("sequence") && c["sequence"].is_object()) {
        patch.push_back({{"op", "add"}, {"path", "/sequence/actors"}, {"value", cast}});
    } else {
        patch.push_back({{"op", "add"}, {"path", "/sequence"}, {"value", json{{"actors", cast}}}});
    }
    if (groups.is_null()) {
        groups = json{{"version", 1}, {"root", json::array()}, {"groups", json::object()}};
    }
    patch.push_back({{"op", "add"}, {"path", "/timelineGroups"}, {"value", groups}});
    std::string err;
    (void)d.callTool("document.patch", {{"document", "project"}, {"patch", patch}}, &err);
    if (!err.empty()) {
        return StepResult::fail("could not arrange the cast: " + err);
    }
    return StepResult::done(fmt::format("{} actor(s)", cast.size()));
}

StepResult arrange(Driver& d, int actors, json groups) { return arrangeCast(d, actorsJson(actors), std::move(groups)); }

ui::SequencePanel* panel(Driver& d) { return d.sequencePanel(); }

const ui::SequencePanel::RowRect* rowOf(Driver& d, const std::string& id) {
    ui::SequencePanel* p = panel(d);
    if (p == nullptr) {
        return nullptr;
    }
    for (const auto& r : p->rowRects()) {
        if (r.id == id) {
            return &r;
        }
    }
    return nullptr;
}

std::string rowsSeen(Driver& d) {
    std::string out;
    if (ui::SequencePanel* p = panel(d)) {
        for (const auto& r : p->rowRects()) {
            out += fmt::format("{}{}{}@{} ", out.empty() ? "" : "", r.group ? "g:" : "", r.label, r.depth);
            if (out.size() > 300) {
                break;
            }
        }
    }
    return out;
}

// A point on a row's header: `fx` of the way across (left of the visibility dot), `fy` of the way down.
StepResult atRow(Driver& d, const std::string& id, float fx, float fy, const std::function<StepResult(float, float)>& act,
                 const char* var) {
    if (d.phase() == 0) {
        const auto* r = rowOf(d, id);
        if (r == nullptr) {
            return StepResult::fail(fmt::format("no row for {} in view (rows: {})", id, rowsSeen(d)));
        }
        d.setNum(std::string(var) + "x", r->x + std::min(r->width - 24.0f, r->width * fx));
        d.setNum(std::string(var) + "y", r->y + r->height * fy);
    }
    return act(static_cast<float>(d.num(std::string(var) + "x")), static_cast<float>(d.num(std::string(var) + "y")));
}

StepResult clickRow(Driver& d, const std::string& id, int button = 0) {
    return atRow(d, id, 0.55f, 0.5f, [&d, button](float x, float y) { return d.clickAt(x, y, button); }, "_c");
}

StepResult doubleClickRow(Driver& d, const std::string& id) {
    return atRow(d, id, 0.55f, 0.5f, [&d](float x, float y) { return d.clickAt(x, y, 0, 2); }, "_c");
}

StepResult cmdClickRow(Driver& d, const std::string& id) {
    return atRow(d, id, 0.55f, 0.5f, [&d](float x, float y) { return d.cmdClickAt(x, y); }, "_c");
}

// A group's fold arrow.
StepResult clickArrow(Driver& d, const std::string& id) {
    if (d.phase() == 0) {
        const auto* r = rowOf(d, id);
        if (r == nullptr || !r->group) {
            return StepResult::fail(fmt::format("no group row {} in view (rows: {})", id, rowsSeen(d)));
        }
        d.setNum("_ax", r->arrowX);
        d.setNum("_ay", r->y + r->height * 0.5f);
    }
    return d.clickAt(static_cast<float>(d.num("_ax")), static_cast<float>(d.num("_ay")));
}

// Press on one row's header and let go over another, `fy` of the way down it (a group header's middle is "inside").
StepResult dragRow(Driver& d, const std::string& from, const std::string& to, float fy) {
    if (d.phase() == 0) {
        const auto* a = rowOf(d, from);
        const auto* b = rowOf(d, to);
        if (a == nullptr || b == nullptr) {
            return StepResult::fail(fmt::format("no row for {} or {} in view (rows: {})", from, to, rowsSeen(d)));
        }
        d.setNum("_dx0", a->x + a->width * 0.55f);
        d.setNum("_dy0", a->y + a->height * 0.5f);
        d.setNum("_dx1", b->x + b->width * 0.55f);
        // The gap under a row belongs to it, so `fy` runs over the row's pitch (its height and the gap).
        d.setNum("_dy1", b->y + (b->height + 3.0f) * fy);
    }
    return d.drag(static_cast<float>(d.num("_dx0")), static_cast<float>(d.num("_dy0")), static_cast<float>(d.num("_dx1")),
                  static_cast<float>(d.num("_dy1")), 12);
}

// The Sequence panel opens in a short bottom dock; the tests make it taller (and put it back afterwards).
constexpr float kTaller = 330.0f;
// Room for seven track rows at once, under the fixed lanes: a drag from a group's child to a track two groups below it.
constexpr float kTallerForSevenRows = 400.0f;

bool rowsDrawn(Driver& d) { return panel(d) != nullptr && !panel(d)->rowRects().empty(); }

// The folded Parameters and Routes sections under the groups (ADR-3050): one row each while the project has ungrouped
// parameter tracks or routes. The fixture has routes of its own.
std::size_t sectionRows(Driver& d) {
    const auto& items = panel(d)->timelineItems();
    return (items.paramKeys.empty() ? 0U : 1U) + (items.routeKeys.empty() ? 0U : 1U);
}

std::optional<std::string> sameCast(Driver& d, int n) {
    const auto ids = actorIdsNow(d);
    if (static_cast<int>(ids.size()) != n) {
        return fmt::format("the sequence has {} actor(s), not {}: grouping must never add or remove a track", ids.size(), n);
    }
    for (int i = 0; i < n; ++i) {
        if (ids[static_cast<std::size_t>(i)] != actorId(i)) {
            return fmt::format("actor {} is {}: grouping must never reorder the sequence", i, ids[static_cast<std::size_t>(i)]);
        }
    }
    return std::nullopt;
}

// The children of a group, as "kind:id" strings.
std::vector<std::string> childrenOf(const json& groups, const std::string& group) {
    std::vector<std::string> out;
    const json list = group.empty() ? groups.value("root", json::array())
                                    : groups.value("groups", json::object()).value(group, json::object()).value("children", json::array());
    for (const json& m : list) {
        for (const auto& [k, v] : m.items()) {
            out.push_back(k + ":" + v.get<std::string>());
        }
    }
    return out;
}

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) {
        s += (s.empty() ? "" : ", ") + x;
    }
    return "[" + s + "]";
}

// The one group named `name`, or "".
std::string groupNamed(const json& groups, const std::string& name) {
    for (const auto& [id, g] : groups.value("groups", json::object()).items()) {
        if (g.value("name", "") == name) {
            return id;
        }
    }
    return {};
}

StepResult restore(Driver& d) { return arrange(d, 0, json()); }

// ---- a folded group's overview lane (ADR-2970) ------------------------------------------------------------------------
//
// Busy holds actors 0 to 2: actor 0 plays a clip from 8 s to 22 s, actor 1 from 15 s to 22 s, and actor 2 moves through
// keys from 33 s to 44 s. Actors 3 and 4 are outside it and play from the start to the end, so a lane that counted them
// would be lit everywhere. Busy's lane: one track 8-15 s, two 15-22 s, one 33-44 s, nothing else.
constexpr const char* kBusy = "b0000001";

json overviewCast() {
    const auto clip = [](double t, const char* name) { return json{{"time", t}, {"clip", name}}; };
    const auto key = [](double t, double x) { return json{{"time", t}, {"position", {x, 0.0, 0.0}}}; };
    json cast = json::array();
    cast.push_back({{"id", actorId(0)}, {"clips", json::array({clip(8.0, "Walk"), clip(22.0, "")})}});
    cast.push_back({{"id", actorId(1)}, {"clips", json::array({clip(15.0, "Run"), clip(22.0, "")})}});
    cast.push_back({{"id", actorId(2)}, {"keys", json::array({key(33.0, 0.0), key(44.0, 6.0)})}});
    cast.push_back({{"id", actorId(3)}, {"clips", json::array({clip(0.0, "Dance")})}});
    // Its keys make the piece a minute long (the fixture has no length of its own the strip goes by).
    cast.push_back({{"id", actorId(4)}, {"clips", json::array({clip(0.0, "Dance")})},
                    {"keys", json::array({key(0.0, 0.0), key(60.0, 6.0)})}});
    return cast;
}

json overviewGroups() {
    return json{{"version", 1},
                {"root", json::array({member("group", kBusy), member("actor", actorId(3)), member("actor", actorId(4))})},
                {"groups", {{kBusy, {{"name", "Busy"},
                                     {"children", json::array({member("actor", actorId(0)), member("actor", actorId(1)),
                                                               member("actor", actorId(2))})}}}}}};
}

// Where a moment is on a row's time axis (window points), or nothing when it is not in view.
std::optional<float> xOf(Driver& d, const std::string& row, double seconds) {
    const auto* r = rowOf(d, row);
    const auto& strip = panel(d)->stripRect();
    if (r == nullptr || strip.spanSeconds <= 0.0 || seconds < strip.viewSeconds ||
        seconds > strip.viewSeconds + strip.spanSeconds) {
        return std::nullopt;
    }
    return r->axisX + static_cast<float>((seconds - strip.viewSeconds) / strip.spanSeconds) * r->axisWidth;
}

// The moment under a point of a row's time axis.
double timeAt(Driver& d, const std::string& row, float x) {
    const auto* r = rowOf(d, row);
    const auto& strip = panel(d)->stripRect();
    return strip.viewSeconds + static_cast<double>((x - r->axisX) / r->axisWidth) * strip.spanSeconds;
}

// A point on Busy's folded row at `seconds`, `fy` of the way down; remembered in phase 0 so a gesture's later frames aim
// at the same place.
StepResult atBusy(Driver& d, double seconds, float fy, const std::function<StepResult(float, float)>& act) {
    if (d.phase() == 0) {
        const auto x = xOf(d, kBusy, seconds);
        const auto* r = rowOf(d, kBusy);
        if (!x || r == nullptr) {
            return StepResult::fail(fmt::format("{:.0f} s is not on Busy's row in view (rows: {}; view {:.1f} s + {:.1f} s)",
                                                seconds, rowsSeen(d), panel(d)->stripRect().viewSeconds,
                                                panel(d)->stripRect().spanSeconds));
        }
        d.setNum("_bx", *x);
        d.setNum("_by", r->y + r->height * fy);
    }
    return act(static_cast<float>(d.num("_bx")), static_cast<float>(d.num("_by")));
}

// Wheels the track rows, as a person would, until every row in `ids` is wholly inside the track viewport. A row that
// is not drawn at all is looked for from the top down. A gesture on a row lower down scrolls to it first rather than
// pressing outside the viewport.
StepResult showRows(Driver& d, const std::vector<std::string>& ids) {
    ui::SequencePanel* p = panel(d);
    if (p == nullptr) {
        return StepResult::running("the Sequence panel");
    }
    if (d.phase() != 0) { // a wheel gesture in flight
        if (!d.scroll(0.0f, 0.0f, 0.0f).finished()) {
            return StepResult::running("scrolling the rows");
        }
        d.setPhase(0);
        return StepResult::running("scrolled");
    }
    const auto& area = p->trackArea();
    bool missing = false;
    bool above = false;
    bool below = false;
    for (const std::string& id : ids) {
        const auto* r = rowOf(d, id);
        if (r == nullptr) {
            missing = true;
        } else if (r->y < area.y - 0.5f) {
            above = true;
        } else if (r->y + r->height > area.y + area.height + 0.5f) {
            below = true;
        }
    }
    if (!missing && !above && !below) {
        d.vars.erase("_rowsFromTop");
        return StepResult::done();
    }
    if (above && below) {
        return StepResult::fail(fmt::format("rows {} do not fit in the track viewport together", joined(ids)));
    }
    float notches = above ? 1.0f : -1.0f;
    if (missing) {
        if (d.vars.count("_rowsFromTop") == 0) {
            d.vars["_rowsFromTop"] = "1";
            notches = 40.0f;
        } else if (area.scroll >= area.maxScroll) {
            return StepResult::fail(fmt::format("no row for {} anywhere in the track rows (rows: {})", joined(ids), rowsSeen(d)));
        }
    }
    const auto& strip = p->stripRect();
    return d.scroll(strip.x + strip.width * 0.5f, area.y + area.height * 0.5f, notches, 1);
}

bool tooltipShown() {
    for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
        if (w->WasActive && !w->Hidden && (w->Flags & ImGuiWindowFlags_Tooltip) != 0) {
            return true;
        }
    }
    return false;
}

// Arranges the cast, opens Advanced > Sequence and folds Busy with its arrow (every overview test starts here).
T& foldedBusy(T& t) {
    return t.step("project", needProject, 20.0)
        .step("a group of three among five actors", [](Driver& d) { return arrangeCast(d, overviewCast(), overviewGroups()); })
        .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
        .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
        .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
        .waitFor("rows", rowsDrawn, "the track rows", 5.0)
        .step("Busy in view", [](Driver& d) { return showRows(d, {kBusy}); })
        .step("fold Busy", [](Driver& d) { return clickArrow(d, kBusy); })
        .waitFor("folded", [](Driver& d) {
            const auto* r = rowOf(d, kBusy);
            return r != nullptr && r->collapsed;
        }, "Busy folded", 3.0)
        .check("the first 55 seconds are in view", [](Driver& d) -> std::optional<std::string> {
            if (!xOf(d, kBusy, 0.5) || !xOf(d, kBusy, 55.0)) {
                return fmt::format("the strip shows {:.1f} s from {:.1f} s; the test needs 0-55 s",
                                   panel(d)->stripRect().spanSeconds, panel(d)->stripRect().viewSeconds);
            }
            return std::nullopt;
        });
}

// The colour of a capture around a point (window points): the median of a 5x3 pixel box, so a one-pixel line drawn
// across the lane (a beat, a marker) does not decide it.
std::optional<std::array<int, 3>> colourAt(const scene::TextureData& img, float scale, float x, float y) {
    std::vector<std::array<int, 3>> box;
    const int cx = static_cast<int>(x * scale);
    const int cy = static_cast<int>(y * scale);
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            const int px = cx + dx;
            const int py = cy + dy;
            if (px < 0 || py < 0 || px >= static_cast<int>(img.width) || py >= static_cast<int>(img.height)) {
                return std::nullopt;
            }
            const std::size_t i = (static_cast<std::size_t>(py) * img.width + static_cast<std::size_t>(px)) * 4;
            box.push_back({img.data[i], img.data[i + 1], img.data[i + 2]});
        }
    }
    std::sort(box.begin(), box.end(), [](const auto& a, const auto& b) { return a[0] + a[1] + a[2] < b[0] + b[1] + b[2]; });
    return box[box.size() / 2];
}

int distance(const std::array<int, 3>& a, const std::array<int, 3>& b) {
    return std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]);
}

} // namespace

// ---- agents arrange the timeline (ADR-2971..2973) ---------------------------------------------------------------------
//
// The fake Claude plays the turns `tests/data/studio/e2e.ai-script.json` keys to each message's text (`onMessage`), so
// these tests leave the shared script's cursor alone.
constexpr const char* kThread = "###create.thread"; // Create's conversation, and the composer under it

std::string fakeLog(Driver& d) {
    std::ifstream in(d.outDir() / "fake-claude.jsonl");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

T& sendToClaude(T& t, const std::string& message) {
    return t.step("Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
        .type("the message", byId(kThread, "##message"), message)
        .click("Send", exactly(kThread, "Send"));
}

std::optional<std::string> organisedLast(Driver& d) {
    const auto labels = d.historyLabels();
    if (labels.empty() || labels.back() != seq::kOrganisedLabel) {
        return fmt::format("the newest history entry is '{}', not '{}'", labels.empty() ? "" : labels.back(),
                           seq::kOrganisedLabel);
    }
    if (d.newestAuthor() != "Claude") {
        return "the organising entry is by '" + d.newestAuthor() + "', not Claude";
    }
    return std::nullopt;
}

// ---- parameter tracks and routes (ADR-3050) ------------------------------------------------------------------------
constexpr const char* kLead = "p0000001";
constexpr const char* kExposure = "camera/exposure/compensation";
// One of the fixture's own routes, and the one Claude makes in the organising test.
constexpr const char* kLevelRoute = "response.level>procedural/mLevelFill/transform/scale#1";
constexpr const char* kBassRoute = "response.bass>camera/exposure/compensation";

// The Parameters and Routes sections folded again, as every other test expects them.
StepResult foldSections(Driver& d) {
    if (ui::SequencePanel* p = panel(d); p != nullptr && d.engine() != nullptr) {
        p->clearTrackFilter();
        app::Engine::TimelineView view = d.engine()->timelineView();
        view.open.clear();
        d.engine()->setTimelineView(std::move(view));
    }
    return StepResult::done();
}

// ---- finding tracks (ADR-3000) -----------------------------------------------------------------------------------------

// The actor and group rows as "id" or "g:id", top to bottom, every one the panel holds (not only those scrolled into
// view). The fixture's own routes sit in their folded section after them (ADR-3050), which these tests leave out.
std::string rowList(Driver& d) {
    std::string out;
    if (ui::SequencePanel* p = panel(d)) {
        for (const auto& r : p->rowRects()) {
            if (r.kind != "actor" && r.kind != "group") {
                continue;
            }
            out += (out.empty() ? "" : " ") + std::string(r.group ? "g:" : "") + r.id;
        }
    }
    return out;
}

// Busy folded, the cast of the overview tests, Advanced > Sequence open (as `foldedBusy` without its scroll checks).
T& findSetup(T& t) {
    return t.step("project", needProject, 20.0)
        .step("a group of three among five actors", [](Driver& d) { return arrangeCast(d, overviewCast(), overviewGroups()); })
        .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
        .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
        .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
        .waitFor("rows", rowsDrawn, "the track rows", 5.0)
        .step("Busy in view", [](Driver& d) { return showRows(d, {kBusy}); })
        .step("fold Busy", [](Driver& d) { return clickArrow(d, kBusy); })
        .waitFor("folded", [](Driver& d) { return rowList(d) == fmt::format("g:{} {} {}", kBusy, actorId(3), actorId(4)); },
                 "Busy folded", 3.0);
}

T& findCleanup(T& t) {
    return t.cleanup("clear the search", [](Driver& d) {
                if (panel(d) != nullptr) {
                    panel(d)->clearTrackFilter();
                }
                return StepResult::done();
            })
        .cleanup("unfold Busy", [](Driver& d) {
            (void)d.callTool("timeline.fold", {{"groups", {kBusy}}, {"folded", false}});
            return StepResult::done();
        })
        .cleanup("put the cast back", restore)
        .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
}

void addTimelineTests(std::vector<TestDef>& out) {
    out.push_back(
        T("timeline.group-selected-tracks", "timeline", "Pick two tracks, group them from the menu, name the group, undo, redo")
            .screen("Advanced > Sequence")
            .component("track headers, Cmd+click, header menu, group name field, Edit > Undo/Redo")
            .expect("a click and a Cmd+click pick two headers; Group selected tracks makes one group holding both, at the "
                    "first one's place, and its name field takes \"Crowd\"; Cmd+Z takes back the name, then the group; "
                    "Cmd+Shift+Z puts both back; the sequence's actors are never touched")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("forty actors", [](Driver& d) { return arrange(d, 40, json()); })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("click actor 1", [](Driver& d) { return clickRow(d, actorId(1)); })
            .step("Cmd+click actor 3", [](Driver& d) { return cmdClickRow(d, actorId(3)); })
            .step("right-click actor 3", [](Driver& d) { return clickRow(d, actorId(3), 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "the header menu", 3.0)
            .click("Group selected tracks", in("##Popup_", "Group selected tracks"))
            .waitFor("the name field", [](Driver& d) { return panel(d) != nullptr && !panel(d)->renamingGroup().empty(); },
                     "the new group's name field", 3.0)
            .frames("focus", 3)
            .step("type the name", [](Driver& d) { return d.typeText("Crowd"); })
            .key("Enter", "Enter")
            .waitFor("named", [](Driver& d) { return !groupNamed(groupsNow(d), "Crowd").empty(); }, "a group named Crowd", 5.0)
            .check("the group holds the two picked tracks, where the first was",
                   [](Driver& d) -> std::optional<std::string> {
                       const json g = groupsNow(d);
                       const std::string id = groupNamed(g, "Crowd");
                       const auto kids = childrenOf(g, id);
                       if (kids != std::vector<std::string>{"actor:" + actorId(1), "actor:" + actorId(3)}) {
                           return "Crowd holds " + joined(kids);
                       }
                       const auto top = childrenOf(g, "");
                       if (top.size() < 2 || top[1] != "group:" + id) {
                           return "the top level reads " + joined(top) + "; Crowd belongs where actor 1 was";
                       }
                       const auto* r = rowOf(d, id);
                       const auto* a = rowOf(d, actorId(1));
                       if (r == nullptr || !r->group || a == nullptr || a->depth != 1 || a->y <= r->y) {
                           return "the rows do not show actor 1 inside Crowd: " + rowsSeen(d);
                       }
                       return std::nullopt;
                   })
            .check("the cast is untouched", [](Driver& d) { return sameCast(d, 40); })
            .key("Cmd+Z (the name)", "Cmd+Z")
            .waitFor("unnamed", [](Driver& d) { return groupNamed(groupsNow(d), "Crowd").empty() && !groupsNow(d).value("groups", json::object()).empty(); },
                     "Undo to take back the name and keep the group", 5.0)
            .key("Cmd+Z (the group)", "Cmd+Z")
            .waitFor("no group", [](Driver& d) { return groupsNow(d).value("groups", json::object()).empty(); },
                     "Undo to take the group away", 5.0)
            .check("the tracks are back at the top level", [](Driver& d) -> std::optional<std::string> {
                const auto* a = rowOf(d, actorId(1));
                if (a == nullptr || a->depth != 0) {
                    return "actor 1 is not a top-level row after Undo: " + rowsSeen(d);
                }
                return std::nullopt;
            })
            .key("Cmd+Shift+Z (the group)", "Cmd+Shift+Z")
            .key("Cmd+Shift+Z (the name)", "Cmd+Shift+Z")
            .waitFor("redone", [](Driver& d) { return !groupNamed(groupsNow(d), "Crowd").empty(); }, "Redo to bring Crowd back", 5.0)
            .check("the cast is still untouched", [](Driver& d) { return sameCast(d, 40); })
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); })
            .take());

    out.push_back(
        T("timeline.drag-into-and-between-groups", "timeline", "Drag tracks and groups into groups, out of them, and refused into themselves")
            .screen("Advanced > Sequence")
            .component("track header drag")
            .expect("a track dropped on a group's header goes inside it; a group dropped on another nests in it; a group "
                    "dropped on its own child is refused and nothing changes; a track dropped between top-level rows "
                    "leaves its group; Cmd+Z puts the last move back")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("thirty actors in two groups",
                  [](Driver& d) {
                      return arrange(d, 30,
                                     json{{"version", 1},
                                          {"root", json::array({member("group", "d0000001"), member("group", "d0000002")})},
                                          {"groups", {{"d0000001", {{"name", "Lead"}, {"children", json::array({member("actor", actorId(0)), member("actor", actorId(1))})}}},
                                                      {"d0000002", {{"name", "Band"}, {"children", json::array()}}}}}});
                  })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTallerForSevenRows); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("actor 5 and Band in view", [](Driver& d) { return showRows(d, {actorId(5), "d0000002"}); })
            .step("drag actor 5 onto Band", [](Driver& d) { return dragRow(d, actorId(5), "d0000002", 0.5f); })
            .waitFor("in Band", [](Driver& d) { return childrenOf(groupsNow(d), "d0000002") == std::vector<std::string>{"actor:" + actorId(5)}; },
                     "actor 5 inside Band", 5.0)
            .step("Band and Lead in view", [](Driver& d) { return showRows(d, {"d0000002", "d0000001"}); })
            .step("drag Band onto Lead", [](Driver& d) { return dragRow(d, "d0000002", "d0000001", 0.5f); })
            .waitFor("nested", [](Driver& d) {
                const auto kids = childrenOf(groupsNow(d), "d0000001");
                return !kids.empty() && kids.back() == "group:d0000002";
            }, "Band nested inside Lead", 5.0)
            .check("rows show the nesting", [](Driver& d) -> std::optional<std::string> {
                const auto* band = rowOf(d, "d0000002");
                const auto* five = rowOf(d, actorId(5));
                if (band == nullptr || band->depth != 1 || five == nullptr || five->depth != 2) {
                    return "the rows do not show Lead > Band > actor 5: " + rowsSeen(d);
                }
                return std::nullopt;
            })
            .step("remember", [](Driver& d) {
                d.vars["groups"] = groupsNow(d).dump();
                return StepResult::done();
            })
            .step("Lead and actor 5 in view", [](Driver& d) { return showRows(d, {"d0000001", actorId(5)}); })
            .step("drag Lead onto its own child", [](Driver& d) { return dragRow(d, "d0000001", actorId(5), 0.3f); })
            .frames("settle", 6)
            .check("refused: nothing changed", [](Driver& d) -> std::optional<std::string> {
                if (groupsNow(d).dump() != d.vars["groups"]) {
                    return "dropping a group inside itself changed the groups: " + groupsNow(d).dump();
                }
                return std::nullopt;
            })
            .step("actors 0 and 3 in view", [](Driver& d) { return showRows(d, {actorId(0), actorId(3)}); })
            .step("drag actor 0 out, under actor 3", [](Driver& d) { return dragRow(d, actorId(0), actorId(3), 0.8f); })
            .waitFor("out of Lead", [](Driver& d) {
                const auto kids = childrenOf(groupsNow(d), "d0000001");
                return std::find(kids.begin(), kids.end(), "actor:" + actorId(0)) == kids.end();
            }, "actor 0 out of Lead", 5.0)
            .check("at the top level, after actor 3", [](Driver& d) -> std::optional<std::string> {
                const auto top = childrenOf(groupsNow(d), "");
                const auto three = std::find(top.begin(), top.end(), "actor:" + actorId(3));
                if (three == top.end() || three + 1 == top.end() || *(three + 1) != "actor:" + actorId(0)) {
                    return "the top level reads " + joined(top);
                }
                return std::nullopt;
            })
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("back in Lead", [](Driver& d) { return groupsNow(d).dump() == d.vars["groups"]; },
                     "Undo to put actor 0 back in Lead", 5.0)
            .check("the cast is untouched", [](Driver& d) { return sameCast(d, 30); })
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTallerForSevenRows); })
            .take());

    out.push_back(
        T("timeline.contacts-lane", "timeline", "The Contacts lane finds the contacts and goes to the one that is clicked")
            .screen("Advanced > Sequence")
            .component("Contacts lane, its Find button, a contact mark")
            .expect("the button reads the piece and then rests in the same place; clicking a mark puts the playhead on that "
                    "contact's own second")
            .step("project", needProject, 20.0)
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .waitFor("the lane", [](Driver& d) { return panel(d)->contactsArea().find; }, "the Contacts lane with its button live", 5.0)
            .step("press Find", [](Driver& d) {
                const auto& lane = panel(d)->contactsArea();
                d.setNum("laneY", lane.y);
                return d.clickAt(lane.findX, lane.y + 0.5f * lane.height);
            })
            .waitFor("read", [](Driver& d) { return panel(d)->contactsArea().current; }, "the contacts to be found", 60.0)
            .check("the button rests where it was", [](Driver& d) -> std::optional<std::string> {
                const auto& lane = panel(d)->contactsArea();
                if (lane.find || lane.findX < 0.0f || lane.y != static_cast<float>(d.num("laneY"))) {
                    return fmt::format("the button is {} at {}, the lane at {} (was {})", lane.find ? "live" : "resting", lane.findX,
                                       lane.y, d.num("laneY"));
                }
                return std::nullopt;
            })
            .capture("timeline-contacts-lane")
            .check("no error logged", noErrorsLogged)
            .take());

    out.push_back(
        T("timeline.rows-scroll-under-fixed-lanes", "timeline", "Three hundred tracks scroll under a fixed ruler; a group folds and unfolds")
            .screen("Advanced > Sequence")
            .component("track viewport, mouse wheel, group fold arrow")
            .expect("only the rows in view are drawn; the wheel over the rows scrolls them and the ruler and fixed lanes "
                    "stay put; the fold arrow hides a group's rows and shows them again, and folding is not an edit")
            .step("project", needProject, 20.0)
            .step("three hundred actors, two nested groups",
                  [](Driver& d) {
                      json outer = json::array();
                      json inner = json::array();
                      for (int i = 0; i < 10; ++i) {
                          outer.push_back(member("actor", actorId(i)));
                          inner.push_back(member("actor", actorId(10 + i)));
                      }
                      outer.push_back(member("group", "f0000002"));
                      return arrange(d, 300,
                                     json{{"version", 1},
                                          {"root", json::array({member("group", "f0000001")})},
                                          {"groups", {{"f0000001", {{"name", "All"}, {"children", outer}}},
                                                      {"f0000002", {{"name", "Inner"}, {"children", inner}}}}}});
                  })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .check("only the rows in view are drawn", [](Driver& d) -> std::optional<std::string> {
                const auto& area = panel(d)->trackArea();
                if (area.rows != 302 + sectionRows(d) || area.maxScroll <= 0.0f) {
                    return fmt::format("{} rows, {} points of scroll: 302 rows that do not fit were expected", area.rows,
                                       area.maxScroll);
                }
                if (panel(d)->rowRects().size() > 80) {
                    return fmt::format("{} rows drawn of 302", panel(d)->rowRects().size());
                }
                return std::nullopt;
            })
            .capture("timeline-300-tracks-nested")
            .step("remember", [](Driver& d) {
                d.setNum("stripY", panel(d)->stripRect().y);
                d.setNum("shotsTop", panel(d)->stripRect().shotsTop);
                d.vars["first"] = panel(d)->rowRects().front().id;
                return StepResult::done();
            })
            .step("wheel down over the rows", [](Driver& d) {
                const auto& area = panel(d)->trackArea();
                const auto& strip = panel(d)->stripRect();
                return d.scroll(strip.x + strip.width * 0.5f, area.y + area.height * 0.5f, -6.0f);
            })
            .waitFor("scrolled", [](Driver& d) { return panel(d)->trackArea().scroll > 0.0f; }, "the rows to scroll", 3.0)
            .check("the ruler and fixed lanes stayed put", [](Driver& d) -> std::optional<std::string> {
                const auto& strip = panel(d)->stripRect();
                if (strip.y != static_cast<float>(d.num("stripY")) || strip.shotsTop != static_cast<float>(d.num("shotsTop"))) {
                    return fmt::format("the strip moved: top {} -> {}, shots {} -> {}", d.num("stripY"), strip.y,
                                       d.num("shotsTop"), strip.shotsTop);
                }
                if (panel(d)->rowRects().front().id == d.vars["first"]) {
                    return "the first row in view is still " + d.vars["first"];
                }
                return std::nullopt;
            })
            .step("wheel back up", [](Driver& d) {
                const auto& area = panel(d)->trackArea();
                const auto& strip = panel(d)->stripRect();
                return d.scroll(strip.x + strip.width * 0.5f, area.y + area.height * 0.5f, 40.0f);
            })
            .waitFor("at the top", [](Driver& d) { return panel(d)->trackArea().scroll == 0.0f; }, "the rows back at the top", 3.0)
            .step("remember the groups", [](Driver& d) {
                d.vars["groups"] = groupsNow(d).dump();
                return StepResult::done();
            })
            .step("fold All", [](Driver& d) { return clickArrow(d, "f0000001"); })
            .waitFor("folded", [](Driver& d) { return panel(d)->trackArea().rows == 302 + sectionRows(d) - 21; }, "All's 21 rows to fold away", 3.0)
            .check("folding is a view, not an edit", [](Driver& d) -> std::optional<std::string> {
                if (groupsNow(d).dump() != d.vars["groups"]) {
                    return std::string("folding changed the project's groups");
                }
                const auto* r = rowOf(d, "f0000001");
                if (r == nullptr || !r->collapsed) {
                    return "All is not drawn folded: " + rowsSeen(d);
                }
                return std::nullopt;
            })
            .step("unfold All", [](Driver& d) { return clickArrow(d, "f0000001"); })
            .waitFor("unfolded", [](Driver& d) { return panel(d)->trackArea().rows == 302 + sectionRows(d); }, "All's rows back", 3.0)
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); })
            .take());

    out.push_back(
        T("timeline.delete-group-keeps-tracks", "timeline", "Deleting a group keeps its tracks, where the group was")
            .screen("Advanced > Sequence")
            .component("group header double-click rename, group header menu, Delete group")
            .expect("a double-click on a group's header names it in place; Delete group removes the group and nothing "
                    "else: its tracks and its nested group take its place; Cmd+Z brings it back")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("twelve actors, a group with a nested group",
                  [](Driver& d) {
                      return arrange(d, 12,
                                     json{{"version", 1},
                                          {"root", json::array({member("actor", actorId(11)), member("group", "a0000001")})},
                                          {"groups", {{"a0000001", {{"name", "Lead"}, {"children", json::array({member("actor", actorId(0)), member("group", "a0000002"), member("actor", actorId(1))})}}},
                                                      {"a0000002", {{"name", "Inner"}, {"children", json::array({member("actor", actorId(2))})}}}}}});
                  })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("double-click Inner", [](Driver& d) {
                return doubleClickRow(d, "a0000002");
            })
            .waitFor("the name field", [](Driver& d) { return panel(d) != nullptr && panel(d)->renamingGroup() == "a0000002"; },
                     "Inner's name field", 3.0)
            .frames("focus", 3)
            .step("type the name", [](Driver& d) { return d.typeText("Core"); })
            .key("Enter", "Enter")
            .waitFor("renamed", [](Driver& d) { return groupNamed(groupsNow(d), "Core") == "a0000002"; }, "Inner renamed Core", 5.0)
            .step("remember", [](Driver& d) {
                d.vars["groups"] = groupsNow(d).dump();
                return StepResult::done();
            })
            .step("right-click Lead", [](Driver& d) { return clickRow(d, "a0000001", 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "the group menu", 3.0)
            .click("Delete group", in("##Popup_", "Delete group"))
            .waitFor("deleted", [](Driver& d) { return groupNamed(groupsNow(d), "Lead").empty(); }, "Lead gone", 5.0)
            .check("its children took its place", [](Driver& d) -> std::optional<std::string> {
                const auto top = childrenOf(groupsNow(d), "");
                const std::vector<std::string> want{"actor:" + actorId(11), "actor:" + actorId(0), "group:a0000002",
                                                    "actor:" + actorId(1)};
                if (top != want) {
                    return "the top level reads " + joined(top);
                }
                return std::nullopt;
            })
            .check("no track was removed", [](Driver& d) { return sameCast(d, 12); })
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("back", [](Driver& d) { return groupsNow(d).dump() == d.vars["groups"]; }, "Undo to bring Lead back", 5.0)
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); })
            .take());

    out.push_back(
        T("timeline.groups-saved-with-project", "timeline", "A group made in the timeline is in the project file after Save")
            .screen("Advanced > Sequence")
            .component("header menu New group, group name field, File > Save")
            .expect("New group on a track's header makes an empty group there; after renaming it and Cmd+S the project "
                    "file's timelineGroups block holds it")
            .step("project", needProject, 20.0)
            .step("five actors", [](Driver& d) { return arrange(d, 5, json()); })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("right-click actor 2", [](Driver& d) { return clickRow(d, actorId(2), 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "the header menu", 3.0)
            .click("New group", exactly("##Popup_", "New group"))
            .waitFor("the name field", [](Driver& d) { return panel(d) != nullptr && !panel(d)->renamingGroup().empty(); },
                     "the new group's name field", 3.0)
            .frames("focus", 3)
            .step("type the name", [](Driver& d) { return d.typeText("Saved Group"); })
            .key("Enter", "Enter")
            .waitFor("named", [](Driver& d) { return !groupNamed(groupsNow(d), "Saved Group").empty(); }, "the group named", 5.0)
            .key("Cmd+S", "Cmd+S")
            .waitFor("saved", [](Driver& d) { return !d.store().session.dirty(); }, "the save", 10.0)
            .check("the file holds the group", [](Driver& d) -> std::optional<std::string> {
                std::ifstream in(d.projectFile());
                json file;
                try {
                    file = json::parse(in);
                } catch (const std::exception& e) {
                    return std::string("the project file does not read: ") + e.what();
                }
                if (!file.contains("timelineGroups") || groupNamed(file["timelineGroups"], "Saved Group").empty()) {
                    return "the saved file has no group named Saved Group: " + file.value("timelineGroups", json()).dump();
                }
                const std::string id = groupNamed(file["timelineGroups"], "Saved Group");
                const auto top = childrenOf(file["timelineGroups"], "");
                if (top.size() < 3 || top[2] != "group:" + id) {
                    return "the group is not where actor 2 was: " + joined(top);
                }
                return std::nullopt;
            })
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); })
            .cleanup("save it", [](Driver& d) { return d.key("Cmd+S"); })
            .take());

    {
        T t("timeline.folded-group-shows-activity", "timeline", "A folded group's row shows where its tracks are active");
        t.screen("Advanced > Sequence")
            .component("group fold arrow, folded group row");
        t.expect("folding Busy turns its row into an overview: the capture is lit where its actors have clips or keys "
                 "(8-22 s, 33-44 s) and is the row's own colour where they have none, though two actors outside the "
                 "group play the whole time; a frame that changes nothing builds no overview");
        foldedBusy(t)
            .step("remember the builds", [](Driver& d) {
                d.setNum("builds", static_cast<double>(panel(d)->activity().builds()));
                return StepResult::done();
            })
            .frames("idle frames", 12)
            .check("no rebuild on an unchanged frame", [](Driver& d) -> std::optional<std::string> {
                const auto now = panel(d)->activity().builds();
                if (now == 0 || static_cast<double>(now) != d.num("builds")) {
                    return fmt::format("the overview was built {} time(s) before twelve idle frames and {} after", d.num("builds"), now);
                }
                return std::nullopt;
            })
            .step("point away from the strip", [](Driver& d) { return d.moveTo(d.windowWidth() * 0.5f, 40.0f); })
            .frames("settle", 4)
            .capture("timeline-overview-lane")
            .frames("written", 6)
            .check("lit where Busy's tracks are active, not elsewhere", [](Driver& d) -> std::optional<std::string> {
                const auto img = assets::loadImage(d.outDir() / "captures" / "timeline-overview-lane.png", false);
                const auto* r = rowOf(d, kBusy);
                if (!img || img->width == 0 || r == nullptr) {
                    return std::string("the capture does not read, or Busy's row is gone");
                }
                const float scale = static_cast<float>(img->width) / std::max(d.windowWidth(), 1.0f);
                const float y = r->y + r->height - 3.0f; // inside even the shortest bar
                const auto sample = [&](double seconds) -> std::optional<std::array<int, 3>> {
                    const auto x = xOf(d, kBusy, seconds);
                    return x ? colourAt(*img, scale, *x, y) : std::nullopt;
                };
                std::vector<std::array<int, 3>> gaps;
                for (const double t : {4.0, 27.0, 50.0}) {
                    const auto c = sample(t);
                    if (!c) {
                        return fmt::format("{:.0f} s is not on the capture", t);
                    }
                    gaps.push_back(*c);
                }
                for (const auto& g : gaps) {
                    if (distance(g, gaps.front()) > 24) {
                        return fmt::format("the row is not one colour where Busy has no activity: ({},{},{}) at 4 s, "
                                           "({},{},{}) elsewhere", gaps[0][0], gaps[0][1], gaps[0][2], g[0], g[1], g[2]);
                    }
                }
                for (const double t : {11.0, 18.0, 38.0}) {
                    const auto c = sample(t);
                    if (!c || distance(*c, gaps.front()) < 60) {
                        return fmt::format("nothing drawn at {:.0f} s, where Busy's tracks are active: ({},{},{}) against "
                                           "({},{},{}) in a gap", t, c ? (*c)[0] : -1, c ? (*c)[1] : -1, c ? (*c)[2] : -1,
                                           gaps[0][0], gaps[0][1], gaps[0][2]);
                    }
                }
                return std::nullopt;
            })
            .check("folding is not an edit", [](Driver& d) -> std::optional<std::string> {
                return groupsNow(d) == overviewGroups() ? std::nullopt
                                                        : std::optional<std::string>("folding changed the groups");
            })
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("unfold Busy", [](Driver& d) { return clickArrow(d, kBusy); })
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }

    {
        T t("timeline.folded-group-hover-count", "timeline", "Hovering a folded group's row shows how many of its tracks are active");
        t.screen("Advanced > Sequence")
            .component("folded group row, tooltip");
        t.expect("over Busy's row at 18 s a tooltip says two of its three tracks are active, at 11 s one; over a "
                 "moment with nothing (27 s) there is no count");
        foldedBusy(t)
            .step("point at 18 s", [](Driver& d) { return atBusy(d, 18.0, 0.5f, [&d](float x, float y) { return d.moveTo(x, y); }); })
            .waitFor("two", [](Driver& d) { return panel(d)->activityShown() == "2 of 3 tracks active" && tooltipShown(); },
                     "a tooltip saying 2 of 3 tracks active", 3.0)
            .step("point at 11 s", [](Driver& d) { return atBusy(d, 11.0, 0.5f, [&d](float x, float y) { return d.moveTo(x, y); }); })
            .waitFor("one", [](Driver& d) { return panel(d)->activityShown() == "1 of 3 tracks active" && tooltipShown(); },
                     "a tooltip saying 1 of 3 tracks active", 3.0)
            .step("point at 27 s", [](Driver& d) { return atBusy(d, 27.0, 0.5f, [&d](float x, float y) { return d.moveTo(x, y); }); })
            .frames("settle", 4)
            .check("no count over a gap", [](Driver& d) -> std::optional<std::string> {
                if (!panel(d)->activityShown().empty() || tooltipShown()) {
                    return "a count is shown over a moment with no activity: \"" + panel(d)->activityShown() + "\"";
                }
                return std::nullopt;
            })
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("unfold Busy", [](Driver& d) { return clickArrow(d, kBusy); })
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }

    {
        T t("timeline.folded-group-click-opens-and-seeks", "timeline", "A click on a folded group's activity opens it there");
        t.screen("Advanced > Sequence")
            .component("folded group row");
        t.expect("a click on Busy's row where nothing is active leaves it folded and the playhead where it was; a click "
                 "on its activity at 38 s unfolds it and moves the playhead to the moment clicked");
        foldedBusy(t)
            .step("remember the playhead", [](Driver& d) {
                d.setNum("pos", d.transportNow().position);
                return StepResult::done();
            })
            .step("click a gap (27 s)", [](Driver& d) { return atBusy(d, 27.0, 0.5f, [&d](float x, float y) { return d.clickAt(x, y); }); })
            .frames("settle", 6)
            .check("still folded, the playhead unmoved", [](Driver& d) -> std::optional<std::string> {
                const auto* r = rowOf(d, kBusy);
                if (r == nullptr || !r->collapsed) {
                    return "a click where nothing is active unfolded Busy: " + rowsSeen(d);
                }
                if (std::abs(d.transportNow().position - d.num("pos")) > 0.05) {
                    return fmt::format("a click where nothing is active moved the playhead from {:.2f} s to {:.2f} s",
                                       d.num("pos"), d.transportNow().position);
                }
                return std::nullopt;
            })
            .step("click the activity at 38 s", [](Driver& d) {
                return atBusy(d, 38.0, 0.5f, [&d](float x, float y) {
                    // The moment under the press. Read once: unfolding can bring in the rows' scrollbar, which
                    // narrows the time axis under the same point.
                    if (d.phase() == 0) {
                        d.setNum("want", timeAt(d, kBusy, x));
                    }
                    return d.clickAt(x, y);
                });
            })
            .waitFor("unfolded", [](Driver& d) {
                const auto* r = rowOf(d, kBusy);
                return r != nullptr && !r->collapsed;
            }, "Busy unfolded", 3.0)
            .step("seeked", [](Driver& d) {
                const double at = d.transportNow().position;
                if (std::abs(at - d.num("want")) < 0.25) {
                    return StepResult::done();
                }
                return StepResult::running(fmt::format("the playhead at the moment clicked ({:.3f} s), not {:.3f} s",
                                                       d.num("want"), at));
            }, 3.0)
            .check("Busy's tracks are drawn under it", [](Driver& d) -> std::optional<std::string> {
                const auto* a = rowOf(d, actorId(2));
                if (a == nullptr || a->depth != 1) {
                    return "actor 2 is not drawn inside Busy: " + rowsSeen(d);
                }
                return std::nullopt;
            })
            .check("opening is not an edit", [](Driver& d) -> std::optional<std::string> {
                return groupsNow(d) == overviewGroups() ? std::nullopt
                                                        : std::optional<std::string>("opening changed the groups");
            })
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }

    // An agent groups tracks with timeline.create_group; the Sequence panel draws the group with its tracks inside.
    {
        T t("timeline.agent-groups-tracks", "timeline", "Claude groups two tracks; the Sequence panel shows the group");
        t.screen("Create, then Advanced > Sequence")
            .component("timeline.create_group, the track rows")
            .expect("asked to group the dancers, Claude's timeline.create_group makes \"Dancers\" holding actors 3 and 4, "
                    "marked as the agent's; Advanced > Sequence draws a Dancers group row with both tracks inside it; the "
                    "request is one history entry by Claude, named for the iteration")
            .tag("real-input")
            .tag("ai")
            .step("project", needProject, 20.0)
            .step("five actors, no groups", [](Driver& d) { return arrangeCast(d, overviewCast(), json()); });
        sendToClaude(t, "Group the dancers on the timeline")
            .waitFor("Dancers exists", [](Driver& d) { return !groupNamed(groupsNow(d), "Dancers").empty(); },
                     "Claude's group", 30.0)
            .check("it holds the two dancers and is the agent's", [](Driver& d) -> std::optional<std::string> {
                const json g = groupsNow(d);
                const json& dancers = g["groups"][groupNamed(g, "Dancers")];
                if (dancers.value("children", json::array()) != json::array({member("actor", actorId(3)), member("actor", actorId(4))})) {
                    return "Dancers holds " + dancers.dump();
                }
                if (dancers.value("arrangedBy", "") != "agent") {
                    return std::string("Dancers is not marked as the agent's");
                }
                return std::nullopt;
            })
            // Create names the iteration's entry only once the request's task has finished (nameIterationEdits, a
            // frame after), later than the group appearing: wait for that, or the check reads the unrenamed label.
            .waitFor("the request's entry is named", [](Driver& d) {
                const auto labels = d.historyLabels();
                return !labels.empty() && labels.back().find("Group the dancers") != std::string::npos;
            }, "the iteration's history entry", 30.0)
            .check("one history entry, Claude's, named for the request", [](Driver& d) -> std::optional<std::string> {
                // The request changed nothing but the groups, so its organising is its only entry, which Create names
                // for the iteration (a request that also adds tracks gets two: see agent-organises-new-tracks).
                const auto labels = d.historyLabels();
                if (labels.empty() || labels.back().find("Group the dancers") == std::string::npos) {
                    return "the newest history entry is '" + (labels.empty() ? std::string() : labels.back()) + "'";
                }
                if (labels.size() >= 2 && labels[labels.size() - 2] == seq::kOrganisedLabel) {
                    return std::string("a second organising entry under it");
                }
                return d.newestAuthor() == "Claude" ? std::nullopt
                                                    : std::optional<std::string>("the entry is by '" + d.newestAuthor() + "'");
            })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("Dancers and its tracks in view", [](Driver& d) {
                return showRows(d, {groupNamed(groupsNow(d), "Dancers"), actorId(3), actorId(4)});
            })
            .check("the panel shows Dancers with its tracks inside", [](Driver& d) -> std::optional<std::string> {
                const std::string id = groupNamed(groupsNow(d), "Dancers");
                const auto* g = rowOf(d, id);
                if (g == nullptr || !g->group || g->label.find("Dancers") == std::string::npos || g->depth != 0) {
                    return "no Dancers group row at the top level: " + rowsSeen(d);
                }
                for (int i : {3, 4}) {
                    const auto* a = rowOf(d, actorId(i));
                    if (a == nullptr || a->depth != 1) {
                        return fmt::format("actor {} is not drawn inside Dancers: {}", i, rowsSeen(d));
                    }
                }
                return std::nullopt;
            })
            .capture("timeline-agent-grouped")
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }

    // An agent adds tracks and does not group them: the request still ends with them grouped, as its own undo entry.
    {
        T t("timeline.agent-organises-new-tracks", "timeline",
            "Claude adds three tracks without grouping them; they end up grouped, and Cmd+Z takes back only that");
        t.screen("Create, then Advanced > Sequence")
            .component("the assistant's edit history sink, Edit > Undo")
            .expect("Claude's request adds drummer_01..03 with document.patch and nothing else; when it finishes they are "
                    "in a \"Drummer\" group, the history's newest entry is Claude's \"Organised the timeline\" above the "
                    "request's own; one Cmd+Z removes the group and keeps the three tracks")
            .tag("real-input")
            .tag("ai")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("five actors, no groups", [](Driver& d) { return arrangeCast(d, overviewCast(), json()); });
        sendToClaude(t, "Add three drummers to the sequence")
            .waitFor("Drummer exists", [](Driver& d) { return !groupNamed(groupsNow(d), "Drummer").empty(); },
                     "the new tracks grouped", 30.0)
            .check("the three drummers are in it", [](Driver& d) -> std::optional<std::string> {
                const json g = groupsNow(d);
                const json kids = g["groups"][groupNamed(g, "Drummer")].value("children", json::array());
                const json want = json::array({member("actor", "drummer_01"), member("actor", "drummer_02"), member("actor", "drummer_03")});
                return kids == want ? std::nullopt : std::optional<std::string>("Drummer holds " + kids.dump());
            })
            .check("the organising is its own entry, above the request's", [](Driver& d) -> std::optional<std::string> {
                if (auto bad = organisedLast(d)) {
                    return bad;
                }
                const auto labels = d.historyLabels();
                if (labels.size() < 2 || labels[labels.size() - 2] == seq::kOrganisedLabel) {
                    return std::string("no request entry under the organising one");
                }
                return std::nullopt;
            })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("the group is gone", [](Driver& d) { return groupNamed(groupsNow(d), "Drummer").empty(); },
                     "one undo to take back the organising", 5.0)
            .check("the drummers stay", [](Driver& d) -> std::optional<std::string> {
                const auto ids = actorIdsNow(d);
                return ids.size() == 8 ? std::nullopt
                                       : std::optional<std::string>(fmt::format("{} actors after the undo, not 8", ids.size()));
            })
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore);
        out.push_back(t.take());
    }

    // The owner's group is left exactly as the owner arranged it, even when the agent tries to change it.
    {
        T t("timeline.agent-leaves-owner-group", "timeline", "Claude organises around the owner's group and never changes it");
        t.screen("Create")
            .component("timeline.move, timeline.organise, the arrangement guard")
            .expect("with the person's Busy group holding actors 0-2, Claude tries to move actor 0 out (refused), adds two "
                    "lamps and organises: the lamps get a Lamp group, and Busy keeps its name, place and members and stays "
                    "the person's")
            .tag("real-input")
            .tag("ai")
            .step("project", needProject, 20.0)
            .step("the person's Busy group", [](Driver& d) { return arrangeCast(d, overviewCast(), overviewGroups()); });
        sendToClaude(t, "Tidy the timeline and add two lamps")
            .waitFor("Lamp exists", [](Driver& d) { return !groupNamed(groupsNow(d), "Lamp").empty(); }, "the lamps grouped",
                     30.0)
            .check("Busy is exactly as it was", [](Driver& d) -> std::optional<std::string> {
                const json g = groupsNow(d);
                const json busy = g["groups"].value(kBusy, json::object());
                const json was = overviewGroups()["groups"][kBusy];
                if (busy != was) {
                    return "Busy is now " + busy.dump();
                }
                if (g.value("root", json::array()).empty() || g["root"][0] != member("group", kBusy)) {
                    return "Busy is no longer first: " + g["root"].dump();
                }
                return std::nullopt;
            })
            .check("the move out of Busy was refused", [](Driver& d) -> std::optional<std::string> {
                std::istringstream lines(fakeLog(d));
                std::string line;
                while (std::getline(lines, line)) {
                    const json r = json::parse(line, nullptr, false);
                    if (!r.is_discarded() && r.value("event", "") == "tool_result" && r.value("name", "") == "timeline.move") {
                        return r.value("isError", false) ? std::nullopt
                                                         : std::optional<std::string>("timeline.move out of Busy succeeded");
                    }
                }
                return std::string("the fake Claude log has no timeline.move result");
            })
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore);
        out.push_back(t.take());
    }

    // ---- finding tracks (ADR-3000) -------------------------------------------------------------------------------------
    {
        T t("timeline.find-track-by-id", "timeline", "Type a track's id: only it and the groups above it remain; Clear puts the rows back");
        t.screen("Advanced > Sequence").component("Find field, Clear").tag("real-input");
        findSetup(t)
            .type("the id", byId(kSequence, "##find-tracks"), actorId(1))
            .waitFor("only actor 1 and Busy", [](Driver& d) { return rowList(d) == fmt::format("g:{} {}", kBusy, actorId(1)); },
                     "the search to leave one track", 5.0)
            .check("Busy is shown open while the search holds", [](Driver& d) -> std::optional<std::string> {
                const auto* r = rowOf(d, kBusy);
                return r != nullptr && !r->collapsed ? std::nullopt : std::optional<std::string>("Busy is drawn folded");
            })
            .click("Clear", exactly(kSequence, "Clear"))
            .waitFor("the rows are back", [](Driver& d) { return rowList(d) == fmt::format("g:{} {} {}", kBusy, actorId(3), actorId(4)); },
                     "the rows as they were, Busy folded", 5.0)
            .check("searching changed nothing in the project", [](Driver& d) -> std::optional<std::string> {
                if (groupsNow(d) != overviewGroups()) {
                    return std::string("the groups changed");
                }
                const json g = d.callTool("timeline.list_groups");
                const json groups = g.value("groups", json::array());
                if (groups.empty() || groups[0].value("folded", false) != true) {
                    return std::string("Busy is no longer folded: ") + g.dump();
                }
                return std::nullopt;
            })
            .check("no error logged", noErrorsLogged);
        findCleanup(t);
        out.push_back(t.take());
    }
    {
        T t("timeline.find-track-by-clip", "timeline", "Type a clip name: the tracks that play it remain");
        t.screen("Advanced > Sequence").component("Find field").tag("real-input");
        findSetup(t)
            .type("a clip name", byId(kSequence, "##find-tracks"), "Run")
            .waitFor("actor 1 plays Run", [](Driver& d) { return rowList(d) == fmt::format("g:{} {}", kBusy, actorId(1)); },
                     "only the track with a Run clip", 5.0)
            .type("another", byId(kSequence, "##find-tracks"), "dance")
            .waitFor("actors 3 and 4 dance", [](Driver& d) { return rowList(d) == fmt::format("{} {}", actorId(3), actorId(4)); },
                     "only the dancers, case ignored", 5.0)
            .check("no error logged", noErrorsLogged);
        findCleanup(t);
        out.push_back(t.take());
    }
    {
        T t("timeline.find-active-while-playing", "timeline",
            "Active now keeps the tracks active at the playhead, and follows it while the piece plays");
        t.screen("Advanced > Sequence").component("Active now toggle, Space").tag("real-input");
        findSetup(t)
            .step("the playhead at 9 s", [](Driver& d) {
                std::string err;
                (void)d.callTool("sequencer.set_playhead", {{"seconds", 9.0}}, &err);
                return err.empty() ? StepResult::done() : StepResult::fail(err);
            })
            .click("Active now", exactly(kSequence, "Active now"))
            .waitFor("at 9 s: actors 0, 3 and 4", [](Driver& d) {
                return rowList(d) == fmt::format("g:{} {} {} {}", kBusy, actorId(0), actorId(3), actorId(4));
            }, "actor 0 walking, 3 and 4 dancing; actor 1 not yet running", 5.0)
            .key("play", "Space")
            .waitFor("playing past 15 s, actor 1 joins", [](Driver& d) {
                return d.transportNow().playing && d.transportNow().position > 15.2 &&
                       rowList(d).find(actorId(1)) != std::string::npos;
            }, "actor 1's Run to bring it back while it plays", 15.0)
            .key("pause", "Space")
            .click("Clear", exactly(kSequence, "Clear"))
            .waitFor("the rows are back", [](Driver& d) { return rowList(d) == fmt::format("g:{} {} {}", kBusy, actorId(3), actorId(4)); },
                     "the rows as they were", 5.0)
            .check("no error logged", noErrorsLogged);
        findCleanup(t);
        out.push_back(t.take());
    }

    // ---- density, colour, locks and navigation (ADR-3010..3013) ---------------------------------------------------------
    {
        T t("timeline.density-shows-more-rows", "timeline",
            "Compact fits more tracks in the same panel and Expanded fewer; a track can have its own height");
        t.screen("Advanced > Sequence")
            .component("Height menu, track header menu > Track height")
            .expect("in a panel of fixed height, Compact draws more track rows than Normal and Expanded fewer, each row "
                    "22, 32 or 48 points high; the project saves the choice and nothing is an undo entry; a track set to "
                    "Expanded from its menu is 48 points high in a Compact timeline; an idle frame rebuilds no row layout")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("forty actors", [](Driver& d) { return arrange(d, 40, json()); })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .check("Normal: rows 32 points high", [](Driver& d) -> std::optional<std::string> {
                const auto* r = rowOf(d, actorId(1));
                if (r == nullptr || std::fabs(r->height - 32.0f) > 0.6f) {
                    return fmt::format("actor 1's row is {} points high", r != nullptr ? r->height : -1.0f);
                }
                d.setNum("normalRows", static_cast<double>(panel(d)->rowRects().size()));
                d.setNum("entries", static_cast<double>(d.historyLabels().size()));
                return std::nullopt;
            })
            .step("idle frames", [](Driver& d) {
                d.setNum("builds", static_cast<double>(panel(d)->rowOffsetBuilds()));
                return StepResult::done();
            })
            .frames("idle", 6)
            .check("an unchanged frame rebuilds no row layout", [](Driver& d) -> std::optional<std::string> {
                const auto now = static_cast<double>(panel(d)->rowOffsetBuilds());
                return now == d.num("builds") ? std::nullopt
                                              : std::optional<std::string>(fmt::format("{} rebuilds in 6 idle frames",
                                                                                       now - d.num("builds")));
            })
            .click("the Height menu", byId(kSequence, "##track-height"))
            .click("Compact", in("##Combo_", "Compact"))
            .waitFor("more rows", [](Driver& d) {
                const auto* r = rowOf(d, actorId(1));
                return r != nullptr && std::fabs(r->height - 22.0f) < 0.6f &&
                       static_cast<double>(panel(d)->rowRects().size()) > d.num("normalRows");
            }, "Compact rows, more of them in view", 5.0)
            .click("the Height menu", byId(kSequence, "##track-height"))
            .click("Expanded", in("##Combo_", "Expanded"))
            .waitFor("fewer rows", [](Driver& d) {
                const auto* r = rowOf(d, actorId(1));
                return r != nullptr && std::fabs(r->height - 48.0f) < 0.6f &&
                       static_cast<double>(panel(d)->rowRects().size()) < d.num("normalRows");
            }, "Expanded rows, fewer of them in view", 5.0)
            .click("the Height menu", byId(kSequence, "##track-height"))
            .click("Compact", in("##Combo_", "Compact"))
            .step("right-click actor 2", [](Driver& d) { return clickRow(d, actorId(2), 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "the header menu", 3.0)
            .click("Track height", in("##Popup_", "Track height"))
            .click("Expanded", in("##Menu_", "Expanded"))
            .waitFor("actor 2 expanded", [](Driver& d) {
                const auto* r2 = rowOf(d, actorId(2));
                const auto* r1 = rowOf(d, actorId(1));
                return r2 != nullptr && r1 != nullptr && std::fabs(r2->height - 48.0f) < 0.6f &&
                       std::fabs(r1->height - 22.0f) < 0.6f;
            }, "actor 2 48 points high among Compact rows", 5.0)
            .check("saved with the project, and no undo entry", [](Driver& d) -> std::optional<std::string> {
                const json c = content(d);
                const json tl = c.value("editor", json::object()).value("timeline", json::object());
                if (tl.value("density", "") != "compact" ||
                    tl.value("trackDensity", json::object()).value(actorId(2), "") != "expanded") {
                    return "the project's editor.timeline reads " + tl.dump();
                }
                if (static_cast<double>(d.historyLabels().size()) != d.num("entries")) {
                    return std::string("changing the height made an undo entry");
                }
                return std::nullopt;
            })
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("Normal again", [](Driver& d) {
                if (panel(d) != nullptr) {
                    // The project's own choices go: the Studio setting decides again.
                    panel(d)->setTrackDensity(*d.engine(), actorId(2), std::nullopt);
                    app::Engine::TimelineView v = d.engine()->timelineView();
                    v.density.clear();
                    d.engine()->setTimelineView(v);
                }
                return StepResult::done();
            })
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }
    {
        T t("timeline.group-colour-and-lock", "timeline",
            "Colour a group from its menu: its tracks wear it; lock it: its tracks cannot be dragged out or removed");
        t.screen("Advanced > Sequence")
            .component("group header menu > Colour, Lock; track header drag; track header menu")
            .expect("Colour > Teal colours Busy, and the capture shows teal beside Busy's header and beside its tracks' "
                    "names; Lock locks it: dragging actor 0 out leaves the groups as they were and Remove actor is "
                    "offered disabled; Cmd+Z unlocks, Cmd+Z takes the colour off")
            .tag("real-input")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("a group of three among five actors", [](Driver& d) { return arrangeCast(d, overviewCast(), overviewGroups()); })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("right-click Busy", [](Driver& d) { return clickRow(d, kBusy, 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "Busy's menu", 3.0)
            .click("Colour", in("##Popup_", "Colour"))
            .click("Teal", in("##Menu_", "Teal"))
            .waitFor("teal", [](Driver& d) {
                return groupsNow(d)["groups"][kBusy].value("color", "") == seq::groupColorText(seq::kGroupPalette[5]);
            }, "Busy coloured teal", 5.0)
            .step("point away from the strip", [](Driver& d) { return d.moveTo(d.windowWidth() * 0.5f, 40.0f); })
            .frames("settle", 4)
            .capture("timeline-group-colour")
            .frames("written", 6)
            .check("teal beside Busy and beside its tracks, not beside actor 3", [](Driver& d) -> std::optional<std::string> {
                const auto img = assets::loadImage(d.outDir() / "captures" / "timeline-group-colour.png", false);
                const auto* g = rowOf(d, kBusy);
                const auto* a0 = rowOf(d, actorId(0));
                const auto* a3 = rowOf(d, actorId(3));
                if (!img || img->width == 0 || g == nullptr || a0 == nullptr || a3 == nullptr) {
                    return std::string("the capture does not read, or a row is gone");
                }
                const float scale = static_cast<float>(img->width) / std::max(d.windowWidth(), 1.0f);
                const std::array<int, 3> teal{0x6f, 0xa8, 0xa8};
                // Busy's bar is the header's first three points; a track's sits 6 points left of its name.
                const auto bar = colourAt(*img, scale, g->x + 1.5f, g->y + g->height * 0.5f);
                // Where the panel draws a track's name (9 points in, 12 more per level, 8 more inside a group).
                const auto nameX = [&](const ui::SequencePanel::RowRect& r) {
                    return r.x + 9.0f + 12.0f * static_cast<float>(r.depth) + (r.depth > 0 ? 8.0f : 0.0f);
                };
                const auto track = colourAt(*img, scale, nameX(*a0) - 6.5f, a0->y + a0->height * 0.5f);
                const auto plain = colourAt(*img, scale, nameX(*a3) - 6.5f, a3->y + a3->height * 0.5f);
                if (!bar || !track || !plain) {
                    return std::string("a probe is off the capture");
                }
                if (distance(*bar, teal) > 60) {
                    return fmt::format("Busy's bar is ({},{},{}), not teal", (*bar)[0], (*bar)[1], (*bar)[2]);
                }
                if (distance(*track, teal) > 120) {
                    return fmt::format("actor 0's accent is ({},{},{}), not a shade of teal", (*track)[0], (*track)[1],
                                       (*track)[2]);
                }
                if (distance(*plain, teal) < 90) {
                    return fmt::format("actor 3, in no group, wears teal too ({},{},{})", (*plain)[0], (*plain)[1], (*plain)[2]);
                }
                return std::nullopt;
            })
            .step("right-click Busy", [](Driver& d) { return clickRow(d, kBusy, 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "Busy's menu", 3.0)
            .click("Lock", in("##Popup_", "Lock"))
            .waitFor("locked", [](Driver& d) { return groupsNow(d)["groups"][kBusy].value("locked", false); },
                     "Busy locked", 5.0)
            .step("remember", [](Driver& d) {
                d.vars["groups"] = groupsNow(d).dump();
                return StepResult::done();
            })
            .step("actors 0 and 4 in view", [](Driver& d) { return showRows(d, {actorId(0), actorId(4)}); })
            .step("drag actor 0 below actor 4", [](Driver& d) { return dragRow(d, actorId(0), actorId(4), 0.9f); })
            .frames("settle", 4)
            .check("the drag was refused: the groups are as they were", [](Driver& d) -> std::optional<std::string> {
                return groupsNow(d).dump() == d.vars["groups"] ? std::nullopt
                                                               : std::optional<std::string>("a locked track moved");
            })
            .step("right-click actor 0", [](Driver& d) { return clickRow(d, actorId(0), 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "actor 0's menu", 3.0)
            .check("Remove actor is there and disabled", [](Driver& d) -> std::optional<std::string> {
                const auto* it = d.find(in("##Popup_", "Remove actor"));
                if (it == nullptr) {
                    return "no Remove actor in actor 0's menu";
                }
                return it->disabled ? std::nullopt : std::optional<std::string>("Remove actor is enabled on a locked track");
            })
            .check("actor 0 is still there", [](Driver& d) { return sameCast(d, 5); })
            .key("close the menu", "Escape")
            .key("Cmd+Z (the lock)", "Cmd+Z")
            .waitFor("unlocked", [](Driver& d) { return !groupsNow(d)["groups"][kBusy].value("locked", false); },
                     "Undo to unlock Busy", 5.0)
            .key("Cmd+Z (the colour)", "Cmd+Z")
            .waitFor("no colour", [](Driver& d) { return !groupsNow(d)["groups"][kBusy].contains("color"); },
                     "Undo to take the colour off", 5.0)
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }
    {
        T t("timeline.group-menu-actions", "timeline",
            "A group's menu: New group beside, Select tracks, Hide and Show tracks, Move to group; a track's: Reveal containing group");
        t.screen("Advanced > Sequence")
            .component("group header menu, track header menu")
            .expect("New group beside makes an empty group after Busy; Select tracks picks Busy's three tracks; Hide "
                    "tracks hides all three as one undo entry that says it hides them, and Show tracks shows them; Move "
                    "to group > Top level takes actor 1 out of Busy; Reveal containing group picks Busy")
            .tag("real-input")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("a group of three among five actors", [](Driver& d) { return arrangeCast(d, overviewCast(), overviewGroups()); })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("right-click Busy", [](Driver& d) { return clickRow(d, kBusy, 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "Busy's menu", 3.0)
            .click("New group beside", in("##Popup_", "New group beside"))
            .waitFor("the name field", [](Driver& d) { return panel(d) != nullptr && !panel(d)->renamingGroup().empty(); },
                     "the new group's name field", 3.0)
            .key("keep the name", "Enter")
            .check("an empty group after Busy", [](Driver& d) -> std::optional<std::string> {
                const auto top = childrenOf(groupsNow(d), "");
                if (top.size() != 4 || top[0] != fmt::format("group:{}", kBusy) || top[1].rfind("group:", 0) != 0) {
                    return "the top level reads " + joined(top);
                }
                return std::nullopt;
            })
            .key("Cmd+Z (the new group)", "Cmd+Z")
            .waitFor("gone", [](Driver& d) { return childrenOf(groupsNow(d), "").size() == 3; }, "Undo to take it away", 5.0)
            .step("right-click Busy", [](Driver& d) { return clickRow(d, kBusy, 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "Busy's menu", 3.0)
            .click("Hide tracks", in("##Popup_", "Hide tracks"))
            .waitFor("hidden", [](Driver& d) {
                for (const json& a : content(d)["sequence"]["actors"]) {
                    const bool inBusy = a.value("id", "") == actorId(0) || a.value("id", "") == actorId(1) ||
                                        a.value("id", "") == actorId(2);
                    if (a.value("visible", true) == inBusy) {
                        return false;
                    }
                }
                return true;
            }, "Busy's three tracks hidden and the others not", 5.0)
            .check("one undo entry that says it hides them", [](Driver& d) -> std::optional<std::string> {
                const auto labels = d.historyLabels();
                return !labels.empty() && labels.back() == "Hide the tracks in Busy"
                           ? std::nullopt
                           : std::optional<std::string>("the newest entry is '" + (labels.empty() ? "" : labels.back()) + "'");
            })
            .step("right-click Busy", [](Driver& d) { return clickRow(d, kBusy, 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "Busy's menu", 3.0)
            .click("Show tracks", in("##Popup_", "Show tracks"))
            .waitFor("shown", [](Driver& d) {
                for (const json& a : content(d)["sequence"]["actors"]) {
                    if (!a.value("visible", true)) {
                        return false;
                    }
                }
                return true;
            }, "every track visible again", 5.0)
            .step("right-click Busy", [](Driver& d) { return clickRow(d, kBusy, 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "Busy's menu", 3.0)
            .click("Select tracks", in("##Popup_", "Select tracks"))
            .frames("settle", 2)
            .step("right-click actor 1", [](Driver& d) { return clickRow(d, actorId(1), 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "actor 1's menu", 3.0)
            .click("Reveal containing group", in("##Popup_", "Reveal containing group"))
            .frames("settle", 2)
            .step("right-click actor 1", [](Driver& d) { return clickRow(d, actorId(1), 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "actor 1's menu", 3.0)
            .click("Move to group", in("##Popup_", "Move to group"))
            .click("Top level", in("##Menu_", "Top level"))
            .waitFor("out of Busy", [](Driver& d) {
                return childrenOf(groupsNow(d), kBusy) ==
                       std::vector<std::string>{"actor:" + actorId(0), "actor:" + actorId(2)};
            }, "actor 1 moved out of Busy", 5.0)
            .check("the cast is untouched", [](Driver& d) { return sameCast(d, 5); })
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }
    {
        T t("timeline.expand-collapse-flat-and-key", "timeline",
            "Collapse all, Expand all, Flat, and Cmd+Shift+F folding the picked group or the selected track's group");
        t.screen("Advanced > Sequence")
            .component("Collapse all, Expand all, Flat, Cmd+Shift+F, Find > Clear")
            .expect("Collapse all folds both groups and Expand all opens them; Cmd+Shift+F folds the picked group and "
                    "unfolds it again; with actor 0 selected it folds Busy; a track picked through Find is revealed by "
                    "Clear; Flat draws the tracks with no group rows and changes no group")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("Busy, with Inner inside it",
                  [](Driver& d) {
                      json g = overviewGroups();
                      g["groups"][kBusy]["children"].push_back(member("group", "b0000002"));
                      g["groups"]["b0000002"] = json{{"name", "Inner"}, {"children", json::array()}};
                      g["groups"][kBusy]["children"].erase(2);
                      g["groups"]["b0000002"]["children"].push_back(member("actor", actorId(2)));
                      return arrangeCast(d, overviewCast(), g);
                  })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .click("Collapse all", exactly(kSequence, "Collapse all"))
            .waitFor("all folded", [](Driver& d) { return rowList(d) == fmt::format("g:{} {} {}", kBusy, actorId(3), actorId(4)); },
                     "only Busy's header and the two outside it", 5.0)
            .click("Expand all", exactly(kSequence, "Expand all"))
            .waitFor("all open", [](Driver& d) { return rowList(d).find(actorId(2)) != std::string::npos; },
                     "every row back, Inner's actor 2 too", 5.0)
            .step("pick Inner", [](Driver& d) { return clickRow(d, "b0000002"); })
            .key("Cmd+Shift+F (fold)", "Cmd+Shift+F")
            .waitFor("Inner folded", [](Driver& d) { return rowList(d).find(actorId(2)) == std::string::npos; },
                     "Inner folded by the key", 5.0)
            .key("Cmd+Shift+F (unfold)", "Cmd+Shift+F")
            .waitFor("Inner open", [](Driver& d) { return rowList(d).find(actorId(2)) != std::string::npos; },
                     "Inner unfolded by the key", 5.0)
            .step("select actor 0", [](Driver& d) { return clickRow(d, actorId(0)); })
            .key("Cmd+Shift+F (its group)", "Cmd+Shift+F")
            .waitFor("Busy folded", [](Driver& d) { return rowList(d) == fmt::format("g:{} {} {}", kBusy, actorId(3), actorId(4)); },
                     "Busy, the selected track's group, folded", 5.0)
            .type("find actor 1", byId(kSequence, "##find-tracks"), actorId(1))
            .waitFor("found", [](Driver& d) { return rowOf(d, actorId(1)) != nullptr; }, "actor 1 shown by the search", 5.0)
            .step("select actor 1", [](Driver& d) { return clickRow(d, actorId(1)); })
            .click("Clear", exactly(kSequence, "Clear"))
            .waitFor("revealed", [](Driver& d) {
                const json g = d.callTool("timeline.list_groups");
                return rowOf(d, actorId(1)) != nullptr && !g["groups"][0].value("folded", true);
            }, "Busy opened so the selected actor 1 stays in view", 5.0)
            .step("remember", [](Driver& d) {
                d.vars["groups"] = groupsNow(d).dump();
                return StepResult::done();
            })
            .click("Flat", exactly(kSequence, "Flat"))
            .waitFor("flat", [](Driver& d) {
                return rowList(d) == fmt::format("{} {} {} {} {}", actorId(0), actorId(1), actorId(2), actorId(3), actorId(4));
            }, "the five tracks in order, no group rows", 5.0)
            .check("Flat changed no group", [](Driver& d) -> std::optional<std::string> {
                return groupsNow(d).dump() == d.vars["groups"] ? std::nullopt
                                                               : std::optional<std::string>("the groups changed");
            })
            .click("Flat (off)", exactly(kSequence, "Flat"))
            .waitFor("grouped again", [](Driver& d) { return rowList(d).rfind("g:" + std::string(kBusy), 0) == 0; },
                     "the group rows back", 5.0)
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("unfold everything", [](Driver& d) {
                if (panel(d) != nullptr) {
                    panel(d)->clearTrackFilter();
                    panel(d)->setFlat(*d.engine(), false);
                    panel(d)->expandAll(*d.engine());
                }
                return StepResult::done();
            })
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }
    {
        T t("timeline.agent-colours-groups", "timeline", "Claude groups and colours the dancers; the panel draws the colour");
        t.screen("Create, then Advanced > Sequence")
            .component("timeline.color_group, the track rows")
            .expect("asked to colour the dancers teal, Claude groups them and timeline.color_group makes the group teal; "
                    "the Sequence panel's Dancers row carries the colour")
            .tag("real-input")
            .tag("ai")
            .step("project", needProject, 20.0)
            .step("five actors, no groups", [](Driver& d) { return arrangeCast(d, overviewCast(), json()); });
        sendToClaude(t, "Colour the dancers teal")
            .waitFor("Dancers is teal", [](Driver& d) {
                const json g = groupsNow(d);
                const std::string id = groupNamed(g, "Dancers");
                return !id.empty() && g["groups"][id].value("color", "") == seq::groupColorText(seq::kGroupPalette[5]);
            }, "Claude's teal group", 30.0)
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("Dancers and its tracks in view", [](Driver& d) {
                return showRows(d, {groupNamed(groupsNow(d), "Dancers"), actorId(3), actorId(4)});
            })
            .check("the panel draws Dancers in teal", [](Driver& d) -> std::optional<std::string> {
                const std::string id = groupNamed(groupsNow(d), "Dancers");
                const auto* r = rowOf(d, id);
                if (r == nullptr || r->accent != seq::kGroupPalette[5]) {
                    return "the Dancers row does not carry teal: " + rowsSeen(d);
                }
                const auto* a = rowOf(d, actorId(3));
                if (a == nullptr || a->accent != seq::kGroupPalette[5]) {
                    return std::string("actor 3 does not wear the group's colour");
                }
                return std::nullopt;
            })
            .check("no error logged", noErrorsLogged)
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }

    // ---- parameter tracks and routes as rows (ADR-3050) -------------------------------------------------------------
    //
    // The fixture's own 67 routes sit ungrouped in the folded Routes section; the test adds one parameter track (two keys
    // on the exposure) and an empty Lead group.
    {
        T t("timeline.params-and-routes-as-rows", "timeline",
            "Open the Parameters and Routes sections, drag a parameter track into a group, undo, find a route, move it");
        t.screen("Advanced > Sequence")
            .component("the Parameters and Routes sections, track header drag, Find, header menu > Move to group, Collapse all")
            .expect("ungrouped parameter tracks and routes sit in folded Parameters and Routes rows under the groups; a "
                    "click opens a section; the exposure track dragged onto Lead's header goes inside it and leaves no "
                    "Parameters row; Cmd+Z puts it back; Find narrows the rows to the route whose target it names; Move to "
                    "group > Lead puts that route in Lead; Collapse all folds the open section with the groups; the cast "
                    "is never touched")
            .tag("real-input")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("five actors and an empty Lead group",
                  [](Driver& d) {
                      json g = overviewGroups();
                      g["root"].insert(g["root"].begin(), member("group", kLead));
                      g["groups"][kLead] = json{{"name", "Lead"}, {"children", json::array()}};
                      return arrangeCast(d, overviewCast(), g);
                  })
            .step("a parameter track on the exposure", [](Driver& d) {
                std::string err;
                for (const double time : {0.0, 2.0}) {
                    (void)d.callTool("sequencer.add_keyframe", {{"target", kExposure}, {"time", time}}, &err);
                    if (!err.empty()) {
                        return StepResult::fail("could not key the exposure: " + err);
                    }
                }
                return StepResult::done();
            })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("Busy in view", [](Driver& d) { return showRows(d, {kBusy}); })
            .step("fold Busy", [](Driver& d) { return clickArrow(d, kBusy); })
            .waitFor("Busy folded", [](Driver& d) { return rowList(d).find(actorId(0)) == std::string::npos; },
                     "Busy folded, so Lead and the sections fit in view together", 5.0)
            .step("both sections in view", [](Driver& d) { return showRows(d, {std::string(seq::kSectionParams), std::string(seq::kSectionRoutes)}); })
            .check("both sections are drawn folded, under the groups", [](Driver& d) -> std::optional<std::string> {
                const auto* params = rowOf(d, std::string(seq::kSectionParams));
                const auto* routes = rowOf(d, std::string(seq::kSectionRoutes));
                if (params == nullptr || routes == nullptr || params->label != "Parameters" || routes->label != "Routes") {
                    return "no Parameters and Routes rows: " + rowsSeen(d);
                }
                if (!params->collapsed || !routes->collapsed || rowOf(d, kExposure) != nullptr) {
                    return "the sections are not folded: " + rowsSeen(d);
                }
                const auto* last = rowOf(d, actorId(4));
                if (last == nullptr || params->y <= last->y || routes->y <= params->y) {
                    return "the sections are not under the groups and tracks: " + rowsSeen(d);
                }
                return std::nullopt;
            })
            .step("click Parameters", [](Driver& d) { return clickRow(d, std::string(seq::kSectionParams)); })
            .waitFor("open", [](Driver& d) {
                const auto* r = rowOf(d, kExposure);
                return r != nullptr && r->kind == "param" && r->depth == 1;
            }, "the exposure track's row inside Parameters", 5.0)
            .step("Lead and the exposure in view", [](Driver& d) { return showRows(d, {kLead, kExposure}); })
            .step("drag the exposure onto Lead", [](Driver& d) { return dragRow(d, kExposure, kLead, 0.5f); })
            .waitFor("in Lead", [](Driver& d) {
                return childrenOf(groupsNow(d), kLead) == std::vector<std::string>{std::string("param:") + kExposure};
            }, "the exposure track inside Lead", 5.0)
            .check("no Parameters row is left", [](Driver& d) -> std::optional<std::string> {
                for (const auto& r : panel(d)->rowRects()) {
                    if (r.id == std::string(seq::kSectionParams)) {
                        return "a Parameters row with nothing ungrouped: " + rowsSeen(d);
                    }
                }
                return std::nullopt;
            })
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("back", [](Driver& d) { return childrenOf(groupsNow(d), kLead).empty(); },
                     "Undo to take the exposure out of Lead", 5.0)
            .type("find the level fill", byId(kSequence, "##find-tracks"), "mLevelFill")
            .waitFor("found", [](Driver& d) {
                const auto* r = rowOf(d, kLevelRoute);
                return r != nullptr && r->kind == "route" && rowOf(d, actorId(3)) == nullptr;
            }, "the level fill's route and no actor", 5.0)
            .step("right-click the route", [](Driver& d) { return clickRow(d, kLevelRoute, 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "the route's menu", 3.0)
            .click("Move to group", in("##Popup_", "Move to group"))
            .click("Lead", in("##Menu_", "Lead"))
            .waitFor("route in Lead", [](Driver& d) {
                return childrenOf(groupsNow(d), kLead) == std::vector<std::string>{std::string("route:") + kLevelRoute};
            }, "the route inside Lead", 5.0)
            .click("Clear", exactly(kSequence, "Clear"))
            .frames("settle", 3)
            .capture("timeline-params-and-routes-rows")
            .click("Collapse all", exactly(kSequence, "Collapse all"))
            .waitFor("sections folded", [](Driver& d) {
                return d.engine()->timelineView().open.empty() && rowList(d).find(actorId(0)) == std::string::npos;
            }, "Collapse all to fold the open Parameters section with the groups", 5.0)
            .check("the cast is untouched", [](Driver& d) { return sameCast(d, 5); })
            .check("nothing open", nothingOpen)
            .check("no error logged", noErrorsLogged)
            .cleanup("unfold the groups", [](Driver& d) {
                if (panel(d) != nullptr) {
                    panel(d)->expandAll(*d.engine());
                }
                return StepResult::done();
            })
            .cleanup("fold the sections", foldSections)
            .cleanup("the exposure track away", [](Driver& d) {
                std::string err;
                (void)d.callTool("sequencer.remove_track", {{"target", kExposure}}, &err);
                return StepResult::done();
            })
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }

    // An agent keys a parameter and routes a signal to it, and does not group them: they end up under folded
    // Parameters and Routes groups, as the organising pass's own undo entry.
    {
        T t("timeline.agent-organises-params-and-routes", "timeline",
            "Claude keys the exposure and routes the bass to it; both end up grouped and folded, and the panel draws them");
        t.screen("Create, then Advanced > Sequence")
            .component("the assistant's edit history sink, the Parameters group's fold arrow")
            .expect("Claude's request adds an exposure track and a bass route and nothing else; when it finishes the "
                    "track is in Camera inside a folded Parameters group and the route in a folded Routes group; "
                    "opening Parameters shows Camera and the exposure track's row; one Cmd+Z takes the groups away and "
                    "keeps the track and the route")
            .tag("real-input")
            .tag("ai")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("five actors, no groups", [](Driver& d) { return arrangeCast(d, overviewCast(), json()); });
        sendToClaude(t, "Swell the exposure with the bass")
            .waitFor("Parameters exists", [](Driver& d) { return !groupNamed(groupsNow(d), "Parameters").empty(); },
                     "the new track and route grouped", 30.0)
            .check("the track is in Camera inside Parameters, the route in Routes, both folded",
                   [](Driver& d) -> std::optional<std::string> {
                       const json g = groupsNow(d);
                       const std::string params = groupNamed(g, "Parameters");
                       const std::string camera = groupNamed(g, "Camera");
                       const std::string routes = groupNamed(g, "Routes");
                       if (camera.empty() || routes.empty()) {
                           return "no Camera or Routes group: " + g.dump();
                       }
                       if (childrenOf(g, params) != std::vector<std::string>{"group:" + camera} ||
                           childrenOf(g, camera) != std::vector<std::string>{std::string("param:") + kExposure} ||
                           childrenOf(g, routes) != std::vector<std::string>{std::string("route:") + kBassRoute}) {
                           return "the groups read " + g.dump();
                       }
                       const json listed = d.callTool("timeline.list_groups");
                       for (const json& top : listed.value("groups", json::array())) {
                           if ((top.value("id", "") == params || top.value("id", "") == routes) && !top.value("folded", false)) {
                               return top.value("name", "") + " is not folded";
                           }
                       }
                       return organisedLast(d);
                   })
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the Sequence tab", [](Driver& d) { return clickDockTab(d, kSequence, kSequence); })
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("Parameters in view", [](Driver& d) { return showRows(d, {groupNamed(groupsNow(d), "Parameters")}); })
            .step("open Parameters", [](Driver& d) { return clickArrow(d, groupNamed(groupsNow(d), "Parameters")); })
            .waitFor("open", [](Driver& d) {
                const auto* r = rowOf(d, kExposure);
                return r != nullptr && r->kind == "param" && r->depth == 2;
            }, "the exposure track's row inside Camera", 5.0)
            .step("remember the history", [](Driver& d) {
                std::string all;
                for (const auto& l : d.historyLabels()) {
                    all += "[" + l + "]";
                }
                d.vars["history"] = all;
                return StepResult::done();
            })
            .key("Cmd+Z", "Cmd+Z")
            .step("the groups are gone", [](Driver& d) {
                const json g = groupsNow(d);
                if (groupNamed(g, "Parameters").empty() && groupNamed(g, "Routes").empty()) {
                    return StepResult::done();
                }
                std::string now;
                for (const auto& l : d.historyLabels()) {
                    now += "[" + l + "]";
                }
                return StepResult::running("one undo to take back the organising; history before " + d.vars["history"] +
                                           " after " + now);
            }, 5.0)
            .check("the track and the route stay", [](Driver& d) -> std::optional<std::string> {
                const auto& items = panel(d)->timelineItems();
                const bool param = std::find(items.paramKeys.begin(), items.paramKeys.end(), kExposure) != items.paramKeys.end();
                const bool route = std::find(items.routeKeys.begin(), items.routeKeys.end(), kBassRoute) != items.routeKeys.end();
                return param && route ? std::nullopt : std::optional<std::string>("the undo took the track or the route");
            })
            .check("no error logged", noErrorsLogged)
            .cleanup("fold the sections", foldSections)
            .cleanup("the route away", [](Driver& d) {
                std::string err;
                const json listed = d.callTool("modulation.list", json::object(), &err);
                const json routes = listed.value("routes", json::array());
                for (std::size_t i = routes.size(); i-- > 0;) {
                    if (routes[i].value("source", "") == "response.bass" && routes[i].value("target", "") == kExposure) {
                        (void)d.callTool("modulation.remove", {{"index", i}}, &err);
                    }
                }
                return StepResult::done();
            })
            .cleanup("the exposure track away", [](Driver& d) {
                std::string err;
                (void)d.callTool("sequencer.remove_track", {{"target", kExposure}}, &err);
                return StepResult::done();
            })
            .cleanup("put the cast back", restore)
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); });
        out.push_back(t.take());
    }
}

} // namespace avgen::app::e2e
