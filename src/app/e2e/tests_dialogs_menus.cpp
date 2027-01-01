// Studio E2E: E. menus and context menus, F. dialogs and modals (ADR-2690).

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "api/version.hpp"
#include "ui/shell/shell.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

namespace avgen::app::e2e {

namespace {

// The popup window a menu opened ("##Menu_00"), or null.
ImGuiWindow* openMenuWindow() {
    ImGuiContext* g = ImGui::GetCurrentContext();
    for (int i = g->OpenPopupStack.Size - 1; i >= 0; --i) {
        ImGuiWindow* w = g->OpenPopupStack[i].Window;
        if (w != nullptr && (w->Flags & ImGuiWindowFlags_ChildMenu) != 0) {
            return w;
        }
    }
    return nullptr;
}

// A popup inside the window: not cut by any edge of it.
std::optional<std::string> insideWindow(Driver& d, ImGuiWindow* w, const std::string& what) {
    if (w == nullptr) {
        return what + " is not open";
    }
    const float W = d.windowWidth();
    const float H = d.windowHeight();
    if (w->Pos.x < -0.5f || w->Pos.y < -0.5f || w->Pos.x + w->Size.x > W + 0.5f || w->Pos.y + w->Size.y > H + 0.5f) {
        return fmt::format("{} at ({:.0f},{:.0f}) {:.0f}x{:.0f} is cut by the {:.0f}x{:.0f} window", what, w->Pos.x, w->Pos.y,
                           w->Size.x, w->Size.y, W, H);
    }
    // And its rows fit across it.
    const auto cut = d.clipped(w->Name);
    if (!cut.empty()) {
        return fmt::format("{}: \"{}\" is cut off by {:.0f} points", what, cut.front().label, cut.front().hidden);
    }
    return std::nullopt;
}

} // namespace

void addMenuTests(std::vector<TestDef>& out) {
    for (const char* menu : {"File", "Edit", "Camera", "View", "Help"}) {
        const std::string m = menu;
        out.push_back(T("menus.menubar-" + m, "menus", "The " + m + " menu opens, fits, and closes")
                          .screen("Menu bar")
                          .component(m + " menu")
                          .expect("a click opens it below its title, inside the window with no row cut; Escape closes it; "
                                  "a click outside closes it")
                          .tag("smoke")
                          .step("project", needProject, 20.0)
                          .timed("open " + m, [m](Driver& d) { return d.click(exactly(kMenuBar, m)); }, 120.0)
                          .waitFor("open", [](Driver&) { return openMenuWindow() != nullptr; }, "the menu", 2.0)
                          .check("inside the window", [m](Driver& d) { return insideWindow(d, openMenuWindow(), m + " menu"); })
                          .check("under its title",
                                 [m](Driver& d) -> std::optional<std::string> {
                                     const Item* title = d.find(exactly(kMenuBar, m));
                                     ImGuiWindow* w = openMenuWindow();
                                     if (title == nullptr || w == nullptr) {
                                         return std::string("the title or the menu went away");
                                     }
                                     if (std::abs(w->Pos.y - title->rect.y1) > 8.0f ||
                                         w->Pos.x > title->rect.x1 || w->Pos.x + w->Size.x < title->rect.x0) {
                                         return fmt::format("the menu at ({:.0f},{:.0f}) is detached from its title at "
                                                            "({:.0f},{:.0f})",
                                                            w->Pos.x, w->Pos.y, title->rect.x0, title->rect.y1);
                                     }
                                     return std::nullopt;
                                 })
                          .capture("menus-" + m)
                          .key("Escape", "Escape")
                          .waitFor("closed by Escape", [](Driver&) { return openMenuWindow() == nullptr; }, "the menu to close", 2.0)
                          .click("open again", exactly(kMenuBar, m))
                          .waitFor("open", [](Driver&) { return openMenuWindow() != nullptr; }, "the menu", 2.0)
                          .step("click outside", [](Driver& d) { return d.clickAt(d.windowWidth() * 0.5f, d.windowHeight() * 0.6f); })
                          .waitFor("closed by a click outside", [](Driver&) { return openMenuWindow() == nullptr; },
                                   "the menu to close", 2.0)
                          .take());
    }
    out.push_back(T("menus.menubar-slide", "menus", "With one menu open, pointing at the next menu's title opens it")
                      .screen("Menu bar")
                      .component("Menu bar")
                      .expect("File open, the pointer onto Edit: Edit opens in File's place, one menu at a time")
                      .step("project", needProject, 20.0)
                      .click("open File", exactly(kMenuBar, "File"))
                      .step("move onto Edit (no press)",
                            [](Driver& d) {
                                // A menu title does not report hover while another menu is open (the open menu owns
                                // the pointer); what it does is open. So: move there, then check what opened.
                                if (d.phase() == 0) {
                                    const Item* e = d.find(exactly(kMenuBar, "Edit"));
                                    if (e == nullptr) {
                                        return StepResult::fail("no Edit on the menu bar");
                                    }
                                    d.setNum("x", e->centre().x);
                                    d.setNum("y", e->centre().y);
                                }
                                return d.moveTo(static_cast<float>(d.num("x")), static_cast<float>(d.num("y")));
                            })
                      .frames("settle", 6)
                      .check("only Edit is open",
                             [](Driver& d) -> std::optional<std::string> {
                                 int menus = 0;
                                 for (const std::string& p : d.openPopups()) {
                                     menus += p.find("##Menu_") != std::string::npos ? 1 : 0;
                                 }
                                 if (menus != 1) {
                                     return fmt::format("{} menus are open", menus);
                                 }
                                 if (!d.present(in("##Menu_", "Undo"))) {
                                     return std::string("the open menu is not Edit (no Undo in it)");
                                 }
                                 return std::nullopt;
                             })
                      .key("Escape", "Escape")
                      .take());
    out.push_back(T("menus.disabled-item", "menus", "A disabled menu item does nothing when clicked")
                      .screen("Menu bar")
                      .component("Edit > Redo with nothing to redo")
                      .expect("Redo is disabled with an empty redo stack; clicking it changes nothing and the history is as it was")
                      .step("project", needProject, 20.0)
                      .click("open Edit", exactly(kMenuBar, "Edit"))
                      .step("find a disabled item",
                            [](Driver& d) {
                                for (const Item& it : d.items().items()) {
                                    if (it.labelled && it.disabled && it.reachable() && it.window.find("##Menu_") != std::string::npos &&
                                        !it.shown().empty()) {
                                        d.vars["label"] = it.label;
                                        return StepResult::done("\"" + it.shown() + "\"");
                                    }
                                }
                                return StepResult::skip("every item in Edit is enabled now");
                            })
                      .step("click it",
                            [](Driver& d) {
                                d.setNum("rev", static_cast<double>(d.store().session.revisions.project));
                                Query q;
                                q.window = "##Menu_";
                                q.label = d.vars["label"];
                                q.fullLabel = true;
                                q.exact = true;
                                return d.click(q, 0, 1, false);
                            })
                      .check("nothing changed",
                             [](Driver& d) -> std::optional<std::string> {
                                 if (static_cast<double>(d.store().session.revisions.project) != d.num("rev")) {
                                     return std::string("the project changed");
                                 }
                                 return std::nullopt;
                             })
                      .step("close", [](Driver& d) {
                          return d.openPopups().empty() ? StepResult::done() : d.key("Escape");
                      })
                      .take());
}

void addDialogTests(std::vector<TestDef>& out) {
    out.push_back(T("dialogs.new-project-cancel", "dialogs", "New Project opens with its fields, cancels cleanly")
                      .screen("New Project sheet")
                      .component("New Project")
                      .expect("File > New Project... opens the sheet with the Name field focused; Create waits for a "
                              "name and a location; Cancel closes it and nothing changes")
                      .tag("smoke")
                      .step("project", needProject, 20.0)
                      .timed("File > New Project...", [](Driver& d) { return openMenuItem(d, "File", "New Project"); }, 200.0)
                      .waitFor("the sheet", [](Driver& d) { return d.windowOpen(kNewProject); }, "New Project", 3.0)
                      .check("Name has the keyboard",
                             [](Driver&) -> std::optional<std::string> {
                                 if (!ImGui::GetIO().WantTextInput) {
                                     return std::string("the Name field is not focused when the sheet opens");
                                 }
                                 return std::nullopt;
                             })
                      .check("Create waits for a name and a location",
                             [](Driver& d) -> std::optional<std::string> {
                                 const Item* create = d.find(exactly(kNewProject, "Create"));
                                 if (create == nullptr) {
                                     return "no Create button; there: " + d.items().near(kNewProject);
                                 }
                                 if (!create->disabled) {
                                     return std::string("Create is enabled with no name");
                                 }
                                 return std::nullopt;
                             })
                      .check("nothing behind it is clickable", [](Driver& d) -> std::optional<std::string> {
                          if (!d.anyModal()) {
                              return std::string("the sheet is not modal");
                          }
                          return std::nullopt;
                      })
                      .capture("dialogs-new-project")
                      .click("Cancel", exactly(kNewProject, "Cancel"))
                      .waitFor("closed", [](Driver& d) { return !d.windowOpen(kNewProject); }, "the sheet to close", 3.0)
                      .check("no modal left", [](Driver& d) -> std::optional<std::string> {
                          if (d.anyModal() || d.shell().modals().any()) {
                              return std::string("a modal is still registered after Cancel (an invisible backdrop)");
                          }
                          return nothingOpen(d);
                      })
                      .take());

    out.push_back(T("dialogs.new-project-escape", "dialogs", "Escape cancels New Project")
                      .screen("New Project sheet")
                      .component("New Project")
                      .expect("Escape closes the sheet as Cancel does")
                      .tag("smoke")
                      .step("project", needProject, 20.0)
                      .step("File > New Project...", [](Driver& d) { return openMenuItem(d, "File", "New Project"); })
                      .waitFor("the sheet", [](Driver& d) { return d.windowOpen(kNewProject); }, "New Project", 3.0)
                      .step("click a blank part of the sheet (so Escape is not the field's)",
                            [](Driver& d) {
                                ImGuiWindow* w = ImGui::FindWindowByName(kNewProject);
                                if (w == nullptr) {
                                    return StepResult::fail("the sheet's window is not found by name");
                                }
                                return d.clickAt(w->Pos.x + w->Size.x - 12.0f, w->Pos.y + w->Size.y - 6.0f);
                            })
                      .key("Escape", "Escape")
                      .step("Escape again if the first one only left the field",
                            [](Driver& d) { return d.windowOpen(kNewProject) ? d.key("Escape") : StepResult::done(); })
                      .waitFor("closed", [](Driver& d) { return !d.windowOpen(kNewProject); }, "the sheet to close", 3.0)
                      .check("nothing left", nothingOpen)
                      .take());

    out.push_back(T("dialogs.modal-blocks-page", "dialogs", "With a dialog up, the page behind it takes no clicks")
                      .screen("New Project sheet over a workspace")
                      .component("Modal backdrop")
                      .expect("the workspace switcher behind New Project is not hovered and a click on it does not switch")
                      .step("project", needProject, 20.0)
                      .step("start in Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
                      .step("File > New Project...", [](Driver& d) { return openMenuItem(d, "File", "New Project"); })
                      .waitFor("the sheet", [](Driver& d) { return d.windowOpen(kNewProject); }, "New Project", 3.0)
                      .step("click Render behind it",
                            [](Driver& d) {
                                // The click is meant to be blocked: no hover check, then the workspace must not change.
                                return d.click(in(kProjectBar, "Render"), 0, 1, false);
                            })
                      .check("still Inspect, sheet still up",
                             [](Driver& d) -> std::optional<std::string> {
                                 if (d.workspace() != "inspect") {
                                     return "a click behind the dialog switched the workspace to " + d.workspace();
                                 }
                                 if (!d.windowOpen(kNewProject)) {
                                     return std::string("the click outside closed the sheet");
                                 }
                                 return std::nullopt;
                             })
                      .click("Cancel", exactly(kNewProject, "Cancel"))
                      .waitFor("closed", [](Driver& d) { return !d.windowOpen(kNewProject); }, "the sheet to close", 3.0)
                      .take());

    {
        T t("dialogs.repeat", "dialogs", "Opening and closing New Project ten times leaves nothing behind");
        t.screen("New Project sheet").component("New Project").tag("edge");
        t.expect("ten open/Cancel cycles: the sheet opens each time, closes each time, and the page then takes clicks");
        t.step("project", needProject, 20.0);
        for (int i = 0; i < 10; ++i) {
            t.step(fmt::format("open #{}", i + 1), [](Driver& d) { return openMenuItem(d, "File", "New Project"); });
            t.waitFor(fmt::format("up #{}", i + 1), [](Driver& d) { return d.windowOpen(kNewProject); }, "New Project", 3.0);
            t.click(fmt::format("Cancel #{}", i + 1), exactly(kNewProject, "Cancel"));
            t.waitFor(fmt::format("down #{}", i + 1), [](Driver& d) { return !d.windowOpen(kNewProject); }, "closed", 3.0);
        }
        t.step("the page takes a click again", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); });
        t.check("nothing left", nothingOpen);
        out.push_back(t.take());
    }

    out.push_back(T("dialogs.settings", "dialogs", "Settings opens from Cmd+, over any workspace and closes")
                      .screen("Settings")
                      .component("Settings window")
                      .expect("Cmd+, shows Settings in front, focused, inside the window; Cmd+, again or its close box hides it")
                      .tag("smoke")
                      .step("project", needProject, 20.0)
                      .step("in Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
                      .timed("Cmd+,", [](Driver& d) { return d.key("Cmd+,"); }, 200.0)
                      .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
                      .check("in front",
                             [](Driver& d) -> std::optional<std::string> {
                                 const std::string top = d.topWindow();
                                 if (top.find("studio-settings") == std::string::npos) {
                                     return "Settings opened behind \"" + top + "\"";
                                 }
                                 return std::nullopt;
                             })
                      .click("go to Rendering", exactly(kSettings, "Rendering"))
                      .check("Rendering fits",
                             [](Driver& d) {
                                 return insideWindow(d, ImGui::FindWindowByName("Settings###studio-settings"), "Rendering");
                             })
                      .capture("dialogs-settings-rendering")
                      .click("go to General", exactly(kSettings, "General"))
                      .check("General fits",
                             [](Driver& d) {
                                 return insideWindow(d, ImGui::FindWindowByName("Settings###studio-settings"), "General");
                             })
                      .capture("dialogs-settings")
                      .step("close it",
                            [](Driver& d) {
                                // Its title bar's close box, as a person closes a window.
                                ImGuiWindow* w = ImGui::FindWindowByName("Settings###studio-settings");
                                if (w == nullptr) {
                                    return StepResult::fail("Settings has no window");
                                }
                                // ImGui's close button is not a labelled item; it sits where ImGui puts it: the title bar's
                                // right end, inside the frame padding, one font-size square.
                                if (d.phase() == 0) {
                                    if ((w->Flags & ImGuiWindowFlags_NoTitleBar) != 0 || !w->HasCloseButton) {
                                        return StepResult::fail("Settings has no close box");
                                    }
                                    const ImGuiStyle& st = ImGui::GetStyle();
                                    const ImRect bar = w->TitleBarRect();
                                    const float sz = ImGui::GetFontSize();
                                    d.setNum("_closeX", bar.Max.x - st.FramePadding.x - sz * 0.5f);
                                    d.setNum("_closeY", bar.Min.y + st.FramePadding.y + sz * 0.5f);
                                }
                                const ImVec2 c(static_cast<float>(d.num("_closeX")), static_cast<float>(d.num("_closeY")));
                                return d.clickAt(c.x, c.y);
                            })
                      .waitFor("hidden", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 3.0)
                      .take());

    out.push_back(T("dialogs.about", "dialogs", "Help names the version; About shows it and copies it")
                      .screen("Help > About AV Gen")
                      .component("Help menu, About dialog")
                      .expect("the Help menu's About row ends in the version; clicking it opens a dialog that fits; Copy Details "
                              "puts the version on the clipboard; Close closes it")
                      .tag("smoke")
                      .step("project", needProject, 20.0)
                      .step("Help > About AV Gen <version>",
                            [](Driver& d) { return openMenuItem(d, "Help", "About AV Gen " + api::version().engine); })
                      .waitFor("About is shown", [](Driver& d) { return d.windowOpen("About AV Gen##about"); }, "About", 3.0)
                      .check("it fits", [](Driver& d) { return insideWindow(d, ImGui::FindWindowByName("About AV Gen##about"), "About"); })
                      .capture("dialogs-about")
                      .click("Copy details", exactly("About AV Gen##about", "Copy details"))
                      .check("the clipboard holds the version",
                             [](Driver&) -> std::optional<std::string> {
                                 const char* text = ImGui::GetClipboardText();
                                 const std::string want = "AV Gen " + api::version().engine + "\n";
                                 if (text == nullptr || !std::string(text).starts_with(want)) {
                                     return "the clipboard holds \"" + std::string(text != nullptr ? text : "") + "\"";
                                 }
                                 return std::nullopt;
                             })
                      .click("Close", exactly("About AV Gen##about", "Close"))
                      .waitFor("closed", [](Driver& d) { return !d.windowOpen("About AV Gen##about"); }, "About to close", 3.0)
                      .take());

    out.push_back(T("dialogs.whats-new", "dialogs", "Help > What's New opens and closes")
                      .screen("Help > What's New")
                      .component("Help menu, What's New dialog")
                      .expect("the dialog opens from the Help menu and fits; Close closes it")
                      .tag("smoke")
                      .step("project", needProject, 20.0)
                      .step("Help > What's New", [](Driver& d) { return openMenuItem(d, "Help", "What's New"); })
                      .waitFor("it is shown", [](Driver& d) { return d.windowOpen("What's New##whats-new"); }, "What's New", 3.0)
                      .check("it fits", [](Driver& d) { return insideWindow(d, ImGui::FindWindowByName("What's New##whats-new"), "What's New"); })
                      .capture("dialogs-whats-new")
                      .check("it keeps its width",
                             [](Driver&) -> std::optional<std::string> {
                                 const ImGuiWindow* w = ImGui::FindWindowByName("What's New##whats-new");
                                 return w != nullptr && w->Size.x >= 500.0f ? std::nullopt
                                                                            : std::optional<std::string>("it shrank to its narrowest line");
                             })
                      .click("Close", exactly("What's New##whats-new", "Close"))
                      .waitFor("closed", [](Driver& d) { return !d.windowOpen("What's New##whats-new"); }, "What's New to close", 3.0)
                      .take());

    // The suite runs a copy that never updates itself: the answer is the reason, and Restart to Update is not in the menu.
    out.push_back(T("dialogs.updates", "dialogs", "Help > Check for Updates answers with a notice")
                      .screen("Help > Check for Updates")
                      .component("Help menu, notice")
                      .expect("a notice says why this copy does not update itself")
                      .step("project", needProject, 20.0)
                      .step("Help > Check for Updates...", [](Driver& d) { return openMenuItem(d, "Help", "Check for Updates..."); })
                      .waitFor("the notice",
                               [](Driver& d) {
                                   const auto& all = d.store().notifications.history;
                                   return !all.empty() && all.back().title == "AV Gen does not update itself here" && !all.back().body.empty();
                               },
                               "the notice", 3.0)
                      .capture("dialogs-updates")
                      .take());

    out.push_back(T("dialogs.exit-asks", "dialogs", "File > Exit with unsaved work asks first; Cancel keeps AV Gen open")
                      .screen("Unsaved changes")
                      .component("File > Exit, unsaved-changes dialog")
                      .expect("after an edit, File > Exit asks; Cancel keeps the app and the edited project open")
                      .step("project", needProject, 20.0)
                      .step("make an edit",
                            [](Driver& d) {
                                std::string err;
                                (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 43.5}}, &err);
                                return err.empty() ? StepResult::done()
                                                   : StepResult::skip("could not make an edit to exit over: " + err);
                            })
                      .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the project to be dirty", 5.0)
                      .step("File > Exit", [](Driver& d) { return openMenuItem(d, "File", "Exit"); })
                      .waitFor("a question", [](Driver& d) { return d.anyModal(); }, "the unsaved-changes dialog", 5.0)
                      .step("Cancel",
                            [](Driver& d) {
                                Query q;
                                q.label = "Cancel";
                                q.exact = true;
                                return d.click(q);
                            })
                      .waitFor("closed", [](Driver& d) { return !d.anyModal(); }, "the dialog to close", 3.0)
                      .check("still open and edited",
                             [](Driver& d) -> std::optional<std::string> {
                                 if (!d.projectOpen() || !d.store().session.dirty()) {
                                     return std::string("Cancel lost the project or its edit");
                                 }
                                 return std::nullopt;
                             })
                      .take());

    out.push_back(T("dialogs.unsaved-prompt", "dialogs", "Closing an edited project asks first; Cancel keeps it open")
                      .screen("Unsaved changes")
                      .component("Close Project, unsaved-changes dialog")
                      .expect("after an edit, File > Close Project asks; Cancel keeps the project open and edited")
                      .step("project", needProject, 20.0)
                      .step("make an edit (Edit > a parameter, through the engine)",
                            [](Driver& d) {
                                std::string err;
                                (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 44.5}}, &err);
                                if (!err.empty()) {
                                    return StepResult::skip("could not make an edit to close over: " + err);
                                }
                                return StepResult::done();
                            })
                      .waitFor("dirty", [](Driver& d) { return d.store().session.dirty(); }, "the project to be dirty", 5.0)
                      .step("File > Close Project", [](Driver& d) { return openMenuItem(d, "File", "Close"); })
                      .waitFor("a question", [](Driver& d) { return d.anyModal(); }, "the unsaved-changes dialog", 3.0)
                      .capture("dialogs-unsaved")
                      .step("Cancel",
                            [](Driver& d) {
                                Query q;
                                q.label = "Cancel";
                                q.exact = true;
                                return d.click(q);
                            })
                      .waitFor("closed", [](Driver& d) { return !d.anyModal(); }, "the dialog to close", 3.0)
                      .check("still open and edited",
                             [](Driver& d) -> std::optional<std::string> {
                                 if (!d.projectOpen()) {
                                     return std::string("Cancel closed the project");
                                 }
                                 if (!d.store().session.dirty()) {
                                     return std::string("Cancel lost the edit");
                                 }
                                 return std::nullopt;
                             })
                      .take());
}

} // namespace avgen::app::e2e
