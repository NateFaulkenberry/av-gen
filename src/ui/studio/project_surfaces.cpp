#include "ui/studio/project_surfaces.hpp"

#include "ui/studio/overview_model.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace avgen::ui::studio {

namespace fs = std::filesystem;

namespace {

// Home and Overview fill the body over the legacy dock (Advanced) until the shell's workspaces exist (A4, M2): in
// front of the docked panels, but never over a sheet.
void raiseOverDock() {
    if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    }
}

// The body: the main viewport's work area under the menu bar.
void placeBody(float menuBarHeight) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x, vp->WorkPos.y + std::max(0.0f, menuBarHeight - (vp->WorkPos.y - vp->Pos.y))));
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x, vp->WorkSize.y - std::max(0.0f, menuBarHeight - (vp->WorkPos.y - vp->Pos.y))));
}

void tooltipIfDisabled(bool enabled, const std::string& reason) {
    if (!enabled && !reason.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", reason.c_str());
    }
}

bool button(const char* label, bool enabled = true, const std::string& reason = {}) {
    ImGui::BeginDisabled(!enabled);
    const bool clicked = ImGui::Button(label);
    ImGui::EndDisabled();
    tooltipIfDisabled(enabled, reason);
    return clicked && enabled;
}

void heading(const char* text) {
    ImGui::Spacing();
    ImGui::TextDisabled("%s", text);
    ImGui::Separator();
}

const char* choiceLabel(Choice c) {
    switch (c) {
    case Choice::Save: return "Save";
    case Choice::DontSave: return "Don't Save";
    case Choice::Cancel: return "Cancel";
    case Choice::OpenExisting: return "Open It";
    case Choice::ChooseAnotherName: return "Choose Another Name";
    case Choice::SaveIntoExample: return "Save Into the Example";
    case Choice::SaveACopy: return "Save a Copy...";
    case Choice::Replace: return "Replace the Music";
    case Choice::AsStem: return "Import as a Stem";
    }
    return "OK";
}

// ---- Home ----

void drawHome(ProjectController& c, const AppState& state, SurfaceState& ui, const SurfaceHost& host,
              float menuBarHeight) {
    placeBody(menuBarHeight);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                   ImGuiWindowFlags_NoDocking;
    if (!ImGui::Begin("Home##studio", nullptr, flags)) {
        ImGui::End();
        return;
    }
    raiseOverDock();
    const HomeModel m = c.home(ui.filter);
    ImGui::TextUnformatted("AV Gen Studio");
    if (state.closedFromElsewhere) {
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "The project was closed by %s.",
                           state.closedFromElsewhere->c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Dismiss##closed")) {
            c.dismissClosedNotice();
        }
    }
    ImGui::Spacing();
    if (button("New Project...", state.newProject.enabled, state.newProject.reason)) {
        openNewProjectSheet(ui);
    }
    ImGui::SameLine();
    if (button("Open...", state.open.enabled, state.open.reason) && host.pickProjectFile) {
        host.pickProjectFile([&c](std::string path) {
            if (!path.empty()) {
                (void)c.open(path);
            }
        });
    }
    if (m.continueCard) {
        ImGui::SameLine();
        ImGui::TextDisabled("   Continue:");
        ImGui::SameLine();
        const std::string label = m.continueCard->name +
                                  (m.continueCard->lastOpened.empty() ? "" : "  (" + m.continueCard->lastOpened + ")") +
                                  "##continue";
        if (button(label.c_str(), state.open.enabled, state.open.reason)) {
            (void)c.openRecent(m.continueCard->file);
        }
    }
    if (m.firstRun) {
        ImGui::Spacing();
        ImGui::TextWrapped("%s", m.firstRunText.c_str());
    }

    const float column = ImGui::GetContentRegionAvail().x * 0.4f;
    ImGui::BeginChild("##home-left", ImVec2(column, 0), ImGuiChildFlags_None);
    heading("RECENT");
    if (m.recent.empty()) {
        ImGui::TextDisabled("Projects you open appear here.");
    }
    for (const RecentCard& r : m.recent) {
        ImGui::PushID(r.file.string().c_str());
        if (r.missing) {
            ImGui::TextDisabled("%s", r.name.c_str());
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "(missing)");
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s\n%s", r.missingText.c_str(), r.file.string().c_str());
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Locate...") && host.pickProjectFile) {
                const fs::path from = r.file;
                host.pickProjectFile([&c, from](std::string path) {
                    if (!path.empty()) {
                        (void)c.locate(from, path);
                    }
                });
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Remove")) {
                (void)c.removeRecent(r.file);
            }
        } else {
            ImGui::BeginDisabled(!state.open.enabled);
            if (ImGui::Selectable(r.name.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick)) {
                (void)c.openRecent(r.file);
            }
            ImGui::EndDisabled();
            tooltipIfDisabled(state.open.enabled, state.open.reason);
        }
        ImGui::TextDisabled("  %s%s%s", r.location.c_str(), r.lastOpened.empty() ? "" : "  -  ", r.lastOpened.c_str());
        ImGui::PopID();
    }
    heading("START HERE");
    for (const StartHereCard& s : m.startHere) {
        if (ImGui::Selectable(s.title.c_str())) {
            if (s.id == "describe") {
                openNewProjectSheet(ui);
                ui.start = static_cast<int>(StartingPoint::Describe);
            } else if (s.id == "basics" && host.openHelp) {
                host.openHelp();
            }
        }
        ImGui::TextDisabled("  %s", s.body.c_str());
    }
    ImGui::EndChild();
    ImGui::SameLine();

    ImGui::BeginChild("##home-right", ImVec2(0, 0), ImGuiChildFlags_None);
    heading("EXAMPLES");
    const char* filters[] = {"All", "Live", "Offline"};
    for (int i = 0; i < 3; ++i) {
        if (i > 0) {
            ImGui::SameLine();
        }
        if (ImGui::RadioButton(filters[i], static_cast<int>(ui.filter) == i)) {
            ui.filter = static_cast<ExampleFilter>(i);
        }
    }
    ImGui::SameLine();
    ImGui::TextDisabled("  %zu examples", m.exampleCount);
    for (const ExampleGroup& g : m.examples) {
        if (!ImGui::CollapsingHeader(g.category.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
            continue;
        }
        for (const ExampleCard& e : g.cards) {
            ImGui::PushID(static_cast<int>(e.index));
            ImGui::TextUnformatted(e.name.c_str());
            if (!e.status.empty()) {
                ImGui::SameLine();
                ImGui::TextDisabled("(%s)", e.status.c_str());
            }
            if (ImGui::IsItemHovered() && !e.tooltip.empty()) {
                ImGui::SetTooltip("%s", e.tooltip.c_str());
            }
            ImGui::SameLine();
            const bool startable = e.canStart && kStartFromExampleAvailable && state.newProject.enabled;
            const std::string startWhy = !e.canStart                   ? e.unavailableReason
                                         : !kStartFromExampleAvailable ? std::string(kStartFromExampleUnavailable)
                                                                       : state.newProject.reason;
            if (button("Start a project from this", startable, startWhy)) {
                openNewProjectSheet(ui, e.index);
            }
            ImGui::SameLine();
            if (button("Open example", e.canOpen && state.open.enabled,
                       e.canOpen ? state.open.reason : e.unavailableReason)) {
                (void)c.open(c.examples()[e.index].file, true);
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::End();
}

// ---- the New-project sheet ----

void drawNewProjectSheet(ProjectController& c, SurfaceState& ui, const SurfaceHost& host) {
    const char* id = "New Project##studio";
    if (ui.newSheet) {
        ImGui::OpenPopup(id);
        ui.newSheet = false;
    }
    ImGui::SetNextWindowSize(ImVec2(560, 0), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
    }
    ImGui::InputText("Name", ui.name.data(), ui.name.size());
    const fs::path location = c.settings().projectsLocation;
    ImGui::Text("Location: %s", displayLocation(location, c.settings().home).c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Change in Settings") && host.openSettings) {
        host.openSettings();
    }
    if (const std::string name = cleanProjectName(ui.name.data()); !name.empty()) {
        ImGui::TextDisabled("Creates %s", displayLocation(projectFileFor(location, name).parent_path(),
                                                          c.settings().home).c_str());
    }
    ImGui::Separator();
    ImGui::TextUnformatted("Start with");
    ImGui::RadioButton("An empty world", &ui.start, static_cast<int>(StartingPoint::Empty));
    ImGui::BeginDisabled(!kStartFromExampleAvailable);
    ImGui::RadioButton("An example", &ui.start, static_cast<int>(StartingPoint::FromExample));
    ImGui::EndDisabled();
    tooltipIfDisabled(kStartFromExampleAvailable, kStartFromExampleUnavailable);
    if (ui.start == static_cast<int>(StartingPoint::FromExample)) {
        const auto& ex = c.examples();
        const char* preview = ui.example < ex.size() ? ex[ui.example].name.c_str() : "Choose...";
        if (ImGui::BeginCombo("Example", preview)) {
            for (std::size_t i = 0; i < ex.size(); ++i) {
                if (!ex[i].hidden && ImGui::Selectable(ex[i].name.c_str(), i == ui.example)) {
                    ui.example = i;
                }
            }
            ImGui::EndCombo();
        }
    }
    if (!c.settings().manualOnly) {
        ImGui::RadioButton("Describe it now", &ui.start, static_cast<int>(StartingPoint::Describe));
        if (ui.start == static_cast<int>(StartingPoint::Describe)) {
            ImGui::InputTextMultiline("##describe", ui.description.data(), ui.description.size(),
                                      ImVec2(-1, ImGui::GetTextLineHeight() * 4));
        }
    }
    ImGui::Separator();
    ImGui::Text("Music: %s", ui.music.empty() ? "none (optional)" : fs::path(ui.music).filename().string().c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Choose...") && host.pickAudioFile) {
        host.pickAudioFile([&ui](std::string path) {
            if (!path.empty()) {
                ui.music = std::move(path);
            }
        });
    }
    if (!ui.music.empty()) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear")) {
            ui.music.clear();
        }
    }
    const std::string problem = projectNameProblem(ui.name.data());
    if (!ui.sheetError.empty()) {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), "%s", ui.sheetError.c_str());
    }
    ImGui::Spacing();
    if (button("Create", problem.empty(), problem)) {
        NewProjectRequest r;
        r.name = ui.name.data();
        r.location = location;
        r.start = static_cast<StartingPoint>(ui.start);
        if (r.start == StartingPoint::FromExample && ui.example < c.examples().size()) {
            r.example = c.examples()[ui.example].file;
        }
        r.description = ui.description.data();
        r.music = ui.music;
        if (c.newProject(std::move(r))) {
            ui.sheetError.clear();
            ImGui::CloseCurrentPopup();
        } else {
            ui.sheetError = "Studio is busy with another project action";
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ui.sheetError.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// ---- a flow's question ----

void drawAsk(ProjectController& c, SurfaceState& ui) {
    const std::optional<Ask>& ask = c.pendingAsk();
    const char* id = "Question##studio-ask";
    if (!ask) {
        return;
    }
    ImGui::OpenPopup(id);
    if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
    }
    ImGui::TextUnformatted(ask->title.c_str());
    ImGui::Spacing();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
    ImGui::TextUnformatted(ask->body.c_str());
    ImGui::PopTextWrapPos();
    if (ui.copySheet) {
        ImGui::Separator();
        ImGui::InputText("Name of the copy", ui.copyName.data(), ui.copyName.size());
        const std::string problem = projectNameProblem(ui.copyName.data());
        ImGui::TextDisabled("In %s", displayLocation(c.settings().projectsLocation, c.settings().home).c_str());
        if (button("Save the Copy", problem.empty(), problem)) {
            ui.copySheet = false;
            ImGui::CloseCurrentPopup();
            c.answer(Answer{Choice::SaveACopy, projectFileFor(c.settings().projectsLocation, ui.copyName.data())});
        }
        ImGui::SameLine();
        if (ImGui::Button("Back")) {
            ui.copySheet = false;
        }
        ImGui::EndPopup();
        return;
    }
    ImGui::Spacing();
    for (std::size_t i = 0; i < ask->choices.size(); ++i) {
        const Choice choice = ask->choices[i];
        if (i > 0) {
            ImGui::SameLine();
        }
        const bool pressed = ImGui::Button(choiceLabel(choice)) ||
                             (i == 0 && ImGui::IsKeyPressed(ImGuiKey_Enter, false)) ||
                             (choice == Choice::Cancel && ImGui::IsKeyPressed(ImGuiKey_Escape, false));
        if (i == 0) {
            ImGui::SetItemDefaultFocus();
        }
        if (!pressed) {
            continue;
        }
        if (choice == Choice::SaveACopy) {
            ui.copySheet = true;
            std::snprintf(ui.copyName.data(), ui.copyName.size(), "%s copy", c.appState().name.c_str());
            break;
        }
        ImGui::CloseCurrentPopup();
        c.answer(Answer{choice, {}});
        break;
    }
    ImGui::EndPopup();
}

// ---- the Open-failed sheet, and every other failure ----

void drawFailure(ProjectController& c, const AppState& state, const SurfaceHost& host) {
    const std::optional<FlowFailure>& f = c.failure();
    const char* id = "Problem##studio-failure";
    if (!f) {
        return;
    }
    ImGui::OpenPopup(id);
    ImGui::SetNextWindowSize(ImVec2(620, 0), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
    }
    ImGui::TextUnformatted(f->title.c_str());
    if (!f->path.empty()) {
        ImGui::TextDisabled("%s", f->path.string().c_str());
    }
    ImGui::Spacing();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 36.0f);
    ImGui::TextWrapped("%s", f->error.message.c_str());
    if (!f->error.recovery.empty()) {
        ImGui::TextWrapped("What to do: %s", f->error.recovery.c_str());
    }
    if (f->kind == FailureKind::OpenFailed) {
        ImGui::TextDisabled(state.phase == AppPhase::Home ? "No project is open now."
                                                          : "The project that was open is still open, unchanged.");
    }
    ImGui::PopTextWrapPos();
    const nlohmann::json& findings = c.checkResult();
    if (findings.is_object()) {
        ImGui::Separator();
        ImGui::Text("Check: %s", findings.value("valid", false) ? "no errors" : "errors found");
        if (const auto list = findings.find("findings"); list != findings.end() && list->is_array()) {
            ImGui::BeginChild("##findings", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 8), ImGuiChildFlags_Borders);
            for (const nlohmann::json& one : *list) {
                ImGui::TextWrapped("%s  %s  %s", one.value("severity", std::string{}).c_str(),
                                   one.value("code", std::string{}).c_str(), one.value("message", std::string{}).c_str());
            }
            ImGui::EndChild();
        }
    }
    ImGui::Spacing();
    if (f->kind == FailureKind::OpenFailed && !f->path.empty()) {
        if (button("Check This Project", !c.busy())) {
            (void)c.check(f->path);
        }
        ImGui::SameLine();
        if (ImGui::Button("Show in Finder") && host.revealInFinder) {
            host.revealInFinder(f->path.parent_path());
        }
        ImGui::SameLine();
    }
    if (ImGui::Button("Copy Details") && host.copyText) {
        host.copyText(failureDetailsText(*f));
    }
    if (f->kind == FailureKind::OpenFailed) {
        ImGui::SameLine();
        if (ImGui::Button("Open Another...") && host.pickProjectFile) {
            c.dismissFailure();
            c.dismissCheck();
            ImGui::CloseCurrentPopup();
            host.pickProjectFile([&c](std::string path) {
                if (!path.empty()) {
                    (void)c.open(path);
                }
            });
            ImGui::EndPopup();
            return;
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        c.dismissFailure();
        c.dismissCheck();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// ---- banners ----

void drawBanners(ProjectController& c, StudioStore& store, const AppState& state, SurfaceState& ui,
                 float menuBarHeight) {
    if (state.banners.empty() || state.phase != AppPhase::Project) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float row = ImGui::GetFrameHeightWithSpacing() + 4.0f;
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + menuBarHeight + 6.0f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(std::min(vp->Size.x - 32.0f, 900.0f), row * static_cast<float>(state.banners.size()) + 8.0f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##studio-banners", nullptr, flags)) {
        raiseOverDock();
        for (const Banner& b : state.banners) {
            ImGui::PushID(static_cast<int>(b.kind));
            ImGui::AlignTextToFramePadding();
            const ImVec4 tone = b.kind == BannerKind::Degraded ? ImVec4(1.0f, 0.7f, 0.35f, 1.0f)
                                                               : ImVec4(0.75f, 0.85f, 1.0f, 1.0f);
            ImGui::TextColored(tone, "%s", b.text.c_str());
            ImGui::SameLine();
            switch (b.kind) {
            case BannerKind::Example:
            case BannerKind::ReadOnly:
                if (ImGui::SmallButton("Save a Copy...")) {
                    (void)c.save();
                }
                break;
            case BannerKind::Scratch:
                if (ImGui::SmallButton("Save As...")) {
                    std::snprintf(ui.copyName.data(), ui.copyName.size(), "%s", "Untitled");
                    ui.saveAsSheet = true;
                }
                break;
            case BannerKind::Degraded:
                if (ImGui::SmallButton("Review")) {
                    (void)store.setWorkspace(shell::WorkspaceId::Overview);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Dismiss")) {
                    c.dismissDegraded();
                }
                break;
            }
            ImGui::PopID();
        }
    }
    ImGui::End();
}

// ---- Save As (scratch work, or a project the person wants under a new name) ----

void drawSaveAsSheet(ProjectController& c, SurfaceState& ui) {
    const char* id = "Save as a Project##studio";
    if (ui.saveAsSheet) {
        ImGui::OpenPopup(id);
        ui.saveAsSheet = false;
    }
    if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
    }
    ImGui::InputText("Name", ui.copyName.data(), ui.copyName.size());
    const std::string problem = projectNameProblem(ui.copyName.data());
    ImGui::TextDisabled("In %s", displayLocation(c.settings().projectsLocation, c.settings().home).c_str());
    if (button("Save", problem.empty(), problem)) {
        (void)c.saveAs({}, ui.copyName.data());
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// ---- Opening ----

void drawOpening(const AppState& state) {
    if (state.phase != AppPhase::Opening) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + vp->Size.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    if (ImGui::Begin("##studio-opening", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoInputs)) {
        raiseOverDock();
        ImGui::Text("Opening %s%s%s", state.openingName.c_str(), state.openingStage.empty() ? "" : ": ",
                    state.openingStage.c_str());
    }
    ImGui::End();
}

// ---- Overview ----

void drawOverview(ProjectController& c, StudioStore& store, const AppState& state, SurfaceState& ui,
                  const SurfaceHost& host, float menuBarHeight) {
    if (state.phase != AppPhase::Project || store.workspace.current != shell::WorkspaceId::Overview) {
        return;
    }
    placeBody(menuBarHeight);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                   ImGuiWindowFlags_NoDocking;
    if (!ImGui::Begin("Overview##studio", nullptr, flags)) {
        ImGui::End();
        return;
    }
    raiseOverDock();
    const OverviewModel m = buildOverview(state, c.projectState(), c.settings().home, c.settings().manualOnly);
    ImGui::Dummy(ImVec2(0, static_cast<float>(state.banners.size()) * (ImGui::GetFrameHeightWithSpacing() + 4.0f)));
    ImGui::Text("%s", m.title.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("  %s  -  %s", m.location.c_str(), m.saveState.c_str());
    ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 220.0f);
    if (ImGui::SmallButton("Go to the editor (Advanced)")) {
        (void)store.setWorkspace(shell::WorkspaceId::Advanced);
    }
    heading("WHAT'S IN IT");
    if (m.facts.empty()) {
        ImGui::TextDisabled("Reading the project...");
    }
    for (const std::string& f : m.facts) {
        ImGui::BulletText("%s", f.c_str());
    }
    heading("NEEDS ATTENTION");
    if (m.attention.empty()) {
        ImGui::TextDisabled("Nothing needs attention.");
    }
    for (const std::string& a : m.attention) {
        ImGui::BulletText("%s", a.c_str());
    }
    heading("LATEST RESULTS");
    ImGui::TextDisabled("%s", m.resultsNote.c_str());
    if (c.checkResult().is_object() && !c.failure()) {
        heading("CHECK");
        const nlohmann::json& r = c.checkResult();
        ImGui::Text("%s", r.value("valid", false) ? "No errors." : "Errors found:");
        if (const auto list = r.find("findings"); list != r.end() && list->is_array()) {
            for (const nlohmann::json& one : *list) {
                ImGui::BulletText("%s %s", one.value("code", std::string{}).c_str(),
                                  one.value("message", std::string{}).c_str());
            }
        }
        if (ImGui::SmallButton("Clear check")) {
            c.dismissCheck();
        }
    }
    heading("NEXT");
    for (std::size_t i = 0; i < m.next.size(); ++i) {
        const OverviewAction& a = m.next[i];
        if (i > 0) {
            ImGui::SameLine();
        }
        if (!button(a.label.c_str(), a.enabled && !c.busy(), a.enabled ? std::string("Busy") : a.reason)) {
            continue;
        }
        if (a.id == "inspect") {
            (void)store.setWorkspace(shell::WorkspaceId::Inspect);
        } else if (a.id == "edit") {
            (void)store.setWorkspace(shell::WorkspaceId::Edit);
        } else if (a.id == "render") {
            (void)store.setWorkspace(shell::WorkspaceId::Render);
        } else if (a.id == "describe") {
            (void)store.setWorkspace(shell::WorkspaceId::Create);
        } else if (a.id == "save") {
            (void)c.save();
        } else if (a.id == "check") {
            (void)c.check(state.file);
        } else if (a.id == "import" && host.pickImportFile) {
            host.pickImportFile([&c](std::string path) {
                if (!path.empty()) {
                    ImportRequest r;
                    r.files = {path};
                    (void)c.importFiles(std::move(r));
                }
            });
        }
    }
    (void)ui;
    ImGui::End();
}

} // namespace

void openNewProjectSheet(SurfaceState& ui, std::optional<std::size_t> example) {
    ui.newSheet = true;
    ui.sheetError.clear();
    ui.start = static_cast<int>(example ? StartingPoint::FromExample : StartingPoint::Empty);
    if (example) {
        ui.example = *example;
    }
}

void drawProjectSurfaces(ProjectController& controller, StudioStore& store, SurfaceState& ui, const SurfaceHost& host,
                         float menuBarHeight) {
    const AppState state = controller.appState();
    if (controller.takeReopenSheet()) {
        ui.newSheet = true;
        ui.sheetError = "Choose another name: that one is taken.";
    }
    if (state.phase == AppPhase::Home) {
        drawHome(controller, state, ui, host, menuBarHeight);
    }
    drawOverview(controller, store, state, ui, host, menuBarHeight);
    drawBanners(controller, store, state, ui, menuBarHeight);
    drawOpening(state);
    drawNewProjectSheet(controller, ui, host);
    drawSaveAsSheet(controller, ui);
    drawAsk(controller, ui);
    drawFailure(controller, state, host);
}

} // namespace avgen::ui::studio
