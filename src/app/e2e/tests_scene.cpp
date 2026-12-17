// Studio E2E: the scene, through the Outline (spec categories E and K). Select an object with a click and see the
// Inspector follow; open an object's context menu; add a camera from the Cameras header's context menu, undo it, redo
// it, delete it from its own menu. Each step is checked against the store's selection or the engine's scene, never
// against the pixels.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <cstdlib>

namespace avgen::app::e2e {

namespace {

constexpr const char* kOutline = "###inspect.outline";

Query partOfId(std::string window, std::string part, int index = 0) {
    Query q;
    q.window = std::move(window);
    q.label = std::move(part);
    q.fullLabel = true;
    q.exact = false;
    q.index = index;
    return q;
}

// (A context menu's window is "##Popup_<hash>", whatever id BeginPopupContextItem was given.)

// The number of cameras the Outline says it has: its Cameras header reads "Cameras  <n>".
int cameraRows(Driver& d) {
    for (const Item& it : d.items().items()) {
        if (ui::e2e::windowMatches(it.window, it.rootWindow, kOutline) && it.label.find("###cameras") != std::string::npos) {
            const std::string shown = ui::e2e::shownLabel(it.label);
            const auto digit = shown.find_first_of("0123456789");
            return digit == std::string::npos ? -1 : std::atoi(shown.c_str() + digit);
        }
    }
    return -1;
}

// A node row whose label is unique in the Outline, so a later step can find the same row again.
StepResult pickUniqueRow(Driver& d) {
    std::map<std::string, int> seen;
    std::vector<std::string> order;
    for (const Item& it : d.items().items()) {
        if (ui::e2e::windowMatches(it.window, it.rootWindow, kOutline) && it.reachable() &&
            it.label.size() > 5 && it.label.compare(it.label.size() - 5, 5, "##row") == 0) {
            if (seen[it.label]++ == 0) {
                order.push_back(it.label);
            }
        }
    }
    for (const std::string& l : order) {
        if (seen[l] == 1) {
            d.vars["row"] = l;
            return StepResult::done(l);
        }
    }
    return StepResult::fail(fmt::format("the Outline shows no object row ({} rows seen)", order.size()));
}

std::string nodeName(const std::string& rowLabel) {
    std::string n = rowLabel.substr(0, rowLabel.size() - 5);
    if (const auto p = n.find("  ("); p != std::string::npos) {
        n.resize(p); // "  (12)": the child count
    }
    return n;
}

} // namespace

void addSceneTests(std::vector<TestDef>& out) {
    out.push_back(T("scene.outline-select", "scene", "A click on an object in the Outline selects it and the Inspector shows it")
                      .screen("Inspect > Outline, Inspector")
                      .component("Outline rows, selection")
                      .expect("after a click on an object's row it is THE selection, and Escape-free: the Inspector "
                              "names it")
                      .tag("smoke")
                      .step("project", needProject, 20.0)
                      .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
                      .frames("settle", 10)
                      .step("an object row", pickUniqueRow)
                      .step("click it", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
                      .frames("the store updates", 4)
                      .check("it is selected",
                             [](Driver& d) -> std::optional<std::string> {
                                 const std::string name = nodeName(d.vars["row"]);
                                 if (!d.store().workspace.project.selection.contains(name)) {
                                     return fmt::format("clicking \"{}\" in the Outline did not select it ({} selected)",
                                                        name, d.store().workspace.project.selection.size());
                                 }
                                 return std::nullopt;
                             })
                      .check("the Inspector names it",
                             [](Driver& d) -> std::optional<std::string> {
                                 const std::string name = nodeName(d.vars["row"]);
                                 for (const Item& it : d.items().items()) {
                                     if (ui::e2e::windowMatches(it.window, it.rootWindow, "###inspect.inspector") &&
                                         it.label.find(name) != std::string::npos) {
                                         return std::nullopt;
                                     }
                                 }
                                 // Text is not an item; the store's subject is what the Inspector draws.
                                 const auto& s = d.store().workspace.project.subject;
                                 if (s.kind == ui::studio::InspectedSubject::Kind::Scene && s.ref.name == name) {
                                     return std::nullopt;
                                 }
                                 return fmt::format("the Inspector is not on \"{}\"", name);
                             })
                      .capture("scene-outline-select")
                      .take());

    out.push_back(T("scene.outline-context-menu", "scene", "Right-click on an object opens its menu; Escape closes it")
                      .screen("Inspect > Outline")
                      .component("object row context menu")
                      .expect("the menu offers Inspect, Frame and Copy name, inside the window; Escape closes it; "
                              "Inspect selects the object")
                      .step("project", needProject, 20.0)
                      .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
                      .frames("settle", 10)
                      .step("an object row", pickUniqueRow)
                      .step("right-click it", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"]), 1); })
                      .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "the context menu", 3.0)
                      .check("it offers Inspect, Frame, Copy name",
                             [](Driver& d) -> std::optional<std::string> {
                                 for (const char* item : {"Inspect", "Frame", "Copy name"}) {
                                     if (!d.present(exactly("##Popup_", item))) {
                                         return fmt::format("the object's menu has no \"{}\"", item);
                                     }
                                 }
                                 return std::nullopt;
                             })
                      .capture("scene-outline-menu")
                      .key("Escape", "Escape")
                      .waitFor("closed", [](Driver& d) { return d.openPopups().empty(); }, "the menu to close", 3.0)
                      .step("right-click again", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"]), 1); })
                      .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "the context menu", 3.0)
                      .click("Inspect", exactly("##Popup_", "Inspect"))
                      .waitFor("closed", [](Driver& d) { return d.openPopups().empty(); }, "the menu to close", 3.0)
                      .check("Inspect selected it",
                             [](Driver& d) -> std::optional<std::string> {
                                 const std::string name = nodeName(d.vars["row"]);
                                 if (!d.store().workspace.project.selection.contains(name)) {
                                     return fmt::format("Inspect on \"{}\" did not select it", name);
                                 }
                                 return std::nullopt;
                             })
                      .take());

    out.push_back(
        T("scene.camera-add-undo-redo-delete", "scene", "Add a camera, undo, redo, then delete it from its menu")
            .screen("Inspect > Outline > Cameras")
            .component("Cameras context menu, Edit > Undo/Redo, camera menu Delete")
            .expect("Add Camera at the Viewpoint adds one camera row; Cmd+Z removes it; Cmd+Shift+Z brings it back; "
                    "its menu's Delete removes it; the project is dirty after the edits")
            .tag("smoke")
            .tag("undo")
            .step("project", needProject, 20.0)
            .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .frames("settle", 10)
            .step("count",
                  [](Driver& d) {
                      d.setNum("cams", cameraRows(d));
                      return StepResult::done(fmt::format("{} camera row(s)", cameraRows(d)));
                  })
            .step("right-click Cameras", [](Driver& d) { return d.click(partOfId(kOutline, "###cameras"), 1); })
            .waitFor("the menu", [](Driver& d) { return !d.openPopups().empty(); }, "the Cameras menu", 3.0)
            .click("Add Camera at the Viewpoint", in("##Popup_", "Add Camera at the Viewpoint"))
            .waitFor("one more camera", [](Driver& d) { return cameraRows(d) == static_cast<int>(d.num("cams")) + 1; },
                     "a new camera row", 5.0)
            .check("dirty", [](Driver& d) -> std::optional<std::string> {
                if (!d.store().session.dirty()) {
                    return std::string("adding a camera did not mark the project edited");
                }
                return std::nullopt;
            })
            .key("Cmd+Z", "Cmd+Z")
            .waitFor("undone", [](Driver& d) { return cameraRows(d) == static_cast<int>(d.num("cams")); },
                     "Undo to remove the camera", 5.0)
            .key("Cmd+Shift+Z", "Cmd+Shift+Z")
            .waitFor("redone", [](Driver& d) { return cameraRows(d) == static_cast<int>(d.num("cams")) + 1; },
                     "Redo to bring the camera back", 5.0)
            .step("open the Cameras list",
                  [](Driver& d) {
                      for (const Item& it : d.items().items()) {
                          if (ui::e2e::windowMatches(it.window, it.rootWindow, kOutline) &&
                              it.label.find("##camera") != std::string::npos && it.label.find("###cameras") == std::string::npos) {
                              return StepResult::done();
                          }
                      }
                      return d.click(partOfId(kOutline, "###cameras"));
                  })
            .frames("open", 4)
            .step("the new camera's row",
                  [](Driver& d) {
                      // The last camera row is the one just added.
                      std::string last;
                      for (const Item& it : d.items().items()) {
                          if (ui::e2e::windowMatches(it.window, it.rootWindow, kOutline) &&
                              it.label.find("##camera") != std::string::npos &&
                              it.label.find("###cameras") == std::string::npos) {
                              last = it.label;
                          }
                      }
                      if (last.empty()) {
                          return StepResult::fail("no camera row");
                      }
                      d.vars["cam"] = last;
                      return StepResult::done(last);
                  })
            .step("right-click it", [](Driver& d) { return d.click(byId(kOutline, d.vars["cam"]), 1); })
            .waitFor("its menu", [](Driver& d) { return !d.openPopups().empty(); }, "the camera's menu", 3.0)
            .click("Delete", exactly("##Popup_", "Delete"))
            .waitFor("deleted", [](Driver& d) { return cameraRows(d) == static_cast<int>(d.num("cams")); },
                     "the camera to be deleted", 5.0)
            .check("no error logged", noErrorsLogged)
            .take());
}

} // namespace avgen::app::e2e
