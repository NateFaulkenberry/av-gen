// Studio E2E: panels and layout (spec category I). Each workspace at the default size, at a small window and at a
// large one: nothing labelled is cut off at a panel's right edge (a panel that scrolls sideways is exempt), no two
// controls overlap, and the screenshots are kept for the visual comparison. Reset This Workspace puts the panels back.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

namespace avgen::app::e2e {

namespace {

// Whether the panel window with exactly this name is the front tab of its dock node.
bool isFrontPanel(const char* name) {
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (g == nullptr) {
        return false;
    }
    for (ImGuiWindow* w : g->Windows) {
        if (w->WasActive && !w->Hidden && std::string_view(w->Name) == name) {
            return w->DockNode == nullptr || w->DockTabIsVisible;
        }
    }
    return false;
}

std::optional<std::string> describeClipping(Driver& d, const std::string& where) {
    const auto cut = d.clipped("");
    if (cut.empty()) {
        return std::nullopt;
    }
    std::string list;
    for (std::size_t i = 0; i < cut.size() && i < 8; ++i) {
        list += fmt::format("{}\"{}\" in {} ({:.0f} pt hidden)", i ? "; " : "", cut[i].label,
                            std::string(ui::e2e::shownLabel(cut[i].window)), cut[i].hidden);
    }
    return fmt::format("{}: {} control(s) cut off at a panel's edge: {}{}", where, cut.size(), list,
                       cut.size() > 8 ? "; ..." : "");
}

// Two enabled controls in one window whose rectangles overlap (a control drawn over another takes its clicks).
std::optional<std::string> describeOverlaps(Driver& d, const std::string& where) {
    std::vector<ui::e2e::LayoutItem> layout;
    for (const Item& it : d.items().items()) {
        // A window's own item (labelled with the window's name) spans the whole window: everything is "over" it.
        if (it.labelled && it.reachable() && !it.disabled && it.label != it.window) {
            layout.push_back({it.shown(), it.window, it.rect, it.clip});
        }
    }
    const auto over = ui::e2e::overlappingItems(layout, 24.0f);
    if (over.empty()) {
        return std::nullopt;
    }
    std::string list;
    for (std::size_t i = 0; i < over.size() && i < 6; ++i) {
        list += fmt::format("{}\"{}\" over \"{}\"", i ? "; " : "", over[i].a, over[i].b);
    }
    return fmt::format("{}: {} overlapping control pair(s): {}", where, over.size(), list);
}

void addSizeTest(std::vector<TestDef>& out, const std::string& id, const std::string& title, int w, int h,
                 const std::vector<std::string>& tags) {
    for (const WorkspaceName& ws : switcherWorkspaces()) {
        const std::string label = ws.label;
        const std::string key = ws.key;
        T t(fmt::format("layout.{}-{}", id, key), "layout", fmt::format("{} at {}: {}", label, title, "nothing cut off"));
        t.screen(label).component("every panel").expect(fmt::format(
            "at {}x{} every labelled control in {} is fully inside its panel, and no two controls overlap", w, h, label));
        t.tag("visual");
        for (const auto& tg : tags) {
            t.tag(tg);
        }
        t.step("project", needProject, 20.0);
        if (w > 0) {
            t.step(fmt::format("window {}x{}", w, h), [w, h](Driver& d) { return d.resizeWindow(w, h); });
        }
        t.step("go to " + label, [label, key](Driver& d) { return goToWorkspace(d, label, key); })
            .frames("settle", 30)
            .capture(fmt::format("layout-{}-{}", id, key))
            .check("nothing cut off", [label](Driver& d) {
                return describeClipping(d, fmt::format("{} at {:.0f}x{:.0f}", label, d.windowWidth(), d.windowHeight()));
            })
            .check("nothing overlaps", [label](Driver& d) { return describeOverlaps(d, label); })
            .check("no error logged", noErrorsLogged);
        out.push_back(t.take());
    }
}

} // namespace

void addLayoutTests(std::vector<TestDef>& out) {
    addSizeTest(out, "default", "the default size", 0, 0, {});
    addSizeTest(out, "small", "the smallest window", 1280, 800, {}); // the window refuses to be narrower than 1280
    addSizeTest(out, "large", "a large window", 1920, 1080, {});

    out.push_back(T("layout.small-inspect-editor-view", "layout",
                    "Inspect's viewport toolbar fits the smallest window on the editor viewpoint")
                      .screen("Inspect > Viewport toolbar")
                      .component("viewport toolbar, movement keys")
                      .expect("at 1280x800 with the longest viewpoint label, every toolbar control is inside the "
                              "viewport, and so is the button that puts the movement keys away")
                      .tag("visual")
                      .step("project", needProject, 20.0)
                      .step("window 1280x800", [](Driver& d) { return d.resizeWindow(1280, 800); })
                      .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
                      .step("the editor viewpoint", [](Driver& d) {
                          d.setViewportMode("editor");
                          return StepResult::done();
                      })
                      .frames("settle", 30)
                      .capture("layout-small-inspect-editor-view")
                      .check("nothing cut off", [](Driver& d) { return describeClipping(d, "Inspect at 1280x800"); })
                      .check("the movement keys' close mark is in reach", [](Driver& d) -> std::optional<std::string> {
                          for (const Item& it : d.items().items()) {
                              if (it.labelled && it.label.starts_with("Close##keys-tip")) {
                                  if (it.reachable() && it.clip.x1 >= it.rect.x1) {
                                      return std::nullopt;
                                  }
                                  return "the mark that puts the movement keys away is cut off";
                              }
                          }
                          return "the mark that puts the movement keys away is not drawn";
                      })
                      .cleanup("the film's camera", [](Driver& d) {
                          d.setViewportMode("film");
                          return StepResult::done();
                      })
                      .check("no error logged", noErrorsLogged)
                      .take());

    out.push_back(T("layout.reset-workspace", "layout", "View > Reset This Workspace puts every panel back")
                      .screen("Inspect")
                      .component("View menu, dock layout")
                      .expect("after Reset This Workspace, Inspect's panels are all shown again and nothing is logged as an "
                              "error")
                      .step("project", needProject, 20.0)
                      .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
                      .frames("settle", 10)
                      .step("View > Reset This Workspace",
                            [](Driver& d) { return openMenuItem(d, "View", "Reset This Workspace"); })
                      .frames("relayout", 20)
                      .check("Inspect's panels are there",
                             [](Driver& d) -> std::optional<std::string> {
                                 for (const char* w : {"###inspect.outline", "###inspect.inspector", "###inspect.canvas"}) {
                                     if (!d.windowOpen(w)) {
                                         return fmt::format("after Reset This Workspace, {} is not shown", w);
                                     }
                                 }
                                 return std::nullopt;
                             })
                      .check("no error logged", noErrorsLogged)
                      .take());

    out.push_back(T("layout.advanced-dock-opens-on-sequence", "layout",
                    "Advanced's bottom dock opens on the Sequence tab after Reset This Workspace")
                      .screen("Advanced > bottom tab group")
                      .component("dock layout")
                      .expect("after View > Reset This Workspace in Advanced, Sequence is the front tab of the bottom "
                              "dock, not Modulation")
                      .step("project", needProject, 20.0)
                      .step("go to Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
                      .frames("settle", 10)
                      .step("View > Reset This Workspace",
                            [](Driver& d) { return openMenuItem(d, "View", "Reset This Workspace"); })
                      .frames("relayout", 20)
                      .check("Sequence is in front", [](Driver&) -> std::optional<std::string> {
                          if (!isFrontPanel("Sequence")) {
                              return std::string("after Reset This Workspace the Sequence tab is not the front tab");
                          }
                          if (isFrontPanel("Modulation")) {
                              return std::string("Modulation is in front of Sequence");
                          }
                          return std::nullopt;
                      })
                      .take());

    out.push_back(T("layout.resize-rapidly", "layout", "Resizing the window repeatedly keeps Studio responsive")
                      .screen("Overview")
                      .component("window, dock layout")
                      .expect("eight resizes between small and large leave the switcher working and log no error")
                      .tag("edge")
                      .step("project", needProject, 20.0)
                      .step("1300x760", [](Driver& d) { return d.resizeWindow(1300, 760); })
                      .step("1700x1000", [](Driver& d) { return d.resizeWindow(1700, 1000); })
                      .step("1280x720", [](Driver& d) { return d.resizeWindow(1280, 720); })
                      .step("1500x950", [](Driver& d) { return d.resizeWindow(1500, 950); })
                      .step("1350x800", [](Driver& d) { return d.resizeWindow(1350, 800); })
                      .step("1800x1050", [](Driver& d) { return d.resizeWindow(1800, 1050); })
                      .step("1280x800", [](Driver& d) { return d.resizeWindow(1280, 800); })
                      .step("1440x900", [](Driver& d) { return d.resizeWindow(1440, 900); })
                      .step("the switcher still works", [](Driver& d) { return goToWorkspace(d, "Render", "render"); })
                      .check("no error logged", noErrorsLogged)
                      .take());
}

} // namespace avgen::app::e2e
