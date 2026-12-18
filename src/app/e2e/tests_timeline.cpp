// Studio E2E: the Advanced layout's timeline groups (ADR-2900, ADR-2901). Tracks are grouped, renamed, dragged into and
// between groups, folded and scrolled with the mouse and keyboard, on the fixture project given a cast of plain actors
// (no asset: an actor drives a node the scene does not have, which the strip draws all the same). The verdicts read the
// project document (`document.get`), not the picture.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/sequence_panel.hpp"

#include <fmt/format.h>

#include <fstream>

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
StepResult arrange(Driver& d, int actors, json groups) {
    const json c = content(d);
    json patch = json::array();
    if (c.contains("sequence") && c["sequence"].is_object()) {
        patch.push_back({{"op", "add"}, {"path", "/sequence/actors"}, {"value", actorsJson(actors)}});
    } else {
        patch.push_back({{"op", "add"}, {"path", "/sequence"}, {"value", json{{"actors", actorsJson(actors)}}}});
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
    return StepResult::done(fmt::format("{} actor(s)", actors));
}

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

bool rowsDrawn(Driver& d) { return panel(d) != nullptr && !panel(d)->rowRects().empty(); }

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

} // namespace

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
            .step("a taller Sequence panel", [](Driver& d) { return dragDockTopEdge(d, kSequence, -kTaller); })
            .waitFor("rows", rowsDrawn, "the track rows", 5.0)
            .step("drag actor 5 onto Band", [](Driver& d) { return dragRow(d, actorId(5), "d0000002", 0.5f); })
            .waitFor("in Band", [](Driver& d) { return childrenOf(groupsNow(d), "d0000002") == std::vector<std::string>{"actor:" + actorId(5)}; },
                     "actor 5 inside Band", 5.0)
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
            .step("drag Lead onto its own child", [](Driver& d) { return dragRow(d, "d0000001", actorId(5), 0.3f); })
            .frames("settle", 6)
            .check("refused: nothing changed", [](Driver& d) -> std::optional<std::string> {
                if (groupsNow(d).dump() != d.vars["groups"]) {
                    return "dropping a group inside itself changed the groups: " + groupsNow(d).dump();
                }
                return std::nullopt;
            })
            .step("drag actor 0 out, under actor 7", [](Driver& d) { return dragRow(d, actorId(0), actorId(7), 0.8f); })
            .waitFor("out of Lead", [](Driver& d) {
                const auto kids = childrenOf(groupsNow(d), "d0000001");
                return std::find(kids.begin(), kids.end(), "actor:" + actorId(0)) == kids.end();
            }, "actor 0 out of Lead", 5.0)
            .check("at the top level, after actor 7", [](Driver& d) -> std::optional<std::string> {
                const auto top = childrenOf(groupsNow(d), "");
                const auto seven = std::find(top.begin(), top.end(), "actor:" + actorId(7));
                if (seven == top.end() || seven + 1 == top.end() || *(seven + 1) != "actor:" + actorId(0)) {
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
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kSequence, kTaller); })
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
                if (area.rows != 302 || area.maxScroll <= 0.0f) {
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
            .waitFor("folded", [](Driver& d) { return panel(d)->trackArea().rows == 302 - 21; }, "All's 21 rows to fold away", 3.0)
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
            .waitFor("unfolded", [](Driver& d) { return panel(d)->trackArea().rows == 302; }, "All's rows back", 3.0)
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
}

} // namespace avgen::app::e2e
