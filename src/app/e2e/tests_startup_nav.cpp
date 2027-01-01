// Studio E2E: A. application startup and B. navigation (ADR-2690).

#include "app/e2e/tests_common.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <cstdlib>
#include <fstream>

namespace avgen::app::e2e {

void addStartupTests(std::vector<TestDef>& out) {
    out.push_back(T("startup.package", "startup", "A package double clicked in Finder while AV Gen is not running opens")
                      .handed()
                      .screen("Home, Overview")
                      .component("the open request from macOS")
                      .expect("the project opens although the request comes before Studio's first frame, and nothing says it could not")
                      .waitFor("it opens", [](Driver& d) { return d.projectOpen(); }, "the project in the package", 30.0)
                      .check("the one that was double clicked, and no complaint",
                             [](Driver& d) -> std::optional<std::string> {
                                 if (d.projectFile().parent_path().filename() != "Handed.avgen") {
                                     return "the open project is " + d.projectFile().string();
                                 }
                                 for (const auto& n : d.store().notifications.history) {
                                     if (n.title.find("Couldn't open") != std::string::npos) {
                                         return "Studio said: " + n.title;
                                     }
                                 }
                                 return std::nullopt;
                             })
                      .take());

    // The runner saves the theme the Mac is not on for this Studio: following the system would show the other one.
    out.push_back(T("startup.saved-theme", "startup", "The saved theme is the one drawn from the start")
                      .handed()
                      .screen("Overview")
                      .component("Settings, Appearance")
                      .expect("the window's ground is light when Light is saved and dark when Dark is, whatever macOS is on")
                      .check("the theme",
                             [](Driver&) -> std::optional<std::string> {
                                 const char* prefs = std::getenv("AVGEN_PREFS_DIR");
                                 std::ifstream in(std::filesystem::path(prefs != nullptr ? prefs : "") / "settings.json");
                                 const auto doc = nlohmann::json::parse(in, nullptr, false);
                                 const auto saved = nlohmann::json::json_pointer("/general/appearance");
                                 if (doc.is_discarded() || !doc.contains(saved)) {
                                     return "the run saved no theme";
                                 }
                                 const std::string name = doc.at(saved).get<std::string>();
                                 const bool light = ImGui::GetStyle().Colors[ImGuiCol_WindowBg].x > 0.5f;
                                 if (light != (name == "Light")) {
                                     return fmt::format("{} is saved and the window is drawn {}", name, light ? "light" : "dark");
                                 }
                                 return std::nullopt;
                             })
                      .take());

    // Launched with no project: Home, the bars, nothing in the way.
    out.push_back(T("startup.home", "startup", "Studio launches to Home with its bars and no dialog")
                      .home()
                      .screen("Home")
                      .component("Home, menu bar, project bar")
                      .expect("Home is shown with New Project, Open and Continue Without a Project; the menu bar has File, "
                              "Edit, View and Help; nothing is open over it")
                      .tag("smoke")
                      .waitFor("Home is shown", [](Driver& d) { return d.workspace() == "home" && d.windowOpen(kHome); },
                               "Home", 30.0)
                      .check("the window has a size",
                             [](Driver& d) -> std::optional<std::string> {
                                 if (d.windowWidth() < 400.0f || d.windowHeight() < 300.0f) {
                                     return fmt::format("the window is {:.0f}x{:.0f}", d.windowWidth(), d.windowHeight());
                                 }
                                 return std::nullopt;
                             })
                      .check("no dialog or popup", nothingOpen)
                      .check("the menu bar",
                             [](Driver& d) -> std::optional<std::string> {
                                 for (const char* m : {"File", "Edit", "View", "Help"}) {
                                     if (!d.present(exactly(kMenuBar, m))) {
                                         return fmt::format("the menu bar has no {} (there: {})", m, d.items().near(kMenuBar));
                                     }
                                 }
                                 return std::nullopt;
                             })
                      .check("Home's actions",
                             [](Driver& d) -> std::optional<std::string> {
                                 for (const char* b : {"New Project...", "Open...", "Continue Without a Project"}) {
                                     const Item* it = d.find(exactly(kHome, b));
                                     if (it == nullptr) {
                                         return fmt::format("Home has no \"{}\" (there: {})", b, d.items().near(kHome));
                                     }
                                     if (it->disabled) {
                                         return fmt::format("\"{}\" is disabled at launch", b);
                                     }
                                 }
                                 return std::nullopt;
                             })
                      .check("the workspace switcher waits for a project",
                             [](Driver& d) -> std::optional<std::string> {
                                 // Every development workspace needs a project; at Home the switcher's buttons are there
                                 // and disabled, or not shown.
                                 for (const WorkspaceName& w : switcherWorkspaces()) {
                                     if (std::string(w.key) == "advanced") {
                                         continue;
                                     }
                                     const Item* it = d.find(in(kProjectBar, w.label));
                                     if (it != nullptr && !it->disabled) {
                                         return fmt::format("\"{}\" is enabled with no project open", w.label);
                                     }
                                 }
                                 return std::nullopt;
                             })
                      .capture("startup-home")
                      .take());

    out.push_back(T("startup.responsive", "startup", "Home answers the pointer at a steady frame rate")
                      .home()
                      .screen("Home")
                      .component("Home buttons")
                      .expect("hovering each of Home's buttons hovers it, and the frame rate stays above 20 fps")
                      .tag("smoke")
                      .hover("hover New Project", exactly(kHome, "New Project..."))
                      .hover("hover Open", exactly(kHome, "Open..."))
                      .hover("hover Continue Without", exactly(kHome, "Continue Without a Project"))
                      .check("frame rate",
                             [](Driver& d) -> std::optional<std::string> {
                                 const float fps = ImGui::GetIO().Framerate;
                                 d.timing("Home idle frame", 1000.0 / std::max(fps, 0.1f), 1, 50.0);
                                 if (fps < 20.0f) {
                                     return fmt::format("{:.1f} fps on Home", fps);
                                 }
                                 return std::nullopt;
                             })
                      .take());

    out.push_back(T("startup.no-errors", "startup", "No error is logged while Studio starts and idles")
                      .home()
                      .screen("Home")
                      .expect("no [error] line in the log during the first tests")
                      .tag("smoke")
                      .frames("idle", 30)
                      .check("log", noErrorsLogged)
                      .take());

    out.push_back(T("startup.help-tooltip", "startup", "Continue Without a Project explains itself on hover")
                      .home()
                      .screen("Home")
                      .component("Continue Without a Project")
                      .expect("a tooltip appears after the hover delay, inside the window")
                      .hover("hover", exactly(kHome, "Continue Without a Project"))
                      .waitFor("a tooltip",
                               [](Driver& d) {
                                   ImGuiContext* g = ImGui::GetCurrentContext();
                                   for (ImGuiWindow* w : g->Windows) {
                                       if (w->WasActive && (w->Flags & ImGuiWindowFlags_Tooltip) != 0) {
                                           return true;
                                       }
                                   }
                                   (void)d;
                                   return false;
                               },
                               "the tooltip", 3.0)
                      .check("inside the window",
                             [](Driver& d) -> std::optional<std::string> {
                                 ImGuiContext* g = ImGui::GetCurrentContext();
                                 for (ImGuiWindow* w : g->Windows) {
                                     if (w->WasActive && (w->Flags & ImGuiWindowFlags_Tooltip) != 0) {
                                         if (w->Pos.x < -1.0f || w->Pos.y < -1.0f || w->Pos.x + w->Size.x > d.windowWidth() + 1.0f ||
                                             w->Pos.y + w->Size.y > d.windowHeight() + 1.0f) {
                                             return fmt::format("the tooltip at ({:.0f},{:.0f}) {:.0f}x{:.0f} leaves the "
                                                                "{:.0f}x{:.0f} window",
                                                                w->Pos.x, w->Pos.y, w->Size.x, w->Size.y, d.windowWidth(),
                                                                d.windowHeight());
                                         }
                                     }
                                 }
                                 return std::nullopt;
                             })
                      .capture("startup-tooltip")
                      .take());
}

void addNavTests(std::vector<TestDef>& out) {
    {
        T t("nav.switcher", "nav", "Every workspace in the switcher opens and the switcher follows it");
        t.screen("All workspaces").component("Workspace switcher").tag("smoke");
        t.expect("clicking each workspace makes it current within a few frames; its panels appear");
        t.step("project", needProject, 20.0);
        for (const WorkspaceName& w : switcherWorkspaces()) {
            const std::string label = w.label;
            const std::string key = w.key;
            t.timed("switch to " + label, [label, key](Driver& d) { return goToWorkspace(d, label, key); }, 250.0);
            t.check(label + " is current and nothing is left open", [key](Driver& d) -> std::optional<std::string> {
                if (d.workspace() != key) {
                    return "the workspace is " + d.workspace();
                }
                return nothingOpen(d);
            });
            t.capture("nav-" + key);
        }
        out.push_back(t.take());
    }
    {
        T t("nav.shortcuts", "nav", "Cmd+1..6 switch workspaces");
        t.screen("All workspaces").component("Keyboard shortcuts").tag("smoke");
        t.expect("each Cmd+digit makes its workspace current");
        t.step("project", needProject, 20.0);
        for (const WorkspaceName& w : switcherWorkspaces()) {
            const std::string key = w.key;
            const std::string chord = std::string("Cmd+") + w.digit;
            t.key("press " + chord, chord);
            t.waitFor(key + " is current", [key](Driver& d) { return d.workspace() == key; }, "the " + key + " workspace", 3.0);
        }
        out.push_back(t.take());
    }
    {
        T t("nav.rapid", "nav", "Rapid switching ends in the last workspace clicked, with nothing stuck");
        t.screen("All workspaces").component("Workspace switcher").tag("edge");
        t.expect("twenty quick clicks across the switcher leave Studio in the last one clicked, no popup, no error");
        t.step("project", needProject, 20.0);
        for (int round = 0; round < 3; ++round) {
            for (const WorkspaceName& w : switcherWorkspaces()) {
                t.click(std::string("click ") + w.label, in(kProjectBar, w.label));
            }
        }
        t.click("click Inspect last", in(kProjectBar, "Inspect"));
        t.waitFor("Inspect is current", [](Driver& d) { return d.workspace() == "inspect"; }, "inspect", 3.0);
        t.check("nothing open", nothingOpen);
        t.check("log", noErrorsLogged);
        out.push_back(t.take());
    }
    {
        T t("nav.return", "nav", "Returning to a workspace shows it as it was left");
        t.screen("Create, Render").component("Workspace switcher").tag("smoke");
        t.expect("Render, then Create, then Render again: Render is current again with the same panels");
        t.step("project", needProject, 20.0);
        t.step("to Render", [](Driver& d) { return goToWorkspace(d, "Render", "render"); });
        t.step("remember Render's windows", [](Driver& d) {
            d.vars["count"] = std::to_string(d.items().findAll(Query{"", "", false, false, 0, true}).size());
            int windows = 0;
            for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
                windows += w->WasActive && !w->Hidden && (w->Flags & ImGuiWindowFlags_ChildWindow) == 0 ? 1 : 0;
            }
            d.setNum("windows", windows);
            return StepResult::done();
        });
        t.step("to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); });
        t.step("back to Render", [](Driver& d) { return goToWorkspace(d, "Render", "render"); });
        t.frames("settle", 5);
        t.check("the same windows", [](Driver& d) -> std::optional<std::string> {
            int windows = 0;
            for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
                windows += w->WasActive && !w->Hidden && (w->Flags & ImGuiWindowFlags_ChildWindow) == 0 ? 1 : 0;
            }
            if (windows != static_cast<int>(d.num("windows"))) {
                return fmt::format("Render had {} top-level windows, and {} after coming back", d.num("windows"), windows);
            }
            return std::nullopt;
        });
        out.push_back(t.take());
    }
    {
        T t("nav.palette", "nav", "Go to (Cmd+K) finds a workspace by name and goes there");
        t.screen("Go to palette").component("Go to...").tag("smoke");
        t.expect("Cmd+K opens Go to with the text field focused; typing Render and Enter switches to Render and closes it");
        t.step("project", needProject, 20.0);
        t.step("start in Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); });
        t.timed("Cmd+K", [](Driver& d) { return d.key("Cmd+K"); }, 200.0);
        t.waitFor("the palette is open", [](Driver& d) { return !d.openPopups().empty(); }, "the palette", 2.0);
        t.check("its field has the keyboard", [](Driver& d) -> std::optional<std::string> {
            if (!ImGui::GetIO().WantTextInput) {
                return std::string("the palette opened without its text field focused");
            }
            return std::nullopt;
        });
        t.capture("nav-palette");
        t.step("type Render", [](Driver& d) { return d.typeText("Render"); });
        t.key("Enter", "Enter");
        t.waitFor("Render is current", [](Driver& d) { return d.workspace() == "render"; }, "render", 3.0);
        t.waitFor("the palette closed", [](Driver& d) { return d.openPopups().empty(); }, "the palette to close", 2.0);
        out.push_back(t.take());
    }
    {
        T t("nav.palette-escape", "nav", "Escape closes Go to without doing anything");
        t.screen("Go to palette").component("Go to...").tag("smoke");
        t.expect("Cmd+K then Escape: the palette closes and the workspace is unchanged");
        t.step("project", needProject, 20.0);
        t.step("start in Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); });
        t.click("Go to... button", in(kProjectBar, "Go to..."));
        t.waitFor("the palette is open", [](Driver& d) { return !d.openPopups().empty(); }, "the palette", 2.0);
        t.key("Escape", "Escape");
        t.waitFor("closed", [](Driver& d) { return d.openPopups().empty(); }, "the palette to close", 2.0);
        t.check("still in Inspect", [](Driver& d) -> std::optional<std::string> {
            if (d.workspace() != "inspect") {
                return "the workspace changed to " + d.workspace();
            }
            return std::nullopt;
        });
        out.push_back(t.take());
    }
    {
        T t("nav.menu-workspaces", "nav", "View menu's workspace items switch workspaces");
        t.screen("Menu bar").component("View menu").tag("smoke");
        t.expect("View > Render goes to Render; View > Inspect goes to Inspect");
        t.step("project", needProject, 20.0);
        t.step("View > Render", [](Driver& d) { return openMenuItem(d, "View", "Render"); });
        t.waitFor("Render is current", [](Driver& d) { return d.workspace() == "render"; }, "render", 3.0);
        t.step("View > Inspect", [](Driver& d) { return openMenuItem(d, "View", "Inspect"); });
        t.waitFor("Inspect is current", [](Driver& d) { return d.workspace() == "inspect"; }, "inspect", 3.0);
        out.push_back(t.take());
    }
}

} // namespace avgen::app::e2e
