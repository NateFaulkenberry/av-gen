// Studio E2E: the Inspect workspace as a whole (ADR-2750..): the tab groups, framing, flying, docking and 3D notes.
// Each test uses real input through the application's own input path and checks what happened in Studio, not pixels.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

namespace avgen::app::e2e {

namespace {

constexpr const char* kAssetsPanel = "###inspect.assets";
constexpr const char* kStemsPanel = "###inspect.stems";

// Whether the named panel is the front tab of its dock node.
bool isFrontTab(const char* panel) {
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (g == nullptr) {
        return false;
    }
    for (ImGuiWindow* w : g->Windows) {
        if (w->WasActive && !w->Hidden && ui::e2e::windowMatches(w->Name, w->RootWindow ? w->RootWindow->Name : "", panel)) {
            return w->DockNode == nullptr || w->DockTabIsVisible;
        }
    }
    return false;
}

} // namespace

void addInspectTests(std::vector<TestDef>& out) {
    out.push_back(T("inspect.assets-tab-first", "inspect", "Inspect opens with the Assets tab in front, not Stems")
                      .screen("Inspect > bottom tab group")
                      .component("dock layout")
                      .expect("on a fresh Inspect layout the tab group holding Assets and Stems shows Assets")
                      .tag("smoke")
                      .step("project", needProject, 20.0)
                      .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
                      .step("View > Reset This Workspace",
                            [](Driver& d) { return openMenuItem(d, "View", "Reset This Workspace"); })
                      .frames("relayout", 20)
                      .check("Assets is in front", [](Driver&) -> std::optional<std::string> {
                          if (!isFrontTab(kAssetsPanel)) {
                              return std::string("after a layout reset the Assets tab is not the front tab");
                          }
                          if (isFrontTab(kStemsPanel)) {
                              return std::string("Stems is in front of Assets");
                          }
                          return std::nullopt;
                      })
                      .take());
}

} // namespace avgen::app::e2e
