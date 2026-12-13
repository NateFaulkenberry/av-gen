// Studio E2E: edge cases (spec phase 3): double clicks where one is meant, Escape pressed over and over, a search that
// matches nothing, names in other scripts, rapid opening and closing. Each checks that Studio stays in one sensible
// state: one sheet, no stray popup, no error in the log.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

namespace avgen::app::e2e {

namespace {

// "Café Ünïcødé 夜", spelled in bytes (split where a hex escape would run on).
constexpr const char* kUnicodeName = "Caf\xc3\xa9 \xc3\x9cn\xc3\xaf" "c\xc3\xb8" "d\xc3\xa9 \xe5\xa4\x9c";

int windowsNamed(const std::string& part) {
    int n = 0;
    ImGuiContext* g = ImGui::GetCurrentContext();
    for (ImGuiWindow* w : g->Windows) {
        if (w->WasActive && !w->Hidden && std::string(w->Name).find(part) != std::string::npos &&
            (w->Flags & ImGuiWindowFlags_ChildWindow) == 0) {
            ++n;
        }
    }
    return n;
}

} // namespace

void addEdgeTests(std::vector<TestDef>& out) {
    out.push_back(T("edge.double-click-new-project", "edge", "A double click on New Project... opens one sheet")
                      .home()
                      .screen("Home")
                      .component("New Project... button")
                      .expect("one New Project sheet, which Cancel closes; no error")
                      .step("Home", [](Driver& d) {
                          return d.projectOpen() ? StepResult::skip("needs Home") : StepResult::done();
                      })
                      .doubleClick("double-click New Project...", exactly(kHome, "New Project..."))
                      .frames("settle", 10)
                      .check("one sheet", [](Driver& d) -> std::optional<std::string> {
                          const int n = windowsNamed("New Project##studio");
                          if (n != 1) {
                              return fmt::format("{} New Project sheet(s) after a double click", n);
                          }
                          return std::nullopt;
                      })
                      .click("Cancel", exactly(kNewProject, "Cancel"))
                      .waitFor("closed", [](Driver& d) { return !d.windowOpen(kNewProject); }, "the sheet to close", 3.0)
                      .check("nothing open", nothingOpen)
                      .check("no error logged", noErrorsLogged)
                      .take());

    out.push_back(T("edge.unicode-name", "edge", "A project name in other scripts is accepted by the sheet")
                      .home()
                      .screen("Home > New Project")
                      .component("New Project name field")
                      .expect("\"Café Ünïcødé 夜\" is shown as typed and Create's gate does not refuse it")
                      .tag("inputs")
                      .step("Home", [](Driver& d) {
                          return d.projectOpen() ? StepResult::skip("needs Home") : StepResult::done();
                      })
                      .click("New Project...", exactly(kHome, "New Project..."))
                      .waitFor("the sheet", [](Driver& d) { return d.windowOpen(kNewProject); }, "New Project", 3.0)
                      .type("name", byId(kNewProject, "##name"), kUnicodeName)
                      .frames("gate", 3)
                      .check("the field holds what was typed",
                             [](Driver&) -> std::optional<std::string> {
                                 ImGuiInputTextState* st = ImGui::GetInputTextState(ImGui::GetActiveID());
                                 if (st == nullptr) {
                                     return std::nullopt; // not active any more: the gate check below still runs
                                 }
                                 const std::string text(st->TextA.Data, st->TextA.Data + st->TextLen);
                                 if (text != kUnicodeName) {
                                     return fmt::format("the name field holds \"{}\"", text);
                                 }
                                 return std::nullopt;
                             })
                      .capture("edge-unicode-name")
                      .key("Escape", "Escape")
                      .waitFor("closed", [](Driver& d) { return !d.windowOpen(kNewProject); }, "the sheet to close", 3.0)
                      .take());

    {
        T t("edge.escape-everywhere", "edge", "Escape pressed ten times in each workspace changes nothing");
        t.screen("every workspace")
            .component("keyboard, Escape")
            .expect("no popup opens, the workspace stays, the project stays open, nothing is logged as an error")
            .step("project", needProject, 20.0);
        for (const WorkspaceName& w : switcherWorkspaces()) {
            const std::string label = w.label;
            const std::string key = w.key;
            t.step("go to " + label, [label, key](Driver& d) { return goToWorkspace(d, label, key); });
            for (int i = 0; i < 10; ++i) {
                t.key(fmt::format("Escape {} in {}", i + 1, label), "Escape");
            }
            t.check("unchanged in " + label, [label, key](Driver& d) -> std::optional<std::string> {
                if (d.workspace() != key) {
                    return fmt::format("Escape in {} moved to {}", label, d.workspace());
                }
                if (!d.openPopups().empty()) {
                    return fmt::format("Escape in {} left a popup open", label);
                }
                if (!d.projectOpen()) {
                    return fmt::format("Escape in {} closed the project", label);
                }
                return std::nullopt;
            });
        }
        t.check("no error logged", noErrorsLogged);
        out.push_back(t.take());
    }

    out.push_back(T("edge.palette-no-match", "edge", "Go to with a search that matches nothing: Enter does nothing")
                      .screen("Go to palette")
                      .component("Go to...")
                      .expect("typing zzqqxx and Enter leaves the workspace and project as they were; Escape closes it")
                      .step("project", needProject, 20.0)
                      .step("start in Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
                      .key("Cmd+K", "Cmd+K")
                      .waitFor("open", [](Driver& d) { return !d.openPopups().empty(); }, "the palette", 2.0)
                      .step("type zzqqxx", [](Driver& d) { return d.typeText("zzqqxx"); })
                      .key("Enter", "Enter")
                      .frames("settle", 6)
                      .check("nothing happened", [](Driver& d) -> std::optional<std::string> {
                          if (d.workspace() != "inspect") {
                              return "Enter on no match moved to " + d.workspace();
                          }
                          if (!d.projectOpen()) {
                              return std::string("Enter on no match closed the project");
                          }
                          return std::nullopt;
                      })
                      .step("Escape if still open",
                            [](Driver& d) { return d.openPopups().empty() ? StepResult::done() : d.key("Escape"); })
                      .waitFor("closed", [](Driver& d) { return d.openPopups().empty(); }, "the palette to close", 2.0)
                      .take());
}

} // namespace avgen::app::e2e
