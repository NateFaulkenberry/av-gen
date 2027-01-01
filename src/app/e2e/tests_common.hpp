#pragma once

// Shared pieces of the Studio E2E tests (ADR-2690): names of Studio's windows, queries, and the steps most tests take.

#include "app/e2e/studio_e2e.hpp"

#include <filesystem>
#include <string>
#include <vector>

struct ImGuiDockNode;
struct ImGuiWindow;

namespace avgen::app::e2e {

// Windows, by the names Studio gives them.
inline constexpr const char* kProjectBar = "##studio-project-bar";
inline constexpr const char* kMenuBar = "##MainMenuBar";
inline constexpr const char* kHome = "Home##studio";
inline constexpr const char* kNewProject = "New Project##studio";
inline constexpr const char* kSaveAs = "Save as a Project##studio";
inline constexpr const char* kSettings = "###studio-settings"; // the window, and the nested one over a dialog
inline constexpr const char* kNotifications = "###studio-notifications";

// A query: `in(window, label)` matches a label that contains `label`; `exactly` matches the whole shown label.
inline Query in(std::string window, std::string label, int index = 0) {
    Query q;
    q.window = std::move(window);
    q.label = std::move(label);
    q.index = index;
    return q;
}
inline Query exactly(std::string window, std::string label, int index = 0) {
    Query q = in(std::move(window), std::move(label), index);
    q.exact = true;
    return q;
}
inline Query byId(std::string window, std::string fullLabel) {
    Query q;
    q.window = std::move(window);
    q.label = std::move(fullLabel);
    q.fullLabel = true;
    q.exact = true;
    return q;
}

inline Query withIndex(Query q, int index) {
    q.index = index;
    return q;
}

// The six workspaces of the switcher, with the key the store uses.
struct WorkspaceName {
    const char* label; // on the switcher
    const char* key;   // the store's
    const char* digit; // Cmd+<digit>
};
const std::vector<WorkspaceName>& switcherWorkspaces();

// Steps most tests take.
StepResult goToWorkspace(Driver& d, const std::string& label, const std::string& key); // through the switcher
StepResult needProject(Driver& d);    // Skip unless a project is open (the category runs with --project)
StepResult openMenuItem(Driver& d, const std::string& menu, const std::string& item); // menu bar, then the item
std::optional<std::string> noErrorsLogged(Driver& d); // no [error] line since the test began
std::optional<std::string> nothingOpen(Driver& d);    // no popup and no modal
// Click the dock tab that shows a docked panel ("Assets"): the tab is drawn by the dock host, not by the panel.
ImGuiDockNode* panelDockNode(const std::string& panelWindow, ImGuiWindow** panelOut, std::string* why);
StepResult clickSwitch(Driver& d, const char* window, const char* name); // a page of a panel, on the switch at its top
StepResult clickDockTab(Driver& d, const std::string& tab, const std::string& panelWindow);
// Drag the dock splitter on a docked panel's right edge sideways by `dx` points (negative narrows the panel), as a
// person drags the gap between two panels.
StepResult dragDockRightEdge(Driver& d, const std::string& panelWindow, float dx);
// Drag the dock splitter on a docked panel's top edge by `dy` points (negative makes a bottom panel taller).
StepResult dragDockTopEdge(Driver& d, const std::string& panelWindow, float dy);

// Registration, one function per category file.
void addStartupTests(std::vector<TestDef>& out);
void addNavTests(std::vector<TestDef>& out);
void addDialogTests(std::vector<TestDef>& out);
void addMenuTests(std::vector<TestDef>& out);
void addOverlayTests(std::vector<TestDef>& out);
void addInputTests(std::vector<TestDef>& out);
void addLayoutTests(std::vector<TestDef>& out);
void addProjectTests(std::vector<TestDef>& out);
void addDirectionTests(std::vector<TestDef>& out); // ADR-3203
void addApprovedTests(std::vector<TestDef>& out); // ADR-3371
void addSceneTests(std::vector<TestDef>& out);
void addAssetTests(std::vector<TestDef>& out);
void addRenderTests(std::vector<TestDef>& out);
void addRegressTests(std::vector<TestDef>& out);
void addPlayingTests(std::vector<TestDef>& out);
void addInventoryTests(std::vector<TestDef>& out);
void addEdgeTests(std::vector<TestDef>& out);
void addDropdownTests(std::vector<TestDef>& out);
void addInspectTests(std::vector<TestDef>& out);
void addPerformTests(std::vector<TestDef>& out); // ADR-3343
void addTakeTests(std::vector<TestDef>& out);    // ADR-3335..3340
// Perform's ways in and out, as the perform tests use them.
StepResult goLiveFromAnywhere(Driver& d); // Cmd+Shift+L and the sheet; done when already in Perform
StepResult stopTransport(Driver& d);
// A take recorded and played with the shortcuts and buttons a person uses (tests_takes.cpp).
void recordTake(T& t, double seconds); // Perform is left; its folder is in vars["takeDir"]
void playTake(T& t);                   // through Show setup, until it plays
void stopTake(T& t);
void takeCleanUp(T& t);                // nothing playing, no input, the take removed
void projectBackHome(T& t);            // cleanup steps: the project closed without saving, Home shown
StepResult closeSettingsWithButton(Driver& d); // done when it is closed already
// A model of one quad with three big pictures, made here; an error text, empty when written.
std::string writeTexturedGlb(const std::filesystem::path& path);
void addTimelineTests(std::vector<TestDef>& out); // ADR-2900
void addModulationTests(std::vector<TestDef>& out); // ADR-2980
void addFileAccessTests(std::vector<TestDef>& out); // ADR-3085..3089
void addArtTests(std::vector<TestDef>& out);        // ADR-3091, ADR-3092
void addDesignerTests(std::vector<TestDef>& out); // ADR-3093
void addPainterTests(std::vector<TestDef>& out);  // ADR-3130
void addFilmedTakesTests(std::vector<TestDef>& out); // ADR-3296
void addUiBatchTests(std::vector<TestDef>& out);
void addUiBatchThreadTests(std::vector<TestDef>& out);
void addUiBatchTransportTests(std::vector<TestDef>& out);
void addUiBatchSpinnerTests(std::vector<TestDef>& out);
void addUiBatchGotoTests(std::vector<TestDef>& out);
void addUiBatchSentTests(std::vector<TestDef>& out);
void addUiBatchPencilTests(std::vector<TestDef>& out); // ADR-3271
void addUiBatchStopTests(std::vector<TestDef>& out);
void addCleanupTests(std::vector<TestDef>& out); // ADR-3385

} // namespace avgen::app::e2e
