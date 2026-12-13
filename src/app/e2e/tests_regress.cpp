// Studio E2E: regression tests for defects the owner found by hand (ADR-2694). Each one is the interaction as the owner
// did it, through the pointer and keyboard, checked against what should have happened. A test marked knownDefect fails
// until the branch named merges; once it passes the run says UNEXPECTED PASS, and the mark comes off.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/inspect/inspect_workspace.hpp"
#include "ui/shell/shell.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <cstdlib>
#include <filesystem>

namespace avgen::app::e2e {

namespace {

// The front-most window that takes input, and whether a point inside `name` reaches it.
std::optional<std::string> windowOnTopAndClickable(Driver& d, const std::string& name) {
    ImGuiContext* g = ImGui::GetCurrentContext();
    ImGuiWindow* target = nullptr;
    for (ImGuiWindow* w : g->Windows) {
        if (w->WasActive && !w->Hidden && (w->Flags & ImGuiWindowFlags_ChildWindow) == 0 &&
            ui::e2e::windowMatches(w->Name, "", name)) {
            target = w;
        }
    }
    if (target == nullptr) {
        return fmt::format("no \"{}\" window is shown", name);
    }
    // Display order: nothing that takes input may be in front of it.
    const int at = g->Windows.index_from_ptr(g->Windows.find(target));
    for (int i = at + 1; i < g->Windows.Size; ++i) {
        ImGuiWindow* w = g->Windows[i];
        if (!w->WasActive || w->Hidden || (w->Flags & (ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_ChildWindow)) != 0 ||
            (w->Flags & ImGuiWindowFlags_NoInputs) != 0 || w->RootWindow == target) {
            continue;
        }
        const ImRect over(w->Pos.x, w->Pos.y, w->Pos.x + w->Size.x, w->Pos.y + w->Size.y);
        if (over.Overlaps(ImRect(target->Pos.x, target->Pos.y, target->Pos.x + target->Size.x, target->Pos.y + target->Size.y))) {
            return fmt::format("\"{}\" is drawn in front of \"{}\"", w->Name, target->Name);
        }
    }
    // A modal other than this one (or one it is nested in) blocks it.
    if (ImGuiWindow* modal = ImGui::GetTopMostPopupModal(); modal != nullptr && modal != target &&
                                                         !ImGui::IsWindowChildOf(target, modal, false, false)) {
        const int mi = g->Windows.index_from_ptr(g->Windows.find(modal));
        if (mi > at) {
            return fmt::format("the modal \"{}\" is above \"{}\" and blocks it", modal->Name, target->Name);
        }
    }
    return std::nullopt;
}

} // namespace

void addRegressTests(std::vector<TestDef>& out) {
    // 5. Settings opened from the New Project sheet was under the sheet, dimmed and unclickable (fixed, ADR-2661).
    out.push_back(
        T("regress.settings-over-new-project", "regress", "Settings opened over the New Project sheet is on top and usable")
            .home()
            .screen("Home > New Project")
            .component("Settings, New Project sheet")
            .expect("with New Project up, Settings (from the sheet, or Cmd+,) appears in front of it and takes clicks; "
                    "closing Settings returns to the sheet")
            .tag("smoke")
            .tag("regress")
            .step("Home", [](Driver& d) {
                return d.projectOpen() ? StepResult::skip("needs Home (run without --project)") : StepResult::done();
            })
            .click("New Project...", exactly(kHome, "New Project..."))
            .waitFor("the sheet is up", [](Driver& d) { return d.windowOpen(kNewProject); }, "New Project", 3.0)
            .key("Cmd+, (Settings)", "Cmd+,")
            .frames("let it open if it will", 6)
            .step("if Settings opened, it is on top",
                  [](Driver& d) {
                      if (!d.windowOpen(kSettings)) {
                          return StepResult::done("Cmd+, waits while the sheet is up (ADR-2664)");
                      }
                      if (auto p = windowOnTopAndClickable(d, kSettings)) {
                          return StepResult::fail("Cmd+, opened Settings behind the sheet: " + *p);
                      }
                      return StepResult::done("Cmd+, opened Settings on top");
                  })
            .step("open Settings as the sheet's link does",
                  [](Driver& d) {
                      if (!d.windowOpen(kSettings)) {
                          d.openSettingsFromSheet();
                      }
                      return StepResult::done();
                  })
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .check("Settings is in front", [](Driver& d) { return windowOnTopAndClickable(d, kSettings); })
            .capture("regress-settings-over-new-project")
            .hover("the pointer reaches a control inside Settings", exactly(kSettings, "Rendering"))
            .key("Escape closes Settings", "Escape")
            .waitFor("Settings closed", [](Driver& d) { return !d.windowOpen(kSettings); }, "Settings to close", 3.0)
            .check("the sheet is still up", [](Driver& d) -> std::optional<std::string> {
                if (!d.windowOpen(kNewProject)) {
                    return std::string("closing Settings closed the New Project sheet too");
                }
                return std::nullopt;
            })
            .click("Cancel the sheet", exactly(kNewProject, "Cancel"))
            .waitFor("the sheet closed", [](Driver& d) { return !d.windowOpen(kNewProject); }, "the sheet to close", 3.0)
            .take());

    // 1. Clicking the picture in Create's result viewer to pin a note did nothing: the stage's InvisibleButton becomes
    //    active on the press, so the notes' IsWindowHovered() check is false on exactly the frame the click lands.
    out.push_back(
        T("regress.notes-pin-click", "regress", "a click on the Create result viewer's picture opens a note there")
            .screen("Create > Results viewer")
            .component("result viewer, notes")
            .expect("with a still in the viewer, one left click on the picture opens the inline note field at that point")
            .tag("smoke")
            .tag("regress")
            .knownDefect("ui/114-review-panel")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("a still to review (render.capture into the project)",
                  [](Driver& d) {
                      std::string err;
                      const auto r = d.callTool("render.capture", {{"path", "renders/e2e-pin.png"},
                                                                   {"time", 1.0},
                                                                   {"history", "seek"},
                                                                   {"width", 480},
                                                                   {"height", 270}},
                                                &err);
                      if (!err.empty()) {
                          return StepResult::fail("render.capture refused: " + err);
                      }
                      return StepResult::done();
                  },
                  60.0)
            .waitFor("the viewer shows it as A",
                     [](Driver& d) { return d.create() != nullptr && !d.create()->viewer().state().a.empty(); },
                     "a result in the viewer (Results lists outputs again within 15 s)", 40.0)
            .frames("the picture loads", 30)
            .capture("regress-notes-pin-before")
            .click("click the picture", byId("###create.results", "##stage"))
            .frames("let the field open", 6)
            .check("the note field opened", [](Driver& d) -> std::optional<std::string> {
                if (d.create() != nullptr && d.create()->notes().composing()) {
                    return std::nullopt;
                }
                return std::string("a left click on the picture opened no note field (nothing happened)");
            })
            .key("Escape leaves the field", "Escape")
            .take());

    // 4. Render's form rows clipped when the panels were narrow (the window small, or the dock splitters pulled in).
    out.push_back(
        T("regress.render-narrow-rows", "regress", "Render's settings rows fit when the panel is pulled narrow")
            .screen("Render > Settings")
            .component("Render settings form rows")
            .expect("with the splitter between Settings and the panel beside it dragged 220 pt left, nothing in "
                    "Render's Settings is cut off at the panel's right edge")
            .tag("regress")
            .tag("layout")
            .knownDefect("ui/114-review-panel")
            .step("project", needProject, 20.0)
            .step("go to Render", [](Driver& d) { return goToWorkspace(d, "Render", "render"); })
            .frames("settle", 10)
            .step("drag the splitter left", [](Driver& d) { return dragDockRightEdge(d, "###render.settings", -220.0f); })
            .frames("relayout", 20)
            .check("the panel is narrower", [](Driver& d) -> std::optional<std::string> {
                std::string why;
                const ImGuiDockNode* node = panelDockNode("###render.settings", nullptr, &why);
                if (node == nullptr) {
                    return "Render > Settings is not docked: " + why;
                }
                if (node->Size.x < static_cast<float>(d.num("_dragW0")) - 100.0f) {
                    return std::nullopt;
                }
                return fmt::format("the splitter drag did not narrow Settings ({:.0f} pt, was {:.0f})", node->Size.x,
                                   d.num("_dragW0"));
            })
            .capture("regress-render-narrow")
            .check("no row is cut off", [](Driver& d) -> std::optional<std::string> {
                const auto cut = d.clipped("###render.settings");
                if (cut.empty()) {
                    return std::nullopt;
                }
                std::string list;
                for (std::size_t i = 0; i < cut.size() && i < 6; ++i) {
                    list += (i ? ", " : "") + fmt::format("\"{}\"", cut[i].label);
                }
                return fmt::format("{} control(s) in Render > Settings run past the panel's edge: {}", cut.size(), list);
            })
            .cleanup("View > Reset This Workspace",
                     [](Driver& d) { return openMenuItem(d, "View", "Reset This Workspace"); })
            .cleanup("relayout", [](Driver& d) { return d.wait(20); })
            .take());

    // Found by this suite: a window made larger and then smaller again drew one frame laid out for the larger window
    // into the smaller swapchain image. The UI pass's scissors fell outside the image, the command buffer was invalid,
    // and the GPU errors it raised were charged to the next Render job's start, which then refused to run.
    out.push_back(T("regress.resize-larger-and-back", "regress", "Growing the window and shrinking it back raises no GPU error")
                      .screen("Overview")
                      .component("window, UI pass")
                      .expect("1920x1080 and back to the starting size: no GPU validation error is logged")
                      .tag("regress")
                      .tag("layout")
                      .step("project", needProject, 20.0)
                      .step("1920x1080", [](Driver& d) { return d.resizeWindow(1920, 1080); })
                      .frames("draw at the large size", 10)
                      .step("1440x900", [](Driver& d) { return d.resizeWindow(1440, 900); })
                      .frames("draw at the smaller size", 10)
                      .step("1920x1080 again", [](Driver& d) { return d.resizeWindow(1920, 1080); })
                      .step("1600x1000", [](Driver& d) { return d.resizeWindow(1600, 1000); })
                      .frames("draw", 10)
                      .check("no GPU error", noErrorsLogged)
                      .take());

    // 3. Inspect > Assets "This project" showed none: the project's own files were looked for in the first 200 of
    //    every visible asset (about 2,000).
    out.push_back(
        T("regress.inspect-assets-this-project", "regress", "Inspect > Assets lists the project's own files under This project")
            .screen("Inspect > Assets")
            .component("asset list, scope")
            .expect("the fixture's assets/models/e2e-grass.glb is listed under This project")
            .tag("smoke")
            .tag("regress")
            .knownDefect("ui/114-open-grant")
            .step("project", needProject, 20.0)
            .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .step("show the Assets panel",
                  [](Driver& d) {
                      if (d.present(in("###inspect.assets", "This project"))) {
                          return StepResult::done();
                      }
                      return clickDockTab(d, "Assets", "###inspect.assets");
                  })
            .click("This project", in("###inspect.assets", "This project"))
            .step("the project's model is listed",
                  [](Driver& d) {
                      if (d.present(in("###inspect.assets", "e2e-grass"))) {
                          return StepResult::done();
                      }
                      if (d.phase() < 600) { // the list is fetched off the frame; give it 10 s
                          d.setPhase(d.phase() + 1);
                          return StepResult::running("waiting for e2e-grass under This project");
                      }
                      return StepResult::fail("This project lists nothing named e2e-grass after 10 s "
                                              "(the fixture has assets/models/e2e-grass.glb)");
                  },
                  20.0)
            .capture("regress-inspect-assets")
            .take());

    // 2. Opening a project anywhere but Desktop or Downloads failed with PERMISSION_DENIED. Runs last in the Home
    //    process: when it passes, the project is closed again.
    out.push_back(
        T("regress.open-outside-desktop", "regress", "Open... opens a project that is outside Desktop and Downloads")
            .home()
            .screen("Home > Open...")
            .component("project open, file grants")
            .expect("choosing a project file in another folder opens it, with no Problem sheet")
            .tag("smoke")
            .tag("regress")
            .tag("last")
            .knownDefect("ui/114-open-grant")
            .step("Home, and a project elsewhere",
                  [](Driver& d) {
                      if (d.projectOpen()) {
                          return StepResult::skip("needs Home (run without --project)");
                      }
                      const char* repo = std::getenv("AVGEN_E2E_REPO");
                      if (repo == nullptr || *repo == 0) {
                          return StepResult::skip("AVGEN_E2E_REPO is not set (tools/studio-e2e/run.sh sets it)");
                      }
                      namespace fs = std::filesystem;
                      const fs::path from = fs::path(repo) / "examples" / "audio-response-lab";
                      const fs::path to = d.scratch() / "Shows" / "Elsewhere";
                      std::error_code ec;
                      fs::create_directories(to, ec);
                      for (const char* f : {"audio-response-lab.json", "audio-response-lab.scene.json"}) {
                          fs::copy_file(from / f, to / f, fs::copy_options::overwrite_existing, ec);
                          if (ec) {
                              return StepResult::fail(fmt::format("could not copy the fixture: {}", ec.message()));
                          }
                      }
                      d.vars["file"] = (to / "audio-response-lab.json").string();
                      d.answerNextDialog(d.vars["file"]);
                      return StepResult::done();
                  })
            .click("Open...", exactly(kHome, "Open..."))
            .step("the project opens",
                  [](Driver& d) {
                      if (d.windowOpen("Problem##studio-failure")) {
                          return StepResult::fail("a Problem sheet came up instead of the project");
                      }
                      if (d.projectOpen()) {
                          return StepResult::done(d.projectFile().string());
                      }
                      return StepResult::running("waiting for the project to open");
                  },
                  30.0)
            .capture("regress-open-outside")
            .step("close it (Home again for what follows)", [](Driver& d) { return openMenuItem(d, "File", "Close Project"); })
            .waitFor("Home", [](Driver& d) { return !d.projectOpen(); }, "the project to close", 10.0)
            .take());
}

} // namespace avgen::app::e2e
