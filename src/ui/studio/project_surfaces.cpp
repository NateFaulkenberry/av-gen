#include "ui/studio/project_surfaces.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/studio/overview_model.hpp"
#include "ui/theme.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cstdio>

namespace avgen::ui::studio {

namespace fs = std::filesystem;

namespace {

constexpr const char* kSheetModal = "project-sheet";

session::Gate gateOf(const ActionGate& a) {
    return a.enabled ? session::Gate::ok() : session::Gate{session::GateState::Disabled, a.reason, {}};
}

session::Gate gateOf(bool enabled, const std::string& reason) { return gateOf(ActionGate{enabled, reason}); }

void heading(const char* text) {
    ImGui::Spacing();
    {
        kit::StrongScope strong;
        ImGui::TextUnformatted(text);
    }
    ImGui::Separator();
}

void muted(const std::string& text, bool wrap = false) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    if (wrap) {
        ImGui::TextWrapped("%s", text.c_str());
    } else {
        ImGui::TextUnformatted(text.c_str());
    }
    ImGui::PopStyleColor();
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

// A sheet is app-modal: it asks the shell's policy first and releases it when it closes.
bool beginSheet(const SurfaceHost& host, const char* id, bool wanted, float width = 0.0f) {
    if (wanted && !ImGui::IsPopupOpen(id)) {
        if (host.modals != nullptr && !host.modals->request(kSheetModal)) {
            return false; // another modal owns the app; the sheet waits
        }
        ImGui::OpenPopup(id);
    }
    if (width > 0.0f) {
        ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Appearing);
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    return ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
}

void endSheet(const SurfaceHost& host, bool close) {
    if (close) {
        ImGui::CloseCurrentPopup();
        if (host.modals != nullptr) {
            host.modals->release(kSheetModal);
        }
    }
    ImGui::EndPopup();
}

// ---- Home: the no-project state, in the shell's workspace area ----

void drawHome(ProjectController& c, const AppState& state, SurfaceState& ui, const SurfaceHost& host) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::SetNextWindowViewport(vp->ID);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, palette().ground);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoBringToFrontOnFocus;
    const bool open = ImGui::Begin("Home##studio", nullptr, flags);
    ImGui::PopStyleColor();
    if (!open) {
        ImGui::End();
        return;
    }
    // In front of the shell's own Home placeholder, never over a sheet or a popup.
    if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    }
    const Palette& p = palette();
    const HomeModel m = c.home(ui.filter);
    const float pad = 32.0f;
    ImGui::SetCursorPos(ImVec2(pad, pad));
    ImGui::BeginGroup();
    {
        kit::StrongScope strong;
        ImGui::TextUnformatted("AV Gen Studio");
    }
    if (state.closedFromElsewhere) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
        ImGui::Text("%s The project was closed by %s.", kit::icon::kInfo, state.closedFromElsewhere->c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::SmallButton("Dismiss##closed")) {
            c.dismissClosedNotice();
        }
    }
    ImGui::Spacing();
    if (kit::gatedButton("New Project...", gateOf(state.newProject))) {
        openNewProjectSheet(ui);
    }
    ImGui::SameLine();
    if (kit::gatedButton("Open...", gateOf(state.open)) && host.pickProjectFile) {
        host.pickProjectFile([&c](std::string path) {
            if (!path.empty()) {
                (void)c.open(path);
            }
        });
    }
    if (m.continueCard) {
        ImGui::SameLine();
        const std::string label = "Continue " + m.continueCard->name + "##continue";
        if (kit::gatedButton(label.c_str(), gateOf(state.open))) {
            (void)c.openRecent(m.continueCard->file);
        }
        if (!m.continueCard->lastOpened.empty()) {
            ImGui::SameLine();
            muted(m.continueCard->lastOpened);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Continue without a project") && host.continueWithoutProject) {
        host.continueWithoutProject();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Work in the Advanced workspace on the built-in scene. Nothing is saved until you save it "
                          "as a project.");
    }
    if (m.firstRun) {
        ImGui::Spacing();
        muted(m.firstRunText, true);
    }
    ImGui::EndGroup();

    const float top = ImGui::GetCursorPosY() + 8.0f;
    const float width = ImGui::GetWindowWidth() - pad * 2.0f;
    ImGui::SetCursorPos(ImVec2(pad, top));
    ImGui::BeginChild("##home-left", ImVec2(width * 0.38f, -pad), ImGuiChildFlags_None);
    heading("Recent");
    if (m.recent.empty()) {
        muted("Projects you open appear here.");
    }
    for (const RecentCard& r : m.recent) {
        ImGui::PushID(r.file.string().c_str());
        if (r.missing) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.textDisabled);
            ImGui::TextUnformatted(r.name.c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine();
            const std::string tip = r.missingText + "\n" + r.file.string();
            kit::chip("missing", "Missing", 0, p.warning, tip.c_str());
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
            if (ImGui::Selectable(r.name.c_str(), false)) {
                (void)c.openRecent(r.file);
            }
            ImGui::EndDisabled();
            kit::gateTooltip(gateOf(state.open));
        }
        muted("  " + r.location + (r.lastOpened.empty() ? std::string() : "  \xc2\xb7  " + r.lastOpened));
        ImGui::PopID();
    }
    heading("Start here");
    for (const StartHereCard& s : m.startHere) {
        ImGui::PushID(s.id.c_str());
        if (ImGui::Selectable(s.title.c_str())) {
            if (s.id == "describe") {
                openNewProjectSheet(ui);
                ui.start = static_cast<int>(StartingPoint::Describe);
            } else if (s.id == "basics" && host.openHelp) {
                host.openHelp();
            }
        }
        muted("  " + s.body, true);
        ImGui::PopID();
    }
    ImGui::EndChild();

    ImGui::SetCursorPos(ImVec2(pad + width * 0.38f + 24.0f, top));
    ImGui::BeginChild("##home-right", ImVec2(0.0f, -pad), ImGuiChildFlags_None);
    heading("Examples");
    const kit::Segment filters[] = {{"All"}, {"Live"}, {"Offline"}};
    if (const int picked = kit::segmented("example-filter", filters, 3, static_cast<int>(ui.filter)); picked >= 0) {
        ui.filter = static_cast<ExampleFilter>(picked);
    }
    ImGui::SameLine();
    muted(std::to_string(m.exampleCount) + " examples");
    for (const ExampleGroup& g : m.examples) {
        if (!ImGui::CollapsingHeader(g.category.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
            continue;
        }
        for (const ExampleCard& e : g.cards) {
            ImGui::PushID(static_cast<int>(e.index));
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(e.name.c_str());
            if (ImGui::IsItemHovered() && !e.tooltip.empty()) {
                ImGui::SetTooltip("%s", e.tooltip.c_str());
            }
            if (!e.status.empty()) {
                ImGui::SameLine();
                kit::chip("status", e.status, 0, e.canOpen ? p.textMuted : p.warning, e.tooltip.c_str());
            }
            ImGui::SameLine();
            const session::Gate start = !e.canStart ? gateOf(false, e.unavailableReason)
                                        : !kStartFromExampleAvailable
                                            ? gateOf(false, kStartFromExampleUnavailable)
                                            : gateOf(state.newProject);
            if (kit::gatedButton("Start a project from this", start)) {
                openNewProjectSheet(ui, e.index);
            }
            ImGui::SameLine();
            const session::Gate openGate = !e.canOpen ? gateOf(false, e.unavailableReason) : gateOf(state.open);
            if (kit::gatedButton("Open example", openGate)) {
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
    const bool wanted = ui.newSheet;
    if (!beginSheet(host, "New Project##studio", wanted, 560.0f)) {
        return;
    }
    ui.newSheet = false;
    bool close = false;
    ImGui::InputText("Name", ui.name.data(), ui.name.size());
    const fs::path location = c.settings().projectsLocation;
    muted("Location: " + displayLocation(location, c.settings().home));
    ImGui::SameLine();
    if (ImGui::SmallButton("Change in Settings") && host.openSettings) {
        host.openSettings();
    }
    if (const std::string name = cleanProjectName(ui.name.data()); !name.empty()) {
        muted("Creates " + displayLocation(projectFileFor(location, name).parent_path(), c.settings().home));
    }
    ImGui::Separator();
    ImGui::TextUnformatted("Start with");
    ImGui::RadioButton("An empty world", &ui.start, static_cast<int>(StartingPoint::Empty));
    ImGui::BeginDisabled(!kStartFromExampleAvailable);
    ImGui::RadioButton("An example", &ui.start, static_cast<int>(StartingPoint::FromExample));
    ImGui::EndDisabled();
    kit::gateTooltip(gateOf(kStartFromExampleAvailable, kStartFromExampleUnavailable));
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
    ImGui::TextUnformatted(ui.music.empty() ? "Music: none (optional)"
                                            : ("Music: " + fs::path(ui.music).filename().string()).c_str());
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
        kit::errorBlock({}, ui.sheetError, {});
    }
    ImGui::Spacing();
    if (kit::gatedButton("Create", gateOf(problem.empty(), problem))) {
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
            close = true;
        } else {
            ui.sheetError = "Studio is busy with another project action";
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ui.sheetError.clear();
        close = true;
    }
    endSheet(host, close);
}

// ---- Save As (scratch work, File > Save Project As) ----

void drawSaveAsSheet(ProjectController& c, SurfaceState& ui, const SurfaceHost& host) {
    const bool wanted = ui.saveAsSheet;
    if (!beginSheet(host, "Save as a Project##studio", wanted, 480.0f)) {
        return;
    }
    ui.saveAsSheet = false;
    bool close = false;
    ImGui::InputText("Name", ui.copyName.data(), ui.copyName.size());
    const std::string problem = projectNameProblem(ui.copyName.data());
    muted("In " + displayLocation(c.settings().projectsLocation, c.settings().home));
    if (kit::gatedButton("Save", gateOf(problem.empty(), problem))) {
        (void)c.saveAs({}, ui.copyName.data());
        close = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        close = true;
    }
    endSheet(host, close);
}

// ---- a flow's question ----

void drawAsk(ProjectController& c, SurfaceState& ui, const SurfaceHost& host) {
    const std::optional<Ask>& ask = c.pendingAsk();
    if (!beginSheet(host, "Question##studio-ask", ask.has_value(), 520.0f)) {
        return;
    }
    if (!ask) {
        endSheet(host, true); // the flow ended while the sheet was up
        return;
    }
    bool close = false;
    {
        kit::StrongScope strong;
        ImGui::TextUnformatted(ask->title.c_str());
    }
    ImGui::Spacing();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
    ImGui::TextUnformatted(ask->body.c_str());
    ImGui::PopTextWrapPos();
    std::optional<Answer> answer;
    if (ui.copySheet) {
        ImGui::Separator();
        ImGui::InputText("Name of the copy", ui.copyName.data(), ui.copyName.size());
        const std::string problem = projectNameProblem(ui.copyName.data());
        muted("In " + displayLocation(c.settings().projectsLocation, c.settings().home));
        if (kit::gatedButton("Save the Copy", gateOf(problem.empty(), problem))) {
            ui.copySheet = false;
            answer = Answer{Choice::SaveACopy, projectFileFor(c.settings().projectsLocation, ui.copyName.data())};
        }
        ImGui::SameLine();
        if (ImGui::Button("Back")) {
            ui.copySheet = false;
        }
    } else {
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
            } else {
                answer = Answer{choice, {}};
            }
            break;
        }
    }
    if (answer) {
        close = true;
    }
    endSheet(host, close);
    if (answer) {
        c.answer(*answer); // after the sheet has closed: the flow may ask its next question at once
    }
}

// ---- the Open-failed sheet, and every other failure ----

void drawFailure(ProjectController& c, const AppState& state, const SurfaceHost& host) {
    const std::optional<FlowFailure>& f = c.failure();
    if (!beginSheet(host, "Problem##studio-failure", f.has_value(), 620.0f)) {
        return;
    }
    if (!f) {
        endSheet(host, true);
        return;
    }
    bool close = false;
    {
        kit::StrongScope strong;
        ImGui::TextUnformatted(f->title.c_str());
    }
    if (!f->path.empty()) {
        kit::monoText(f->path.string(), palette().textMuted);
    }
    ImGui::Spacing();
    kit::errorBlock(f->error.code, f->error.message, f->error.recovery,
                    f->error.details.is_object() ? f->error.details.value("pointer", std::string{}) : std::string{});
    if (f->kind == FailureKind::OpenFailed) {
        muted(state.phase == AppPhase::Home ? "No project is open now."
                                            : "The project that was open is still open, unchanged.");
    }
    const nlohmann::json& findings = c.checkResult();
    if (findings.is_object()) {
        ImGui::Separator();
        ImGui::TextUnformatted(findings.value("valid", false) ? "Check: no errors" : "Check: errors found");
        if (const auto list = findings.find("findings"); list != findings.end() && list->is_array()) {
            ImGui::BeginChild("##findings", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 8),
                              ImGuiChildFlags_Borders);
            for (const nlohmann::json& one : *list) {
                kit::errorBlock(one.value("code", std::string{}), one.value("message", std::string{}),
                                one.value("severity", std::string{}), one.value("pointer", std::string{}));
            }
            ImGui::EndChild();
        }
    }
    ImGui::Spacing();
    bool openAnother = false;
    if (f->kind == FailureKind::OpenFailed && !f->path.empty()) {
        if (kit::gatedButton("Check This Project", gateOf(!c.busy(), "Busy"))) {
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
        openAnother = ImGui::Button("Open Another...");
    }
    ImGui::SameLine();
    if (openAnother || ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        close = true;
    }
    endSheet(host, close);
    if (close) {
        c.dismissFailure();
        c.dismissCheck();
    }
    if (openAnother && host.pickProjectFile) {
        host.pickProjectFile([&c](std::string path) {
            if (!path.empty()) {
                (void)c.open(path);
            }
        });
    }
}

// ---- banners: a strip across the top of the workspace area ----

void drawBanners(ProjectController& c, StudioStore& store, const AppState& state, SurfaceState& ui) {
    if (state.banners.empty() || state.phase != AppPhase::Project) {
        return;
    }
    const Palette& p = palette();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float row = ImGui::GetFrameHeightWithSpacing();
    const float width = std::min(vp->WorkSize.x - 32.0f, 960.0f);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + (vp->WorkSize.x - width) * 0.5f, vp->WorkPos.y + 6.0f));
    ImGui::SetNextWindowSize(ImVec2(width, row * static_cast<float>(state.banners.size()) + 10.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, p.raised);
    ImGui::PushStyleColor(ImGuiCol_Border, p.borderStrong);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##studio-banners", nullptr, flags)) {
        if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
            ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        }
        for (const Banner& b : state.banners) {
            ImGui::PushID(static_cast<int>(b.kind));
            ImGui::AlignTextToFramePadding();
            const bool warn = b.kind == BannerKind::Degraded || b.kind == BannerKind::ReadOnly;
            ImGui::PushStyleColor(ImGuiCol_Text, warn ? p.warning : p.accent);
            ImGui::TextUnformatted(warn ? kit::icon::kWarning : kit::icon::kInfo);
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::TextUnformatted(b.text.c_str());
            ImGui::SameLine();
            switch (b.kind) {
            case BannerKind::Example:
            case BannerKind::ReadOnly:
                if (ImGui::SmallButton("Save a Copy...")) {
                    (void)c.save();
                }
                break;
            case BannerKind::Scratch:
                if (ImGui::SmallButton("Save as a Project...")) {
                    openSaveAsSheet(ui, "Untitled");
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
    ImGui::PopStyleColor(2);
}

// ---- Opening ----

void drawOpening(const AppState& state) {
    if (state.phase != AppPhase::Opening) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::Begin("##studio-opening", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoInputs)) {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        ImGui::Text("%s Opening %s%s%s", kit::icon::kBusy, state.openingName.c_str(),
                    state.openingStage.empty() ? "" : ": ", state.openingStage.c_str());
    }
    ImGui::End();
}

// ---- Overview: docked into the shell's Overview tree ----

void drawOverview(ProjectController& c, StudioStore& store, const AppState& state, const SurfaceHost& host,
                  ImGuiID dockspace) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar;
    ImGui::SetNextWindowClass(&cls);
    ImGui::SetNextWindowDockID(dockspace, ImGuiCond_Always);
    if (!ImGui::Begin("Overview###studio-overview", nullptr, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    const Palette& p = palette();
    const OverviewModel m = buildOverview(state, c.projectState(), c.settings().home, c.settings().manualOnly);
    ImGui::Dummy(ImVec2(0, static_cast<float>(state.banners.size()) * ImGui::GetFrameHeightWithSpacing()));
    {
        kit::StrongScope strong;
        ImGui::TextUnformatted(m.title.c_str());
    }
    ImGui::SameLine();
    kit::chip("save-state", m.saveState, 0, state.dirty ? p.warning : p.textMuted);
    kit::monoText(m.location, p.textMuted);

    heading("What's in it");
    if (m.facts.empty()) {
        muted("Reading the project...");
    }
    for (const std::string& f : m.facts) {
        ImGui::BulletText("%s", f.c_str());
    }
    heading("Needs attention");
    if (m.attention.empty()) {
        muted("Nothing needs attention.");
    }
    for (const std::string& a : m.attention) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
        ImGui::TextUnformatted(kit::icon::kWarning);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextWrapped("%s", a.c_str());
    }
    if (c.checkResult().is_object() && !c.failure()) {
        heading("Check");
        const nlohmann::json& r = c.checkResult();
        ImGui::TextUnformatted(r.value("valid", false) ? "No errors." : "Errors found:");
        if (const auto list = r.find("findings"); list != r.end() && list->is_array()) {
            for (const nlohmann::json& one : *list) {
                kit::errorBlock(one.value("code", std::string{}), one.value("message", std::string{}), {},
                                one.value("pointer", std::string{}));
            }
        }
        if (ImGui::SmallButton("Clear the check")) {
            c.dismissCheck();
        }
    }
    heading("Latest results");
    muted(m.resultsNote, true);
    heading("Next");
    for (std::size_t i = 0; i < m.next.size(); ++i) {
        const OverviewAction& a = m.next[i];
        if (i > 0) {
            ImGui::SameLine();
        }
        const session::Gate g = gateOf(a.enabled && !c.busy(), a.enabled ? std::string("Busy") : a.reason);
        ImGui::PushID(a.id.c_str());
        const bool pressed = kit::gatedButton(a.label.c_str(), g);
        ImGui::PopID();
        if (!pressed) {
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

void openSaveAsSheet(SurfaceState& ui, const std::string& suggestedName) {
    std::snprintf(ui.copyName.data(), ui.copyName.size(), "%s", suggestedName.c_str());
    ui.saveAsSheet = true;
}

bool drawProjectWorkspace(ProjectController& controller, StudioStore& store, SurfaceState& ui, const SurfaceHost& host,
                          shell::WorkspaceId id, ImGuiID dockspace) {
    (void)ui;
    if (id != shell::WorkspaceId::Overview) {
        return false;
    }
    drawOverview(controller, store, controller.appState(), host, dockspace);
    return true;
}

void drawProjectSurfaces(ProjectController& controller, StudioStore& store, SurfaceState& ui, const SurfaceHost& host) {
    const AppState state = controller.appState();
    if (controller.takeReopenSheet()) {
        ui.newSheet = true;
        ui.sheetError = "Choose another name: that one is taken.";
    }
    if (state.phase == AppPhase::Home && store.workspace.current == shell::WorkspaceId::Home) {
        drawHome(controller, state, ui, host);
    }
    drawBanners(controller, store, state, ui);
    drawOpening(state);
    drawNewProjectSheet(controller, ui, host);
    drawSaveAsSheet(controller, ui, host);
    drawAsk(controller, ui, host);
    drawFailure(controller, state, host);
}

} // namespace avgen::ui::studio
