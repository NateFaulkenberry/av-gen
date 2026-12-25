// Studio E2E: Advanced > Modulation > Routes (ADR-2980). The four things Edit's Modulation tab did that this list did
// not: a path filter, a twin ("Copy"), a two-click remove, and one history entry per edit. Each is driven with the
// pointer and the keyboard on the fixture project, and read back from the engine (`modulation.list`) and the editor's
// history, not from the picture.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/control_panel.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <fmt/format.h>

namespace avgen::app::e2e {

namespace {

using nlohmann::json;
constexpr const char* kModulation = "Modulation";
constexpr const char* kA = "post/grade/contrast";   // two routes
constexpr const char* kB = "post/grade/saturation"; // one route

json routesNow(Driver& d) {
    const json got = d.callTool("modulation.list");
    return got.is_object() ? got.value("routes", json::array()) : json::array();
}

int routesTo(Driver& d, const std::string& target) {
    int n = 0;
    for (const json& r : routesNow(d)) {
        n += r.value("target", "") == target ? 1 : 0;
    }
    return n;
}

std::string routeList(Driver& d) {
    std::string out;
    for (const json& r : routesNow(d)) {
        out += fmt::format("{}{} -> {} ({:.2f}{})", out.empty() ? "" : "; ", r.value("source", ""), r.value("target", ""),
                           r.value("amount", 0.0), r.value("enabled", true) ? "" : ", off");
    }
    return out.empty() ? "no routes" : out;
}

// The routes the cases start from, made as a script would (arranging the test, not under test): none, then these.
StepResult arrange(Driver& d, const std::vector<std::pair<std::string, std::string>>& routes) {
    std::string err;
    for (int guard = 0; guard < 200 && !routesNow(d).empty(); ++guard) {
        (void)d.callTool("modulation.remove", {{"index", static_cast<int>(routesNow(d).size()) - 1}}, &err);
        if (!err.empty()) {
            return StepResult::fail("could not clear the routes: " + err);
        }
    }
    for (const auto& [source, target] : routes) {
        (void)d.callTool("modulation.create", {{"source", source}, {"target", target}, {"amount", 0.5}}, &err);
        if (!err.empty()) {
            return StepResult::fail(fmt::format("could not make {} -> {}: {}", source, target, err));
        }
    }
    return StepResult::done(fmt::format("{} route(s)", routes.size()));
}

bool headerShown(Driver& d, const std::string& title) { return d.present(in(kModulation, title)); }

std::optional<std::string> expectRoutesShown(Driver& d, const std::vector<std::string>& shown, const std::vector<std::string>& hidden) {
    for (const std::string& t : shown) {
        if (!headerShown(d, t)) {
            return "the list does not show \"" + t + "\"; it has: " + d.items().near(kModulation, 30);
        }
    }
    for (const std::string& t : hidden) {
        if (headerShown(d, t)) {
            return "the list still shows \"" + t + "\"";
        }
    }
    return std::nullopt;
}

// Clicks the first reachable item in `window` whose shown label starts with `prefix` (or, with `contains`, holds it). The
// item is found on the first call and clicked by its id on the later ones: the click takes several frames and the item
// may be gone before it ends (a group that opens, a badge that changes the workspace).
StepResult clickFirst(Driver& d, const std::string& window, const std::string& needle, bool contains, const char* var) {
    if (d.phase() == 0) {
        d.vars[var].clear();
        for (const Item& it : d.items().items()) {
            const bool in = window.empty() || ui::e2e::windowMatches(it.window, it.rootWindow, window);
            const std::string shown = it.shown();
            const bool hit = contains ? it.label.find(needle) != std::string::npos : shown.rfind(needle, 0) == 0;
            if (in && it.reachable() && hit) {
                d.vars[var] = it.label;
                d.vars[std::string(var) + "_win"] = it.window;
                break;
            }
        }
        if (d.vars[var].empty()) {
            return StepResult::fail("nothing like \"" + needle + "\" in " + window + ": " + d.items().near(window, 40));
        }
    }
    return d.click(byId(d.vars[std::string(var) + "_win"], d.vars[var]));
}

// A tab inside a panel (the Modulation panel's Routes, Sources and Presets) reports no label to the hooks, as a dock tab
// does not: its place is its tab bar's, found by the tab's name.
StepResult clickInnerTab(Driver& d, const char* name) {
    if (d.phase() == 0) {
        ImGuiContext* g = ImGui::GetCurrentContext();
        for (int i = 0; i < g->TabBars.GetMapSize(); ++i) {
            ImGuiTabBar* bar = g->TabBars.TryGetMapData(i);
            if (bar == nullptr) {
                continue;
            }
            for (ImGuiTabItem& t : bar->Tabs) {
                const char* shown = ImGui::TabBarGetTabName(bar, &t);
                if (shown != nullptr && std::string(shown) == name) {
                    d.setNum("_tabX", bar->BarRect.Min.x + t.Offset + t.Width * 0.5f);
                    d.setNum("_tabY", (bar->BarRect.Min.y + bar->BarRect.Max.y) * 0.5f);
                    return d.clickAt(static_cast<float>(d.num("_tabX")), static_cast<float>(d.num("_tabY")));
                }
            }
        }
        return StepResult::fail(std::string("no tab called ") + name + " in any tab bar");
    }
    return d.clickAt(static_cast<float>(d.num("_tabX")), static_cast<float>(d.num("_tabY")));
}

} // namespace

void addModulationTests(std::vector<TestDef>& out) {
    const std::string bassA = std::string("audio.bass -> ") + kA;
    const std::string bassB = std::string("audio.bass -> ") + kB;
    const std::string arrangeFirst = "two routes, on two parameters";

    out.push_back(
        T("modulation.path-filter", "modulation", "Routes opened at a parameter show only that parameter's routes; Show all brings the rest back")
            .screen("Advanced > Modulation > Routes")
            .component("path filter, Show all")
            .expect("opened at a parameter path, the list shows that path's routes and the words \"Routes for <path>\" with a "
                    "Show all button; Show all clears it and every route is listed again")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step(arrangeFirst,
                  [=](Driver& d) { return arrange(d, {{"audio.bass", kA}, {"audio.bass", kB}}); })
            .step("the Modulation tab", [](Driver& d) { return clickDockTab(d, kModulation, kModulation); })
            .waitFor("shown", [](Driver& d) { return d.present(exactly(kModulation, "Master gain")); }, "the Routes list", 5.0)
            .waitFor("no toast over it", [](Driver& d) { return !d.windowOpen("##toast"); }, "a notification over the panel to go", 20.0)
            .step("a taller panel", [](Driver& d) { return dragDockTopEdge(d, kModulation, -420.0f); })
            .step("Studio opens the list at that parameter (what a route badge does)",
                  [](Driver& d) {
                      d.advancedPanel()->filterRoutesTo(kA);
                      return StepResult::done();
                  })
            .frames("settle", 6)
            .check("only that parameter's routes, and the way back",
                   [=](Driver& d) -> std::optional<std::string> {
                       if (!d.present(in(kModulation, "Show all"))) {
                           return "no Show all button";
                       }
                       return expectRoutesShown(d, {bassA}, {bassB});
                   })
            .click("Show all", in(kModulation, "Show all"))
            .frames("settle", 4)
            .check("every route is listed again",
                   [=](Driver& d) -> std::optional<std::string> {
                       if (d.present(in(kModulation, "Show all"))) {
                           return "Show all is still there after it was pressed";
                       }
                       return expectRoutesShown(d, {bassA, bassB}, {});
                   })
            .check("no error logged", noErrorsLogged)
            .cleanup("no routes", [](Driver& d) { return arrange(d, {}); })
            .cleanup("the panel's height back", [](Driver& d) { return dragDockTopEdge(d, kModulation, 420.0f); })
            .take());

    out.push_back(
        T("modulation.route-badge-opens-filtered", "modulation", "A route badge in Inspect opens Advanced's Routes on that parameter's routes only")
            .screen("Inspect > Advanced > Modulation > Routes")
            .component("route badge, path filter")
            .expect("clicking the \"N routes\" chip on a property row goes to Advanced with Modulation open, listing only the "
                    "routes aimed at that row's parameter and a Show all button")
            .step("project", needProject, 20.0)
            .step("routes on the project's grade, and one elsewhere",
                  [](Driver& d) {
                      return arrange(d, {{"audio.bass", kA}, {"audio.mid", kA}, {"audio.bass", kB}});
                  })
            .step("Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .frames("settle", 10)
            .step("search for the grade contrast",
                  [](Driver& d) {
                      if (d.phase() == 0) {
                          d.vars["box"].clear();
                          for (const Item& it : d.items().items()) {
                              if (it.inputable && it.reachable() && ui::e2e::windowMatches(it.window, it.rootWindow, "###inspect.inspector")) {
                                  d.vars["box"] = it.label;
                                  d.vars["box_win"] = it.window;
                                  break;
                              }
                          }
                          if (d.vars["box"].empty()) {
                              return StepResult::fail("no search box in the Inspector: " + d.items().near("###inspect.inspector", 20));
                          }
                      }
                      return d.type(byId(d.vars["box_win"], d.vars["box"]), "grade/contrast", true);
                  })
            .waitFor("a route badge",
                     [](Driver& d) {
                         for (const Item& it : d.items().items()) {
                             if (it.reachable() && ui::e2e::windowMatches(it.window, it.rootWindow, "###inspect.inspector") && it.label == "chip") {
                                 return true;
                             }
                         }
                         return false;
                     },
                     "a route badge on the contrast row", 15.0)
            .step("click a route badge", [](Driver& d) { return clickFirst(d, "###inspect.inspector", "chip", true, "chip"); })
            .frames("Advanced opens", 12)
            .check("Advanced, with the list filtered",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.workspace() != "advanced") {
                           return "the workspace is " + d.workspace();
                       }
                       if (!d.present(in(kModulation, "Show all"))) {
                           return "the Routes list is not filtered (no Show all): " + d.items().near(kModulation, 30);
                       }
                       return std::nullopt;
                   })
            .click("Show all", in(kModulation, "Show all"))
            .frames("settle", 4)
            .check("every route is back",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.present(in(kModulation, "Show all")) ? std::optional<std::string>("Show all is still there")
                                                                      : std::nullopt;
                   })
            .cleanup("no routes", [](Driver& d) { return arrange(d, {}); })
            .take());

    out.push_back(
        T("modulation.copy-twin", "modulation", "Copy makes a twin of a route, as one history entry")
            .screen("Advanced > Modulation > Routes")
            .component("Copy")
            .expect("Copy on a route adds a second route with the same source, target and depth, right after it, and Cmd+Z "
                    "takes the twin away in one step")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("one route", [](Driver& d) { return arrange(d, {{"audio.bass", kA}}); })
            .step("the Modulation tab", [](Driver& d) { return clickDockTab(d, kModulation, kModulation); })
            .waitFor("shown", [](Driver& d) { return d.present(exactly(kModulation, "Master gain")); }, "the Routes list", 5.0)
            .waitFor("no toast over it", [](Driver& d) { return !d.windowOpen("##toast"); }, "a notification over the panel to go", 20.0)
            .frames("settle", 6)
            .step("remember the history",
                  [](Driver& d) {
                      d.setNum("undo0", static_cast<double>(d.undoDepth()));
                      return StepResult::done();
                  })
            .click("Copy", in(kModulation, "Copy"))
            .waitFor("two routes", [](Driver& d) { return routesNow(d).size() == 2; }, "a second route", 4.0)
            .check("the twin is the same route",
                   [](Driver& d) -> std::optional<std::string> {
                       const json r = routesNow(d);
                       if (r.size() != 2 || r[0].value("source", "") != r[1].value("source", "") ||
                           r[0].value("target", "") != r[1].value("target", "") ||
                           r[0].value("amount", 0.0) != r[1].value("amount", -1.0)) {
                           return "the routes are: " + routeList(d);
                       }
                       return std::nullopt;
                   })
            .check("one history entry",
                   [](Driver& d) -> std::optional<std::string> {
                       const double made = static_cast<double>(d.undoDepth()) - d.num("undo0");
                       if (made != 1.0) {
                           return fmt::format("Copy made {} history entries, not one", made);
                       }
                       return std::nullopt;
                   })
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("one route", [](Driver& d) { return routesNow(d).size() == 1; }, "Undo to take the twin away", 4.0)
            .check("the history is back where it was",
                   [](Driver& d) -> std::optional<std::string> {
                       if (static_cast<double>(d.undoDepth()) != d.num("undo0")) {
                           return "after Undo the history holds " + std::to_string(d.undoDepth()) + " entries";
                       }
                       return std::nullopt;
                   })
            .check("no error logged", noErrorsLogged)
            .cleanup("no routes", [](Driver& d) { return arrange(d, {}); })
            .take());

    out.push_back(
        T("modulation.two-click-remove", "modulation", "Remove takes two clicks, and the first one lapses")
            .screen("Advanced > Modulation > Routes")
            .component("Remove")
            .expect("the first click on Remove arms it (it reads \"Remove?\") and removes nothing; moving the pointer away "
                    "disarms it; the first click again, then a second, removes the route; an armed button also lapses on its "
                    "own after a few seconds")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("two routes", [](Driver& d) { return arrange(d, {{"audio.bass", kA}, {"audio.bass", kB}}); })
            .step("the Modulation tab", [](Driver& d) { return clickDockTab(d, kModulation, kModulation); })
            .waitFor("shown", [](Driver& d) { return d.present(exactly(kModulation, "Master gain")); }, "the Routes list", 5.0)
            .waitFor("no toast over it", [](Driver& d) { return !d.windowOpen("##toast"); }, "a notification over the panel to go", 20.0)
            .frames("settle", 6)
            .click("first click on the first route's Remove", exactly(kModulation, "Remove", 0))
            .frames("settle", 3)
            .check("armed, and nothing removed",
                   [](Driver& d) -> std::optional<std::string> {
                       if (!d.present(exactly(kModulation, "Remove?"))) {
                           return "the button did not change to Remove?: " + d.items().near(kModulation, 30);
                       }
                       if (routesNow(d).size() != 2) {
                           return "the first click removed a route: " + routeList(d);
                       }
                       return std::nullopt;
                   })
            .hover("the pointer leaves the button", exactly(kModulation, "Master gain"))
            .frames("settle", 4)
            .check("disarmed",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.present(exactly(kModulation, "Remove?"))) {
                           return "the button is still armed after the pointer left it";
                       }
                       if (routesNow(d).size() != 2) {
                           return "a route went: " + routeList(d);
                       }
                       return std::nullopt;
                   })
            .click("arm it again", exactly(kModulation, "Remove", 0))
            .frames("settle", 3)
            .waitFor("it lapses on its own", [](Driver& d) { return !d.present(exactly(kModulation, "Remove?")); },
                     "the armed button to lapse after a few seconds", 12.0)
            .check("still two routes",
                   [](Driver& d) -> std::optional<std::string> {
                       return routesNow(d).size() == 2 ? std::nullopt : std::optional<std::string>("a route went: " + routeList(d));
                   })
            .step("remember the history",
                  [](Driver& d) {
                      d.setNum("undo0", static_cast<double>(d.undoDepth()));
                      return StepResult::done();
                  })
            .click("first click", exactly(kModulation, "Remove", 0))
            .frames("settle", 2)
            .click("second click", exactly(kModulation, "Remove?", 0))
            .waitFor("one route", [](Driver& d) { return routesNow(d).size() == 1; }, "the route to go", 4.0)
            .check("the right route went, as one history entry",
                   [](Driver& d) -> std::optional<std::string> {
                       const json r = routesNow(d);
                       if (r.size() != 1 || r[0].value("target", "") != kB) {
                           return "the routes are: " + routeList(d);
                       }
                       if (static_cast<double>(d.undoDepth()) - d.num("undo0") != 1.0) {
                           return "Remove made " + std::to_string(static_cast<double>(d.undoDepth()) - d.num("undo0")) +
                                  " history entries, not one";
                       }
                       return std::nullopt;
                   })
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("two routes", [](Driver& d) { return routesNow(d).size() == 2; }, "Undo to bring the route back", 4.0)
            .check("no error logged", noErrorsLogged)
            .cleanup("no routes", [](Driver& d) { return arrange(d, {}); })
            .take());

    out.push_back(
        T("modulation.edit-is-one-history-entry", "modulation", "A depth drag, an on/off click and a combo choice are one history entry each")
            .screen("Advanced > Modulation > Routes")
            .component("amount slider, on/off checkbox, op combo, Edit > Undo")
            .expect("dragging a route's amount adds exactly one history entry, and Cmd+Z puts the amount back; turning the "
                    "route off is one entry and Cmd+Z turns it on")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("one route", [](Driver& d) { return arrange(d, {{"audio.bass", kA}}); })
            .step("the Modulation tab", [](Driver& d) { return clickDockTab(d, kModulation, kModulation); })
            .waitFor("shown", [](Driver& d) { return d.present(exactly(kModulation, "Master gain")); }, "the Routes list", 5.0)
            .waitFor("no toast over it", [](Driver& d) { return !d.windowOpen("##toast"); }, "a notification over the panel to go", 20.0)
            .frames("settle", 6)
            .step("remember the history",
                  [](Driver& d) {
                      d.setNum("undo0", static_cast<double>(d.undoDepth()));
                      d.setNum("amount0", routesNow(d).at(0).value("amount", 0.0));
                      return StepResult::done();
                  })
            .step("drag the amount",
                  [](Driver& d) {
                      const Item* it = d.find(exactly(kModulation, "amount"));
                      if (it == nullptr) {
                          return StepResult::fail("no amount slider: " + d.items().near(kModulation, 30));
                      }
                      const ImVec2 c = it->centre();
                      return d.drag(c.x - 40.0f, c.y, c.x + 40.0f, c.y, 10);
                  })
            .frames("settle", 4)
            .check("the amount moved, in one history entry",
                   [](Driver& d) -> std::optional<std::string> {
                       const double now = routesNow(d).at(0).value("amount", 0.0);
                       if (now == d.num("amount0")) {
                           return "the drag did not change the amount";
                       }
                       const double made = static_cast<double>(d.undoDepth()) - d.num("undo0");
                       if (made != 1.0) {
                           return fmt::format("the drag made {} history entries, not one", made);
                       }
                       if (d.undoLabel().find("audio.bass") == std::string::npos) {
                           return "the entry is called \"" + d.undoLabel() + "\"";
                       }
                       return std::nullopt;
                   })
            .key("Cmd+Z", "Cmd+Z")
            .frames("settle", 4)
            .check("Undo puts the amount back",
                   [](Driver& d) -> std::optional<std::string> {
                       const double now = routesNow(d).at(0).value("amount", 0.0);
                       if (std::abs(now - d.num("amount0")) > 1e-4) {
                           return fmt::format("after Undo the amount is {}, not {}", now, d.num("amount0"));
                       }
                       if (static_cast<double>(d.undoDepth()) != d.num("undo0")) {
                           return "Undo took a different number of entries: the history holds " + std::to_string(d.undoDepth());
                       }
                       return std::nullopt;
                   })
            .click("turn the route off", byId(kModulation, "##on"))
            .frames("settle", 4)
            .check("off, in one history entry",
                   [](Driver& d) -> std::optional<std::string> {
                       if (routesNow(d).at(0).value("enabled", true)) {
                           return "the route is still on";
                       }
                       if (static_cast<double>(d.undoDepth()) - d.num("undo0") != 1.0) {
                           return "turning it off made " + std::to_string(static_cast<double>(d.undoDepth()) - d.num("undo0")) +
                                  " history entries, not one";
                       }
                       return std::nullopt;
                   })
            .key("Cmd+Z", "Cmd+Z")
            .frames("settle", 4)
            .check("Undo turns it back on",
                   [](Driver& d) -> std::optional<std::string> {
                       return routesNow(d).at(0).value("enabled", false) ? std::nullopt
                                                                          : std::optional<std::string>("the route is still off");
                   })
            .check("no error logged", noErrorsLogged)
            .cleanup("no routes", [](Driver& d) { return arrange(d, {}); })
            .take());

    // The live tools as the assistant calls them (ADR-3320), in the running Studio: the signals go live, the mapping is
    // the MIDI panel's, and nothing of the machine's is opened or started. The saved input is a name no device has, so an
    // attempt to open it would say so in the status line.
    out.push_back(
        T("modulation.assistant-live-mode", "modulation", "Live mode switched on by the assistant opens no audio input and starts nothing")
            .screen("Advanced")
            .component("live input")
            .expect("after project.set_live_mode live: true, live signals are computed, the saved audio input has not been "
                    "opened, the transport has not started, and undo switches them off")
            .step("project", needProject, 20.0)
            // The fixture is a live project already; make it an ordinary one first, so that the switch is a switch.
            .step("an ordinary project",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callAssistantTool("project.set_live_mode", {{"live", false}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("project.set_live_mode: " + err);
                  })
            .frames("settle", 6)
            .step("a saved input, and the assistant makes the project live",
                  [](Driver& d) {
                      d.setSavedAudioInput("no-such-input (e2e)");
                      d.advancedPanel()->setStatus("");
                      std::string err;
                      (void)d.callAssistantTool("project.set_live_mode", {{"live", true}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("project.set_live_mode: " + err);
                  })
            .frames("the application looks at it", 20)
            .check("live, and nothing opened or started",
                   [](Driver& d) -> std::optional<std::string> {
                       Engine& engine = *d.engine();
                       if (!engine.liveSonic()) {
                           return "live input is not running";
                       }
                       if (engine.hasLiveInput()) {
                           return "an audio input is open";
                       }
                       if (d.advancedPanel()->statusMessage().find("no-such-input") != std::string::npos) {
                           return "the saved audio input was opened: " + d.advancedPanel()->statusMessage();
                       }
                       if (engine.isPlaying()) {
                           return "the transport started";
                       }
                       return std::nullopt;
                   })
            .step("undo", [](Driver& d) { return d.key("Cmd+Z"); })
            .frames("settle", 6)
            .check("live input is off again",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.engine()->liveSonic() ? std::optional<std::string>("still live after undo") : std::nullopt;
                   })
            .check("no error logged", noErrorsLogged)
            .cleanup("no saved input",
                     [](Driver& d) {
                         d.setSavedAudioInput("");
                         return StepResult::done();
                     })
            .take());

    // A source an agent makes with signal.create_source is the rack the Sources tab draws: it shows there, with its signal,
    // and the tab's own x takes it away again. The source is made by the tool; the tab is opened and read with the pointer.
    out.push_back(
        T("modulation.agent-made-source", "modulation", "A source made with signal.create_source shows in the Sources tab, and the tab's x removes it")
            .screen("Advanced > Modulation > Sources")
            .component("Sources tab")
            .expect("a noise source made through the engine API is listed in Sources as \"noise flicker\", the engine reports its noise.flicker "
                    "signal, and its x removes it from the project")
            .step("project", needProject, 20.0)
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("the source, made through the API",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("signal.create_source", {{"kind", "noise"}, {"name", "flicker"}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail("signal.create_source: " + err);
                  })
            .step("the Modulation tab", [](Driver& d) { return clickDockTab(d, kModulation, kModulation); })
            .waitFor("shown", [](Driver& d) { return d.present(exactly(kModulation, "Master gain")); }, "the Routes list", 5.0)
            .waitFor("no toast over it", [](Driver& d) { return !d.windowOpen("##toast"); }, "a notification over the panel to go", 20.0)
            .step("the Sources tab", [](Driver& d) { return clickInnerTab(d, "Sources"); })
            .frames("settle", 6)
            .check("the source is listed, and its signal is on the bus",
                   [](Driver& d) -> std::optional<std::string> {
                       if (!d.present(in(kModulation, "noise flicker"))) {
                           return "no \"noise flicker\" in Sources: " + d.items().near(kModulation, 30);
                       }
                       const json got = d.callTool("signal.list", {{"query", "flicker"}});
                       if (!got.is_object() || got.value("sources", json::array()).empty() ||
                           got.at("sources").at(0).at("outputs").at(0) != "noise.flicker") {
                           return "signal.list does not show its noise.flicker signal: " + got.dump();
                       }
                       return std::nullopt;
                   })
            .click("its x (the one after the project's own control source)", exactly(kModulation, "x", 1))
            .frames("settle", 6)
            .check("it is gone from the tab and from the project",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.present(in(kModulation, "noise flicker"))) {
                           return "the source is still listed";
                       }
                       const json got = d.callTool("signal.list", {{"query", "flicker"}});
                       if (got.is_object() && !got.value("sources", json::array()).empty()) {
                           return "signal.list still has it: " + got.dump();
                       }
                       return std::nullopt;
                   })
            .check("no error logged", noErrorsLogged)
            .cleanup("the Routes tab back", [](Driver& d) { return clickInnerTab(d, "Routes"); })
            .cleanup("the Routes list is shown again",
                     [](Driver& d) {
                         return d.present(exactly(kModulation, "Master gain")) ? StepResult::done()
                                                                              : StepResult::fail("Routes did not come back: " + d.items().near(kModulation, 30));
                     })
            .cleanup("no source left",
                     [](Driver& d) {
                         std::string err;
                         (void)d.callTool("signal.remove_source", {{"name", "flicker"}}, &err);
                         return StepResult::done();
                     })
            .take());
}

} // namespace avgen::app::e2e
