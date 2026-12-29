#include "ui/studio/project_surfaces.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/studio/project_assets.hpp"
#include "ui/studio/overview_model.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/theme.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cfloat>
#include <cstdio>

namespace avgen::ui::studio {

namespace fs = std::filesystem;

namespace {

constexpr const char* kSheetModal = "project-sheet";

session::Gate gateOf(const ActionGate& a) {
    return a.enabled ? session::Gate::ok() : session::Gate{session::GateState::Disabled, a.reason, {}};
}

session::Gate gateOf(bool enabled, const std::string& reason) { return gateOf(ActionGate{enabled, reason}); }

// A section heading: a section gap above it (not at the top of its region), strong, a rule under it, and a group gap
// before the rows it heads, so it groups with what it heads (ADR-2663).
void heading(const char* text) {
    if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1.0f) {
        kit::gap(kit::Gap::Section);
    }
    kit::strong(text);
    ImGui::Separator();
    kit::gap(kit::Gap::Group);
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
    case Choice::OpenRecovered: return "Open the Recovered Version";
    case Choice::OpenSaved: return "Open the Last Saved One";
    }
    return "OK";
}

// A sheet is app-modal through the kit's one dialog (ADR-2663): the shell's policy first, released when it closes, and
// any dialog opened from it (Settings) nested on top of it (ADR-2661).
bool beginSheet(const SurfaceHost& host, const char* id, bool wanted, float width = 0.0f) {
    return kit::beginDialog(host.modals, kSheetModal, id, wanted, width);
}

void endSheet(const SurfaceHost& host, bool close) { kit::endDialog(host.modals, kSheetModal, close); }

// A sheet's width, in points: the tokens' padding plus a form that fits a long folder path.
constexpr float kSheetWidth = 600.0f;
constexpr float kQuestionWidth = 480.0f;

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
    // In front of the shell's own Home placeholder when it appears, and never again: brought forward every frame it
    // buried every floating window under it (Settings opened from Home was behind the page, ADR-2661). The
    // placeholder never comes forward itself (NoBringToFrontOnFocus), and neither does Home.
    if (ImGui::IsWindowAppearing()) {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    }
    const Palette& p = palette();
    const kit::Metrics& km = kit::metrics();
    const HomeModel m = c.home(ui.filter);
    const float pad = 32.0f;
    ImGui::SetCursorPos(ImVec2(pad, pad));
    ImGui::BeginGroup();
    kit::title("AV Gen Studio");
    if (state.closedFromElsewhere) {
        kit::gap(kit::Gap::Group);
        kit::row();
        ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
        ImGui::Text("%s The project was closed by %s.", kit::icon::kInfo, state.closedFromElsewhere->c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::Button("Dismiss##closed")) {
            c.dismissClosedNotice();
        }
    }
    kit::gap(kit::Gap::Group);
    // The actions, one row of full-height buttons: New Project is the primary one.
    if (kit::dialogButton("New Project...", true, gateOf(state.newProject))) {
        openNewProjectSheet(ui);
    }
    ImGui::SameLine();
    if (kit::dialogButton("Open...", false, gateOf(state.open)) && host.pickProjectFile) {
        host.pickProjectFile([&c](std::string path) {
            if (!path.empty()) {
                (void)c.open(path);
            }
        });
    }
    if (m.continueCard) {
        ImGui::SameLine();
        const std::string label = "Continue " + m.continueCard->name + "##continue";
        if (kit::dialogButton(label.c_str(), false, gateOf(state.open))) {
            (void)c.openRecent(m.continueCard->file);
        }
        if (!m.continueCard->lastOpened.empty() && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Last opened %s", m.continueCard->lastOpened.c_str());
        }
    }
    ImGui::SameLine();
    if (kit::dialogButton("Continue Without a Project") && host.continueWithoutProject) {
        host.continueWithoutProject();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Work in the Advanced workspace on the built-in scene. Nothing is saved until you save it as "
                          "a project.");
    }
    if (m.firstRun) {
        kit::gap(kit::Gap::Group);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 640.0f);
        kit::muted(m.firstRunText);
        ImGui::PopTextWrapPos();
    }
    ImGui::EndGroup();

    const float top = ImGui::GetCursorPosY() + km.gapSection;
    const float width = ImGui::GetWindowWidth() - pad * 2.0f;
    const float leftWidth = std::floor(width * 0.38f);
    const float gutter = 32.0f;
    ImGui::SetCursorPos(ImVec2(pad, top));
    ImGui::BeginChild("##home-left", ImVec2(leftWidth, -pad), ImGuiChildFlags_None);
    heading("Recent");
    if (m.recent.empty()) {
        kit::muted("Projects you open appear here.");
    }
    for (const RecentCard& r : m.recent) {
        ImGui::PushID(r.file.string().c_str());
        const std::string detail = r.location + (r.lastOpened.empty() ? std::string() : "  \xc2\xb7  " + r.lastOpened);
        if (r.missing) {
            kit::row();
            ImGui::PushStyleColor(ImGuiCol_Text, p.textDisabled);
            ImGui::TextUnformatted(r.name.c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine();
            const std::string tip = r.missingText + "\n" + r.file.string();
            kit::chip("missing", "Missing", 0, p.warning, tip.c_str());
            // Locate and Remove at the row's right edge, full height.
            const float locateW = ImGui::CalcTextSize("Locate...").x + 2.0f * km.framePadX;
            const float removeW = ImGui::CalcTextSize("Remove").x + 2.0f * km.framePadX;
            ImGui::SameLine(std::max(ImGui::GetCursorPosX(), ImGui::GetContentRegionMax().x - locateW - removeW -
                                                                  ImGui::GetStyle().ItemSpacing.x));
            if (ImGui::Button("Locate...") && host.pickProjectFile) {
                const fs::path from = r.file;
                host.pickProjectFile([&c, from](std::string path) {
                    if (!path.empty()) {
                        (void)c.locate(from, path);
                    }
                });
            }
            ImGui::SameLine();
            if (ImGui::Button("Remove")) {
                (void)c.removeRecent(r.file);
            }
            kit::caption(detail);
        } else {
            // One selectable over both lines: the name, and where it is and when it was opened under it.
            const ImVec2 at = ImGui::GetCursorPos();
            const float h = ImGui::GetTextLineHeight() + km.fontCaption + 6.0f;
            ImGui::BeginDisabled(!state.open.enabled);
            if (ImGui::Selectable("##recent", false, ImGuiSelectableFlags_AllowOverlap, ImVec2(0.0f, h))) {
                (void)c.openRecent(r.file);
            }
            ImGui::EndDisabled();
            kit::gateTooltip(gateOf(state.open));
            if (state.open.enabled && ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", r.file.string().c_str());
            }
            const ImVec2 after = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(at.x + 4.0f, at.y + 1.0f));
            ImGui::TextUnformatted(r.name.c_str());
            ImGui::SetCursorPos(ImVec2(at.x + 4.0f, ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + 1.0f));
            kit::caption(detail);
            ImGui::SetCursorPos(after);
        }
        ImGui::PopID();
    }
    heading("Start Here");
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
        ImGui::Indent(4.0f);
        kit::caption(s.body, true);
        ImGui::Unindent(4.0f);
        kit::gap(kit::Gap::Group);
        ImGui::PopID();
    }
    ImGui::EndChild();

    ImGui::SetCursorPos(ImVec2(pad + leftWidth + gutter, top));
    ImGui::BeginChild("##home-right", ImVec2(0.0f, -pad), ImGuiChildFlags_None);
    heading("Examples");
    const kit::Segment filters[] = {{"All"}, {"Live"}, {"Offline"}};
    if (const int picked = kit::segmented("example-filter", filters, 3, static_cast<int>(ui.filter)); picked >= 0) {
        ui.filter = static_cast<ExampleFilter>(picked);
    }
    ImGui::SameLine();
    kit::muted(std::to_string(m.exampleCount) + " examples");
    kit::gap(kit::Gap::Group);
    // Each example is a row of a table: its name (and status) on the left, its two actions aligned in a column on the
    // right, so the buttons line up down the list instead of following each name's length.
    const float startW = ImGui::CalcTextSize("Start a Project...").x + 2.0f * km.framePadX;
    const float openW = ImGui::CalcTextSize("Open Example").x + 2.0f * km.framePadX;
    for (const ExampleGroup& g : m.examples) {
        if (!ImGui::CollapsingHeader(g.category.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
            continue;
        }
        const std::string tableId = "##examples-" + g.category;
        if (!ImGui::BeginTable(tableId.c_str(), 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
            continue;
        }
        ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("actions", ImGuiTableColumnFlags_WidthFixed,
                                startW + openW + ImGui::GetStyle().ItemSpacing.x);
        for (const ExampleCard& e : g.cards) {
            ImGui::PushID(static_cast<int>(e.index));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            kit::row();
            ImGui::TextUnformatted(e.name.c_str());
            if (ImGui::IsItemHovered() && !e.tooltip.empty()) {
                ImGui::SetTooltip("%s", e.tooltip.c_str());
            }
            if (!e.status.empty()) {
                ImGui::SameLine();
                kit::chip("status", e.status, 0, e.canOpen ? p.textMuted : p.warning, e.tooltip.c_str());
            }
            ImGui::TableNextColumn();
            const session::Gate start = !e.canStart ? gateOf(false, e.unavailableReason) : gateOf(state.newProject);
            if (kit::gatedButton("Start a Project...", start, ImVec2(startW, 0.0f))) {
                openNewProjectSheet(ui, e.index);
            }
            if (start.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip("A new project of your own, starting from this example");
            }
            ImGui::SameLine();
            const session::Gate openGate = !e.canOpen ? gateOf(false, e.unavailableReason) : gateOf(state.open);
            if (kit::gatedButton("Open Example", openGate, ImVec2(openW, 0.0f))) {
                (void)c.open(c.examples()[e.index].file, true);
            }
            if (openGate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip("Open the example itself; saving asks to save a copy");
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
    ImGui::End();
}

// ---- the New-project sheet ----

// The Location row (ADR-2660): the folder the person chose, read-only, and Choose... for the native folder chooser.
// There is no default folder; when nothing has been chosen the field says so and Create waits for it.
void locationRow(ProjectController& c, SurfaceState& ui, const SurfaceHost& host, float column) {
    const float chooseWidth = ImGui::CalcTextSize("Choose...").x + 2.0f * kit::metrics().dialogButtonPadX;
    kit::formLabel("Location", column,
                   ImGui::GetContentRegionAvail().x - column - ImGui::GetStyle().ItemSpacing.x * 2.0f - chooseWidth);
    std::string shown = ui.location.empty() ? std::string() : displayLocation(ui.location, c.settings().home);
    // A path too long for the field keeps its end, the folder the project goes in, as Finder does: ".../Shows/2027".
    const float fieldInner = ImGui::CalcItemWidth() - 2.0f * ImGui::GetStyle().FramePadding.x;
    while (ImGui::CalcTextSize(shown.c_str()).x > fieldInner) {
        const std::size_t from = shown.rfind("...", 0) == 0 ? 4 : 1;
        const std::size_t cut = shown.find('/', from);
        if (cut == std::string::npos) {
            break;
        }
        shown = ".../" + shown.substr(cut + 1);
    }
    ImGui::BeginDisabled(true);
    ImGui::InputTextWithHint("##location", "Choose a folder for the project", shown.data(), shown.size() + 1,
                             ImGuiInputTextFlags_ReadOnly);
    ImGui::EndDisabled();
    if (!ui.location.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", ui.location.string().c_str());
    }
    ImGui::SameLine();
    if (ImGui::Button("Choose...##location", ImVec2(chooseWidth, 0.0f)) && host.pickFolder) {
        host.pickFolder(ui.location, [&ui](std::string folder) {
            if (!folder.empty()) {
                ui.location = folder;
            }
        });
    }
}

void seedLocation(ProjectController& c, SurfaceState& ui) {
    if (!ui.locationSeeded) {
        ui.locationSeeded = true;
        if (ui.location.empty()) {
            ui.location = c.suggestedLocation();
        }
    }
}

// The audio list of New Project: one or more files, one of them the project's own track, the others stems.
void drawAudioList(SurfaceState& ui, const SurfaceHost& host, float column) {
    const float addWidth = ImGui::CalcTextSize("Add...").x + 2.0f * kit::metrics().dialogButtonPadX;
    const auto add = [&](const char* id) {
        if (ImGui::Button(id, ImVec2(addWidth, 0.0f)) && host.pickAudioFiles) {
            host.pickAudioFiles([&ui](std::vector<std::string> paths) {
                for (std::string& path : paths) {
                    if (!path.empty() && std::ranges::find(ui.audio, path) == ui.audio.end()) {
                        ui.audio.push_back(std::move(path));
                    }
                }
                if (!ui.mainChosen) {
                    std::vector<fs::path> files(ui.audio.begin(), ui.audio.end());
                    ui.mainAudio = std::max(0, defaultMainTrack(files));
                }
            });
        }
    };
    if (ui.audio.empty()) {
        kit::formLabel("Music", column,
                       ImGui::GetContentRegionAvail().x - column - ImGui::GetStyle().ItemSpacing.x * 2.0f - addWidth);
        std::string none;
        ImGui::BeginDisabled(true);
        ImGui::InputTextWithHint("##music", "None (optional)", none.data(), none.size() + 1,
                                 ImGuiInputTextFlags_ReadOnly);
        ImGui::EndDisabled();
        ImGui::SameLine();
        add("Add...##music");
        return;
    }
    const bool several = ui.audio.size() > 1;
    const float removeWidth = ImGui::CalcTextSize("Remove").x + 2.0f * kit::metrics().dialogButtonPadX;
    const float roleWidth = several ? ImGui::CalcTextSize("Main track").x + ImGui::GetStyle().ItemSpacing.x : 0.0f;
    kit::formLabel("Music", column);
    std::size_t remove = ui.audio.size();
    for (std::size_t i = 0; i < ui.audio.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        if (i > 0) {
            kit::formIndent(column);
        }
        const std::string name = fs::path(ui.audio[i]).filename().string();
        if (several) {
            if (ImGui::RadioButton(name.c_str(), ui.mainAudio == static_cast<int>(i))) {
                ui.mainAudio = static_cast<int>(i);
                ui.mainChosen = true;
            }
            ImGui::SameLine(ImGui::GetContentRegionMax().x - removeWidth - roleWidth - ImGui::GetStyle().ItemSpacing.x * 2.0f);
            kit::caption(ui.mainAudio == static_cast<int>(i) ? "Main track" : "Stem");
        } else {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(name.c_str());
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", ui.audio[i].c_str());
        }
        ImGui::SameLine(ImGui::GetContentRegionMax().x - removeWidth);
        if (ImGui::Button("Remove", ImVec2(removeWidth, 0.0f))) {
            remove = i;
        }
        ImGui::PopID();
    }
    kit::formIndent(column);
    add("Add...##music");
    if (remove < ui.audio.size()) {
        const bool wasMain = ui.mainAudio == static_cast<int>(remove);
        ui.audio.erase(ui.audio.begin() + static_cast<std::ptrdiff_t>(remove));
        if (ui.audio.empty()) {
            ui.mainChosen = false;
            ui.mainAudio = 0;
        } else if (wasMain) {
            ui.mainChosen = false;
            std::vector<fs::path> files(ui.audio.begin(), ui.audio.end());
            ui.mainAudio = std::max(0, defaultMainTrack(files));
        } else if (static_cast<int>(remove) < ui.mainAudio) {
            --ui.mainAudio;
        }
    }
}

// The chosen files as the request: the main one is the music, the rest are stems in the order they were added.
void applyAudioChoice(const SurfaceState& ui, NewProjectRequest& r) {
    for (std::size_t i = 0; i < ui.audio.size(); ++i) {
        if (static_cast<int>(i) == ui.mainAudio) {
            r.music = ui.audio[i];
        } else {
            r.stems.emplace_back(ui.audio[i]);
        }
    }
}

void drawNewProjectSheet(ProjectController& c, SurfaceState& ui, const SurfaceHost& host) {
    const bool wanted = ui.newSheet;
    if (!beginSheet(host, "New Project##studio", wanted, kSheetWidth)) {
        return;
    }
    ui.newSheet = false;
    seedLocation(c, ui);
    bool close = false;
    const float column = kit::metrics().formLabelColumn;

    kit::formLabel("Name", column);
    if (ui.focusName) {
        ImGui::SetKeyboardFocusHere();
        ui.focusName = false;
    }
    ImGui::InputTextWithHint("##name", "Tide Garden", ui.name.data(), ui.name.size());
    locationRow(c, ui, host, column);
    const std::string name = cleanProjectName(ui.name.data());
    if (!name.empty() && !ui.location.empty()) {
        kit::formIndent(column);
        kit::caption("Creates " + displayLocation(projectFileFor(ui.location, name).parent_path(), c.settings().home) +
                     "/");
    }

    kit::gap(kit::Gap::Section);
    kit::formLabel("Start with", column);
    ImGui::RadioButton("An empty world", &ui.start, static_cast<int>(StartingPoint::Empty));
    kit::formIndent(column);
    ImGui::RadioButton("An example", &ui.start, static_cast<int>(StartingPoint::FromExample));
    if (ui.start == static_cast<int>(StartingPoint::FromExample)) {
        const auto& ex = c.examples();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-FLT_MIN);
        const char* preview = ui.example < ex.size() ? ex[ui.example].name.c_str() : "Choose an example";
        if (ImGui::BeginCombo("##example", preview)) {
            for (std::size_t i = 0; i < ex.size(); ++i) {
                if (!ex[i].hidden && ImGui::Selectable(ex[i].name.c_str(), i == ui.example)) {
                    ui.example = i;
                }
            }
            ImGui::EndCombo();
        }
    }
    if (!c.settings().manualOnly) {
        kit::formIndent(column);
        ImGui::RadioButton("Describe it now", &ui.start, static_cast<int>(StartingPoint::Describe));
        if (ui.start == static_cast<int>(StartingPoint::Describe)) {
            kit::formIndent(column);
            ImGui::InputTextMultiline("##describe", ui.description.data(), ui.description.size(),
                                      ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * 4.0f + 8.0f));
        }
    }

    kit::gap(kit::Gap::Group);
    drawAudioList(ui, host, column);

    if (!ui.sheetError.empty()) {
        kit::gap(kit::Gap::Group);
        kit::errorBlock({}, ui.sheetError, {});
    }
    std::string problem = projectNameProblem(ui.name.data());
    if (problem.empty() && ui.location.empty()) {
        problem = "Choose where the project goes";
    }
    if (problem.empty() && ui.start == static_cast<int>(StartingPoint::FromExample) && ui.example >= c.examples().size()) {
        problem = "Choose the example to start from";
    }
    const kit::DialogButton buttons[] = {
        {"Cancel", kit::ButtonRole::Cancel, session::Gate::ok()},
        {"Create", kit::ButtonRole::Primary, gateOf(problem.empty(), problem)},
    };
    const int pressed = kit::dialogFooter(buttons);
    if (pressed == 1) {
        NewProjectRequest r;
        r.name = ui.name.data();
        r.location = ui.location;
        r.start = static_cast<StartingPoint>(ui.start);
        if (r.start == StartingPoint::FromExample && ui.example < c.examples().size()) {
            r.example = c.examples()[ui.example].file;
        }
        r.description = ui.description.data();
        applyAudioChoice(ui, r);
        if (c.newProject(std::move(r))) {
            ui.sheetError.clear();
            close = true;
        } else if (!c.failure()) {
            ui.sheetError = "Studio is busy with another project action";
        } else {
            close = true; // the failure sheet says why
        }
    } else if (pressed == 0) {
        ui.sheetError.clear();
        close = true;
    }
    endSheet(host, close);
}

// ---- Save As (scratch work, File > Save Project As) ----

void drawSaveAsSheet(ProjectController& c, SurfaceState& ui, const SurfaceHost& host) {
    const bool wanted = ui.saveAsSheet;
    if (!beginSheet(host, "Save as a Project##studio", wanted, kSheetWidth)) {
        return;
    }
    ui.saveAsSheet = false;
    seedLocation(c, ui);
    bool close = false;
    const float column = kit::metrics().formLabelColumn;
    kit::formLabel("Name", column);
    if (ui.focusName) {
        ImGui::SetKeyboardFocusHere();
        ui.focusName = false;
    }
    ImGui::InputText("##save-as-name", ui.copyName.data(), ui.copyName.size());
    locationRow(c, ui, host, column);
    std::string problem = projectNameProblem(ui.copyName.data());
    if (problem.empty() && ui.location.empty()) {
        problem = "Choose where the project goes";
    }
    if (const std::string name = cleanProjectName(ui.copyName.data()); !name.empty() && !ui.location.empty()) {
        kit::formIndent(column);
        kit::caption("Saves to " + displayLocation(projectFileFor(ui.location, name).parent_path(), c.settings().home) +
                     "/");
    }
    const kit::DialogButton buttons[] = {
        {"Cancel", kit::ButtonRole::Cancel, session::Gate::ok()},
        {"Save", kit::ButtonRole::Primary, gateOf(problem.empty(), problem)},
    };
    const int pressed = kit::dialogFooter(buttons);
    if (pressed == 1) {
        (void)c.saveAs(ui.location, ui.copyName.data());
        close = true;
    } else if (pressed == 0) {
        close = true;
    }
    endSheet(host, close);
}

// ---- a flow's question ----

kit::ButtonRole roleOf(Choice c, bool first) {
    switch (c) {
    case Choice::Cancel: return kit::ButtonRole::Cancel;
    case Choice::DontSave: return kit::ButtonRole::Destructive;
    default: return first ? kit::ButtonRole::Primary : kit::ButtonRole::Secondary;
    }
}

void drawAsk(ProjectController& c, SurfaceState& ui, const SurfaceHost& host) {
    const std::optional<Ask>& ask = c.pendingAsk();
    if (!beginSheet(host, "Question##studio-ask", ask.has_value(), kQuestionWidth)) {
        return;
    }
    if (!ask) {
        endSheet(host, true); // the flow ended while the sheet was up
        return;
    }
    bool close = false;
    kit::title(ask->title);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(ask->body.c_str());
    ImGui::PopTextWrapPos();
    std::optional<Answer> answer;
    if (ui.copySheet) {
        seedLocation(c, ui);
        kit::gap(kit::Gap::Group);
        const float column = kit::metrics().formLabelColumn;
        kit::formLabel("Name", column);
        ImGui::InputText("##copy-name", ui.copyName.data(), ui.copyName.size());
        locationRow(c, ui, host, column);
        std::string problem = projectNameProblem(ui.copyName.data());
        if (problem.empty() && ui.location.empty()) {
            problem = "Choose where the copy goes";
        }
        const kit::DialogButton buttons[] = {
            {"Back", kit::ButtonRole::Cancel, session::Gate::ok()},
            {"Save the Copy", kit::ButtonRole::Primary, gateOf(problem.empty(), problem)},
        };
        const int pressed = kit::dialogFooter(buttons);
        if (pressed == 1) {
            ui.copySheet = false;
            answer = Answer{Choice::SaveACopy, projectFileFor(ui.location, ui.copyName.data())};
        } else if (pressed == 0) {
            ui.copySheet = false;
        }
    } else {
        std::vector<kit::DialogButton> buttons;
        for (std::size_t i = 0; i < ask->choices.size(); ++i) {
            buttons.push_back({choiceLabel(ask->choices[i]), roleOf(ask->choices[i], i == 0), session::Gate::ok()});
        }
        if (const int pressed = kit::dialogFooter(buttons); pressed >= 0) {
            const Choice choice = ask->choices[static_cast<std::size_t>(pressed)];
            if (choice == Choice::SaveACopy) {
                ui.copySheet = true;
                ui.locationSeeded = false;
                std::snprintf(ui.copyName.data(), ui.copyName.size(), "%s copy", c.appState().name.c_str());
            } else {
                answer = Answer{choice, {}};
            }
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
    if (!beginSheet(host, "Problem##studio-failure", f.has_value(), kSheetWidth)) {
        return;
    }
    if (!f) {
        endSheet(host, true);
        return;
    }
    bool close = false;
    kit::title(f->title);
    if (!f->path.empty()) {
        kit::monoText(f->path.string(), palette().textMuted);
    }
    kit::gap(kit::Gap::Group);
    kit::errorBlock(f->error.code, f->error.message, f->error.recovery,
                    f->error.details.is_object() ? f->error.details.value("pointer", std::string{}) : std::string{});
    if (f->kind == FailureKind::OpenFailed) {
        kit::muted(state.phase == AppPhase::Home ? "No project is open now."
                                                 : "The project that was open is still open, unchanged.");
    }
    const nlohmann::json& findings = c.checkResult();
    if (findings.is_object()) {
        kit::gap(kit::Gap::Group);
        kit::strong(findings.value("valid", false) ? "Check: no errors" : "Check: errors found");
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
    const bool openFailed = f->kind == FailureKind::OpenFailed && !f->path.empty();
    std::vector<kit::DialogButton> buttons = {
        {"Copy Details", kit::ButtonRole::Auxiliary, session::Gate::ok()},
        {"Close", openFailed ? kit::ButtonRole::Cancel : kit::ButtonRole::Primary, session::Gate::ok()},
    };
    if (openFailed) {
        buttons.push_back({"Check This Project", kit::ButtonRole::Secondary, gateOf(!c.busy(), "Studio is busy")});
        buttons.push_back({"Show in Finder", kit::ButtonRole::Auxiliary, session::Gate::ok()});
        buttons.push_back({"Open Another...", kit::ButtonRole::Primary, session::Gate::ok()});
    }
    bool openAnother = false;
    const int pressed = kit::dialogFooter(buttons);
    if (pressed >= 0) {
        const std::string pressedLabel = buttons[static_cast<std::size_t>(pressed)].label;
        if (pressedLabel == "Copy Details" && host.copyText) {
            host.copyText(failureDetailsText(*f));
        } else if (pressedLabel == "Close") {
            close = true;
        } else if (pressedLabel == "Check This Project") {
            (void)c.check(f->path);
        } else if (pressedLabel == "Show in Finder" && host.revealInFinder) {
            host.revealInFinder(f->path.parent_path());
        } else if (pressedLabel == "Open Another...") {
            openAnother = true;
            close = true;
        }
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

// ---- banners: handed to the shell's strip between the project bar and the workspace ----
// The shell (ADR-2293) lays the strip out so it takes its height from the work area: a banner pushes the
// workspace down and never covers it. This builds the rows and their actions; it draws nothing itself.

} // namespace

std::vector<shell::ShellBanner> projectBanners(ProjectController& c, StudioStore& store, SurfaceState& ui) {
    std::vector<shell::ShellBanner> out;
    const AppState state = c.appState();
    if (state.banners.empty() || state.phase != AppPhase::Project) {
        return out;
    }
    for (const Banner& b : state.banners) {
        shell::ShellBanner row;
        const bool warn = b.kind == BannerKind::Degraded || b.kind == BannerKind::Warnings ||
                          b.kind == BannerKind::ReadOnly;
        row.tone = warn ? shell::ShellBanner::Tone::Warning : shell::ShellBanner::Tone::Info;
        row.text = b.text;
        switch (b.kind) {
        case BannerKind::Example:
        case BannerKind::ReadOnly:
            row.actions.push_back({"Save a Copy...", [&c] { (void)c.save(); }});
            break;
        case BannerKind::Scratch:
            row.actions.push_back({"Save as a Project...", [&ui] { openSaveAsSheet(ui, "Untitled"); }});
            break;
        case BannerKind::Degraded:
        case BannerKind::Warnings:
            if (b.kind == BannerKind::Degraded) {
                row.actions.push_back({"Check Again", [&c] { (void)c.refreshAssets(); }});
            }
            row.actions.push_back({"Review", [&store] { (void)store.setWorkspace(shell::WorkspaceId::Overview); }});
            row.actions.push_back({"Dismiss", [&c] { c.dismissDegraded(); }});
            break;
        }
        out.push_back(std::move(row));
    }
    return out;
}

namespace {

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
        kit::busyGlyph();
        ImGui::SameLine();
        ImGui::Text("Opening %s%s%s", state.openingName.c_str(), state.openingStage.empty() ? "" : ": ",
                    state.openingStage.c_str());
    }
    ImGui::End();
}

// ---- Overview: docked into the shell's Overview tree ----

// ---- the creative direction's boxes (ADR-3203) ----

constexpr std::size_t kDirectionChars = 1000;
constexpr double kDirectionWait = 3.0; // seconds a commit may take to come back before the box shows the engine's text

std::size_t characters(std::string_view text) {
    std::size_t n = 0;
    for (const char c : text) {
        n += (static_cast<unsigned char>(c) & 0xC0) != 0x80 ? 1 : 0;
    }
    return n;
}

// The box stops accepting at the limit: a typed character or a paste that goes past it is cut back at once.
int directionEdited(ImGuiInputTextCallbackData* data) {
    if (characters(std::string_view(data->Buf, static_cast<std::size_t>(data->BufTextLen))) <= kDirectionChars) {
        return 0;
    }
    std::size_t seen = 0;
    int at = 0;
    for (; at < data->BufTextLen; ++at) {
        if ((static_cast<unsigned char>(data->Buf[at]) & 0xC0) != 0x80 && ++seen > kDirectionChars) {
            break;
        }
    }
    data->DeleteChars(at, data->BufTextLen - at);
    return 0;
}

bool blankText(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; });
}

void commitDirection(ProjectController& c, DirectionBox& box, const std::string& key) {
    const std::string text = box.buf.data();
    if (!c.setDirection(key, text)) {
        return;
    }
    box.edited = false;
    box.expecting = true;
    box.expect = blankText(text) ? std::string{} : text;
    box.expectUntil = ImGui::GetTime() + kDirectionWait;
}

// The five boxes, each with its status word and Keep beside it. They are always all five, in the same places: the status
// word changes and Keep enables, nothing appears or moves.
void drawDirection(ProjectController& c, StudioStore& store, SurfaceState& ui, const AppState& state,
                   const std::vector<DirectionRow>& rows) {
    const Palette& p = palette();
    const bool editable = !state.readOnly && !c.busy() && store.availability.gate(session::tool::project_write_creative_direction).enabled();
    const float colW = 96.0f;
    const float lineH = ImGui::GetTextLineHeight();
    const float boxH = lineH * 4.0f + ImGui::GetStyle().FramePadding.y * 2.0f;
    const float boxW = std::max(200.0f, ImGui::GetContentRegionAvail().x - colW - ImGui::GetStyle().ItemSpacing.x);
    for (std::size_t i = 0; i < rows.size() && i < ui.direction.size(); ++i) {
        const DirectionRow& row = rows[i];
        DirectionBox& box = ui.direction[i];
        if (box.project != c.documentId()) { // another project: the buffer is read again
            box = DirectionBox{};
            box.project = c.documentId();
        }
        // What the engine holds reaches the box only while the person is not in it and has typed nothing uncommitted.
        if (!box.wasActive && !box.edited) {
            if (box.expecting && (row.text == box.expect || ImGui::GetTime() > box.expectUntil)) {
                box.expecting = false;
            }
            if (!box.expecting && (!box.seeded || row.text != box.buf.data())) {
                std::snprintf(box.buf.data(), box.buf.size(), "%s", row.text.c_str());
                box.seeded = true;
            }
        }
        ImGui::TextUnformatted(row.label.c_str());
        const std::string id = "##direction-" + row.key;
        ImGui::BeginDisabled(!editable);
        const bool changed = ImGui::InputTextMultiline(id.c_str(), box.buf.data(), box.buf.size(), ImVec2(boxW, boxH),
                                                       ImGuiInputTextFlags_CallbackEdit, directionEdited);
        const bool active = ImGui::IsItemActive();
        const bool left = ImGui::IsItemDeactivatedAfterEdit();
        ImGui::EndDisabled();
        box.edited = box.edited || changed;
        if (left || (box.edited && box.wasActive && !active)) {
            commitDirection(c, box, row.key);
        }
        box.wasActive = active;
        box.drawnFrame = ImGui::GetFrameCount();
        // Typing in a box makes it the person's, as soon as they type.
        const std::string shownText = box.buf.data();
        std::string status = row.status;
        if (box.edited || (shownText != row.text && !box.expecting)) {
            status = blankText(shownText) ? "Empty" : "Yours";
        } else if (box.expecting) {
            status = blankText(box.expect) ? "Empty" : "Yours";
            if (row.text == box.expect) {
                status = row.status;
            }
        }
        ImGui::SameLine();
        ImGui::BeginGroup();
        kit::chip(("direction-status-" + row.key).c_str(), status, 0, status == "Draft" ? p.warning : p.textMuted);
        const bool canKeep = editable && status == "Draft" && !box.edited && !box.expecting;
        ImGui::BeginDisabled(!canKeep);
        if (ImGui::Button(("Keep##direction-" + row.key).c_str()) && canKeep) {
            (void)c.keepDirection(row.key);
            box.expecting = true;
            box.expect = row.text;
            box.expectUntil = ImGui::GetTime() + kDirectionWait;
        }
        ImGui::EndDisabled();
        ImGui::EndGroup();
    }
}

// ADR-3371: what the person said is right. Remove stays in reach however long the words are: they wrap beside it.
void drawApproved(ProjectController& c, StudioStore& store, const AppState& state, const std::vector<ApprovedRow>& rows) {
    const bool editable =
        !state.readOnly && !c.busy() && store.availability.gate(session::tool::project_withdraw_approval).enabled();
    const float buttonW = ImGui::CalcTextSize("Remove").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    for (const ApprovedRow& row : rows) {
        const float left = ImGui::GetCursorPosX();
        const float textW = std::max(120.0f, ImGui::GetContentRegionAvail().x - buttonW - ImGui::GetStyle().ItemSpacing.x);
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(left + textW);
        ImGui::TextUnformatted(row.thing.data(), row.thing.data() + row.thing.size());
        ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
        ImGui::TextUnformatted(row.words.data(), row.words.data() + row.words.size());
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        ImGui::SameLine(left + textW + ImGui::GetStyle().ItemSpacing.x);
        ImGui::BeginDisabled(!editable);
        if (ImGui::Button(("Remove##approved-" + row.id).c_str())) {
            (void)c.withdrawApproval(row.id);
        }
        ImGui::EndDisabled();
    }
}

// Typing that was never committed because its box stopped being drawn (another workspace, the window closing): committed
// here, once the box is a frame or two stale.
void flushDirection(ProjectController& c, SurfaceState& ui, const AppState& state) {
    static constexpr const char* kKeys[] = {"world", "mood", "look", "movement", "avoid"};
    for (std::size_t i = 0; i < ui.direction.size(); ++i) {
        DirectionBox& box = ui.direction[i];
        if (box.edited && box.project == c.documentId() && box.drawnFrame < ImGui::GetFrameCount() - 2 &&
            state.phase == AppPhase::Project) {
            box.wasActive = false;
            commitDirection(c, box, kKeys[i]);
        }
    }
}

void drawOverview(ProjectController& c, StudioStore& store, SurfaceState& ui, const AppState& state,
                  const SurfaceHost& host, ImGuiID dockspace) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar;
    ImGui::SetNextWindowClass(&cls);
    ImGui::SetNextWindowDockID(dockspace, ImGuiCond_Always);
    // A page, not a panel: the dialog padding all round. (It used to reserve a row per banner at its top as well,
    // but the banners have had a strip of their own since ADR-2293: that was an empty band over the title.)
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit::metrics().dialogPadX + 4.0f, kit::metrics().dialogPadX));
    const bool open = ImGui::Begin("Overview###studio-overview", nullptr, ImGuiWindowFlags_NoCollapse);
    ImGui::PopStyleVar();
    if (!open) {
        ImGui::End();
        return;
    }
    const Palette& p = palette();
    const OverviewModel m = buildOverview(state, c.projectState(), c.settings().home, c.settings().manualOnly);
    kit::title(m.title);
    ImGui::SameLine(0.0f, 12.0f);
    kit::chip("save-state", m.saveState, 0, state.dirty ? p.warning : p.textMuted);
    kit::monoText(m.location, p.textMuted);

    heading("What's in it");
    if (m.facts.empty()) {
        muted("Reading the project...");
    }
    for (const std::string& f : m.facts) {
        ImGui::BulletText("%s", f.c_str());
    }
    heading("Creative direction");
    drawDirection(c, store, ui, state, m.direction);
    if (!m.approved.empty()) {
        heading("Approved");
        drawApproved(c, store, state, m.approved);
    }
    if (!m.elsewhere.empty()) {
        heading("Outside this project");
        muted("The project uses these files where they are.");
        const bool idle = !c.busy() && !c.repairing() && !state.readOnly;
        const std::string tip = "Copies the file into the project and points the project at the copy. The original stays where it is.";
        ImGui::BeginDisabled(!idle);
        if (ImGui::Button("Import all")) {
            (void)c.importOutside({});
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("%s", tip.c_str());
        }
        for (const ElsewhereRow& row : m.elsewhere) {
            ImGui::BulletText("%s", row.text.c_str());
            if (!row.importable) {
                continue;
            }
            ImGui::SameLine();
            ImGui::PushID(row.path.c_str());
            ImGui::BeginDisabled(!idle);
            if (ImGui::Button("Import")) {
                (void)c.importOutside({row.path});
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("%s", tip.c_str());
            }
            ImGui::PopID();
        }
    }
    heading("Needs attention");
    if (m.attention.empty()) {
        muted("Nothing needs attention.");
    }
    for (std::size_t i = 0; i < m.attention.size(); ++i) {
        const std::string& a = m.attention[i];
        ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
        ImGui::TextUnformatted(kit::icon::kWarning);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextWrapped("%s", a.c_str());
        if (i < m.attentionFix.size() && !m.attentionFix[i].id.empty()) {
            const OverviewFix& fix = m.attentionFix[i];
            ImGui::PushID(fix.id.c_str());
            ImGui::BeginDisabled(c.busy() || c.repairing() || state.readOnly);
            if (ImGui::Button(fix.label.c_str())) {
                (void)c.applyFix(fix.id);
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !fix.detail.empty()) {
                ImGui::SetTooltip("%s", fix.detail.c_str());
            }
            ImGui::PopID();
        }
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
        if (ImGui::Button("Clear the Check")) {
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
        // Save follows the menu's rule; pressed while something else runs, or greyed, it says why nothing was saved.
        const bool saves = a.id == "save";
        const session::Gate g =
            gateOf(a.enabled && (saves || !c.busy()), a.enabled ? std::string("Busy") : a.reason);
        ImGui::PushID(a.id.c_str());
        const bool pressed = kit::gatedButton(a.label.c_str(), g);
        ImGui::PopID();
        if (saves && !g.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) &&
            ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
            c.sayNotSaved();
        }
        if (!pressed) {
            continue;
        }
        if (a.id == "inspect") {
            (void)store.setWorkspace(shell::WorkspaceId::Inspect);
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
    ui.locationSeeded = false; // the suggestion is read again: Recent may have moved on
    ui.focusName = true;
    ui.audio.clear(); // a new project starts with no music: the last one's files are not carried over
    ui.mainAudio = 0;
    ui.mainChosen = false;
    ui.start = static_cast<int>(example ? StartingPoint::FromExample : StartingPoint::Empty);
    if (example) {
        ui.example = *example;
    }
}

void openSaveAsSheet(SurfaceState& ui, const std::string& suggestedName) {
    std::snprintf(ui.copyName.data(), ui.copyName.size(), "%s", suggestedName.c_str());
    ui.saveAsSheet = true;
    ui.locationSeeded = false;
    ui.focusName = true;
}

bool drawProjectWorkspace(ProjectController& controller, StudioStore& store, SurfaceState& ui, const SurfaceHost& host,
                          shell::WorkspaceId id, ImGuiID dockspace) {
    if (id != shell::WorkspaceId::Overview) {
        return false;
    }
    drawOverview(controller, store, ui, controller.appState(), host, dockspace);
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
    drawOpening(state);
    flushDirection(controller, ui, state);
    drawNewProjectSheet(controller, ui, host);
    drawSaveAsSheet(controller, ui, host);
    drawAsk(controller, ui, host);
    drawFailure(controller, state, host);
}

} // namespace avgen::ui::studio
