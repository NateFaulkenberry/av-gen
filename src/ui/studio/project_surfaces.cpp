#include "ui/studio/project_surfaces.hpp"

#include "app/project_package.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/studio/project_assets.hpp"
#include "ui/studio/overview_model.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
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
    case Choice::DontSave: return "Don't save";
    case Choice::Cancel: return "Cancel";
    case Choice::OpenExisting: return "Open it";
    case Choice::ChooseAnotherName: return "Choose another name";
    case Choice::SaveIntoExample: return "Save into the example";
    case Choice::SaveACopy: return "Save a copy...";
    case Choice::Replace: return "Replace the music";
    case Choice::AsStem: return "Import as a stem";
    case Choice::OpenRecovered: return "Open the recovered version";
    case Choice::OpenSaved: return "Open the last saved one";
    case Choice::OpenAnyway: return "Open anyway";
    }
    return "OK";
}

// A sheet is app-modal through the kit's one dialog (ADR-2663): the shell's policy first, released when it closes, and
// any dialog opened from it (Settings) nested on top of it (ADR-2661).
bool beginSheet(const SurfaceHost& host, const char* id, bool wanted, float width, std::string_view title) {
    return kit::beginDialog(host.modals, kSheetModal, id, wanted, width, title);
}

void endSheet(const SurfaceHost& host, bool close) { kit::endDialog(host.modals, kSheetModal, close); }

// A sheet's width, in points: the tokens' padding plus a form that fits a long folder path.
constexpr float kSheetWidth = 600.0f;
constexpr float kQuestionWidth = 480.0f;
constexpr float kFailureWidth = 760.0f; // five answers side by side

float textWidth(std::string_view text) { return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x; }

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
    const HomeModel m = c.home();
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
            ui::tooltip("Last opened %s", m.continueCard->lastOpened.c_str());
        }
    }
    ImGui::SameLine();
    if (kit::dialogButton("Continue Without a Project") && host.continueWithoutProject) {
        host.continueWithoutProject();
    }
    if (ImGui::IsItemHovered()) {
        ui::tooltip("Work in the Advanced workspace on the built-in scene. Nothing is saved until you save it as "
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
                ui::tooltip("%s", r.file.string().c_str());
            }
            const ImVec2 after = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(at.x + 4.0f, at.y + 1.0f));
            ImGui::TextUnformatted(r.name.c_str());
            ImGui::SetCursorPos(ImVec2(at.x + 4.0f, ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + 1.0f));
            kit::caption(detail);
            // Back below the selectable, ending on an item: a cursor move left last in the window is a Dear ImGui error.
            ImGui::SetCursorPos(ImVec2(after.x, after.y - ImGui::GetStyle().ItemSpacing.y));
            ImGui::Dummy(ImVec2(0.0f, 0.0f));
        }
        ImGui::PopID();
    }
    ImGui::EndChild();

    ImGui::SetCursorPos(ImVec2(pad + leftWidth + gutter, top));
    ImGui::BeginChild("##home-right", ImVec2(0.0f, -pad), ImGuiChildFlags_None);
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
    ImGui::End();
}

// ---- the New-project sheet ----

// The next field leaves room for a button `width` wide after it.
void beside(float width) {
    ImGui::SetNextItemWidth(std::max(40.0f, ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x - width));
}

// The Folder row (ADR-2660): the folder the person chose, read-only, and Choose... for the native folder chooser.
// There is no default folder; when nothing has been chosen the field says so and Create waits for it.
void locationRow(ProjectController& c, fs::path& location, const SurfaceHost& host) {
    const kit::ButtonLook look{.size = kit::ButtonSize::Page};
    (void)kit::fieldRow("Folder");
    beside(kit::buttonSize("Choose...", look).x);
    std::string shown = location.empty() ? std::string() : displayLocation(location, c.settings().home);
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
    ImGui::InputTextWithHint("##location", "Choose a folder for the project", shown.data(), shown.size() + 1,
                             ImGuiInputTextFlags_ReadOnly);
    if (!location.empty() && ImGui::IsItemHovered()) {
        ui::tooltip("%s", location.string().c_str());
    }
    ImGui::SameLine();
    if (kit::button("Choose...##location", look) && host.pickFolder) {
        host.pickFolder(location, [&location](std::string folder) { // the surfaces' own, for as long as the window
            if (!folder.empty()) {
                location = folder;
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
void drawAudioList(SurfaceState& ui, const SurfaceHost& host) {
    const kit::ButtonLook look{.size = kit::ButtonSize::Page};
    const auto add = [&] {
        if (kit::button("Add...##music", look) && host.pickAudioFiles) {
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
    (void)kit::fieldRow("Song");
    if (ui.audio.empty()) {
        beside(kit::buttonSize("Add...", look).x);
        std::string none;
        ImGui::InputTextWithHint("##music", "None", none.data(), none.size() + 1, ImGuiInputTextFlags_ReadOnly);
        ImGui::SameLine();
        add();
        return;
    }
    const bool several = ui.audio.size() > 1;
    std::size_t remove = ui.audio.size();
    for (std::size_t i = 0; i < ui.audio.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        if (i > 0) {
            kit::formNext();
        }
        const std::string name = fs::path(ui.audio[i]).filename().string();
        const char* role = !several ? "" : ui.mainAudio == static_cast<int>(i) ? "Main track" : "Stem";
        const float markX = kit::metrics().valueAction;
        const float roleX = several ? ImGui::CalcTextSize("Main track").x + ImGui::GetStyle().ItemSpacing.x : 0.0f;
        const float room = ImGui::GetContentRegionAvail().x - markX - roleX - ImGui::GetStyle().ItemSpacing.x;
        if (several) {
            const std::string shown = kit::ellipsize(name, std::max(40.0f, room - 24.0f), textWidth);
            if (kit::radio((shown + "###track").c_str(), ui.mainAudio == static_cast<int>(i))) {
                ui.mainAudio = static_cast<int>(i);
                ui.mainChosen = true;
            }
        } else {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(kit::ellipsize(name, std::max(40.0f, room), textWidth).c_str());
        }
        if (ImGui::IsItemHovered()) {
            ui::tooltip("%s", ui.audio[i].c_str());
        }
        if (several) {
            kit::sameLineRight(ImGui::CalcTextSize(role).x, markX + ImGui::GetStyle().ItemSpacing.x);
            ImGui::AlignTextToFramePadding();
            kit::muted(role);
        }
        kit::sameLineRight(markX);
        if (kit::iconButton("##remove", kit::icon::kClose, "Remove", session::Gate::ok(), palette().textMuted,
                            ImVec2(markX, ImGui::GetFrameHeight()))) {
            remove = i;
        }
        ImGui::PopID();
    }
    kit::formNext();
    add();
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
    if (!beginSheet(host, "New Project##studio", wanted, kSheetWidth, "New project")) {
        return;
    }
    ui.newSheet = false;
    seedLocation(c, ui);
    bool close = false;
    kit::beginDialogCard();
    (void)kit::fieldRow("Name");
    if (ui.focusName) {
        ImGui::SetKeyboardFocusHere();
        ui.focusName = false;
    }
    ImGui::InputTextWithHint("##name", "Tide Garden", ui.name.data(), ui.name.size());
    locationRow(c, ui.location, host);
    const std::string name = cleanProjectName(ui.name.data());
    if (!name.empty() && !ui.location.empty()) {
        kit::formNext();
        kit::fitText("Creates " + displayLocation(projectFileFor(ui.location, name).parent_path(), c.settings().home), palette().textMuted);
    }
    drawAudioList(ui, host);
    if (!c.settings().manualOnly) {
        (void)kit::fieldRow("Start with");
        const kit::Segment starts[] = {{"An empty world"}, {"Describe it now"}};
        const bool describe = ui.start == static_cast<int>(StartingPoint::Describe);
        if (const int picked = kit::segmented("##start", starts, 2, describe ? 1 : 0); picked >= 0) {
            ui.start = static_cast<int>(picked == 1 ? StartingPoint::Describe : StartingPoint::Empty);
        }
        if (describe) {
            kit::formNext();
            ImGui::InputTextMultiline("##describe", ui.description.data(), ui.description.size(),
                                      ImVec2(ImGui::CalcItemWidth(), ImGui::GetTextLineHeight() * 4.0f + 2.0f * ImGui::GetStyle().FramePadding.y));
        }
    }
    kit::endDialogCard();

    if (!ui.sheetError.empty()) {
        kit::errorBlock({}, ui.sheetError, {});
    }
    std::string problem = projectNameProblem(ui.name.data());
    if (problem.empty() && ui.location.empty()) {
        problem = "Choose where the project goes";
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
    if (!beginSheet(host, "Save as a Project##studio", wanted, kSheetWidth, "Save as a project")) {
        return;
    }
    ui.saveAsSheet = false;
    seedLocation(c, ui);
    bool close = false;
    kit::beginDialogCard();
    (void)kit::fieldRow("Name");
    if (ui.focusName) {
        ImGui::SetKeyboardFocusHere();
        ui.focusName = false;
    }
    ImGui::InputText("##save-as-name", ui.copyName.data(), ui.copyName.size());
    locationRow(c, ui.location, host);
    std::string problem = projectNameProblem(ui.copyName.data());
    if (problem.empty() && ui.location.empty()) {
        problem = "Choose where the project goes";
    }
    if (const std::string name = cleanProjectName(ui.copyName.data()); !name.empty() && !ui.location.empty()) {
        kit::formNext();
        kit::fitText("Saves to " + displayLocation(projectFileFor(ui.location, name).parent_path(), c.settings().home), palette().textMuted);
    }
    kit::endDialogCard();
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

// ---- Export for Sharing (ADR-3413) ----

void drawExportSheet(ProjectController& c, SurfaceState& ui, const SurfaceHost& host) {
    ExportModel& m = ui.exporting;
    if (!beginSheet(host, "Export for Sharing##studio", m.wanted, kSheetWidth, "Export for sharing")) {
        return;
    }
    m.wanted = false;
    kit::beginDialogCard();
    (void)kit::fieldRow("Name");
    if (m.focusName) {
        ImGui::SetKeyboardFocusHere();
        m.focusName = false;
    }
    ImGui::InputText("##export-name", m.name.data(), m.name.size());
    locationRow(c, m.location, host);
    if (const fs::path target = m.target(); !target.empty()) {
        kit::formNext();
        kit::fitText("Saves to " + displayLocation(target, c.settings().home), palette().textMuted);
    }
    kit::endDialogCard();

    const std::optional<app::exporting::Contents> contents = m.contents();
    kit::strong("Also include");
    kit::beginDialogCard();
    app::exporting::Boxes boxes = m.boxes();
    const auto box = [&](const char* label, bool& on, const app::exporting::Line* line, bool looking) {
        const bool none = contents && line != nullptr && line->what.empty() && !looking;
        ImGui::BeginDisabled(none && !on);
        kit::check(label, &on);
        ImGui::EndDisabled();
        if (looking) {
            kit::sameLineRight(ImGui::CalcTextSize("Looking...").x);
            kit::muted("Looking...");
        } else if (none) {
            kit::sameLineRight(ImGui::CalcTextSize("none").x);
            kit::muted("none");
        } else if (contents && line != nullptr) {
            const std::string text = line->what + ", " + sizeWords(line->bytes);
            kit::sameLineRight(ImGui::CalcTextSize(text.c_str()).x);
            kit::muted(text);
        }
    };
    // The sources are not looked for before they are asked for, so nothing is said about them until then.
    box("Blender and Houdini source files", boxes.sources, contents && boxes.sources ? &contents->sources : nullptr, m.lookingForSources());
    box("Finished videos", boxes.videos, contents ? &contents->videos : nullptr, false);
    box("Live recordings", boxes.recordings, contents ? &contents->recordings : nullptr, false);
    if (boxes != m.boxes()) {
        m.setBoxes(boxes);
    }
    if (contents && boxes.sources && !m.lookingForSources() && !contents->withoutSource.empty()) {
        std::string names;
        for (const std::string& name : contents->withoutSource) {
            names += (names.empty() ? "" : ", ") + name;
        }
        kit::muted("No source file found for " + names, true);
    }
    kit::endDialogCard();

    kit::strong("What goes in");
    kit::beginDialogCard();
    if (!contents) {
        kit::muted("Reading the project's files...");
    } else {
        const auto row = [](const std::string& what, std::uint64_t bytes) {
            const std::string size = sizeWords(bytes);
            kit::label(what);
            kit::sameLineRight(ImGui::CalcTextSize(size.c_str()).x);
            kit::muted(size);
        };
        for (const app::exporting::Line& line : contents->lines) {
            row(line.what, line.bytes);
        }
        for (const auto& [on, line] : {std::pair{boxes.sources, &contents->sources}, {boxes.videos, &contents->videos},
                                       {boxes.recordings, &contents->recordings}}) {
            if (on && !line->what.empty()) {
                row(line->what, line->bytes);
            }
        }
        const std::string total = "Total " + sizeWords(contents->total(boxes));
        kit::sameLineRight(ImGui::CalcTextSize(total.c_str()).x);
        kit::strong(total);
    }
    kit::endDialogCard();

    const std::string problem = m.problem();
    const bool asking = m.replacing();
    if (!m.error.empty()) {
        kit::cardNote(kit::Tone::Warning, m.error);
    }
    if (asking) {
        kit::cardNote(kit::Tone::Warning, m.target().filename().string() + " is there already. Replace it?");
    }
    const kit::DialogButton buttons[] = {
        {"Cancel", kit::ButtonRole::Cancel, session::Gate::ok()},
        {asking ? "Replace" : "Export", asking ? kit::ButtonRole::Destructive : kit::ButtonRole::Primary, gateOf(problem.empty(), problem)},
    };
    const int pressed = kit::dialogFooter(buttons);
    bool close = pressed == 0;
    if (pressed == 1 && m.asksToReplace()) {
        m.askToReplace();
    } else if (pressed == 1 && host.exportProject) {
        const auto started = host.exportProject(m.target(), m.boxes(), asking);
        m.error = started ? std::string() : started.error().message;
        close = started.has_value();
    }
    if (close) {
        m.close();
    }
    endSheet(host, close);
}

// The export that is running: how far it is, and the way to stop it.
void drawExportRunning(SurfaceState& ui, const SurfaceHost& host) {
    auto& exporter = app::exporting::Exporter::shared();
    const app::exporting::State state = exporter.state();
    if (!beginSheet(host, "Exporting##studio", ui.exportWanted && state.running, kQuestionWidth,
                    "Exporting " + app::package::shownName(state.target))) {
        ui.exportWanted = false;
        return;
    }
    ui.exportWanted = false;
    if (!state.who.empty()) {
        kit::muted("Started by the assistant");
    }
    kit::meter(static_cast<float>(state.progress));
    kit::muted(state.stopping ? std::string("Stopping...") : state.phase, true);
    const kit::DialogButton buttons[] = {
        {"Stop the export", kit::ButtonRole::Secondary, gateOf(!state.stopping, "It is stopping")},
        {"Close", kit::ButtonRole::Cancel, session::Gate::ok()},
    };
    const int pressed = kit::dialogFooter(buttons);
    if (pressed == 0) {
        exporter.stop();
    }
    endSheet(host, pressed == 1 || !state.running);
}

// ---- a flow's question ----

kit::ButtonRole roleOf(Choice c, bool first) {
    switch (c) {
    case Choice::Cancel: return kit::ButtonRole::Cancel;
    case Choice::DontSave: return kit::ButtonRole::Auxiliary;
    default: return first ? kit::ButtonRole::Primary : kit::ButtonRole::Secondary;
    }
}

void drawAsk(ProjectController& c, SurfaceState& ui, const SurfaceHost& host) {
    const std::optional<Ask>& ask = c.pendingAsk();
    if (!beginSheet(host, "Question##studio-ask", ask.has_value(), kQuestionWidth, ask ? std::string_view(ask->title) : std::string_view())) {
        return;
    }
    if (!ask) {
        endSheet(host, true); // the flow ended while the sheet was up
        return;
    }
    bool close = false;
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(ask->body.c_str());
    ImGui::PopTextWrapPos();
    std::optional<Answer> answer;
    if (ui.copySheet) {
        seedLocation(c, ui);
        kit::beginDialogCard();
        (void)kit::fieldRow("Name");
        ImGui::InputText("##copy-name", ui.copyName.data(), ui.copyName.size());
        locationRow(c, ui.location, host);
        kit::endDialogCard();
        std::string problem = projectNameProblem(ui.copyName.data());
        if (problem.empty() && ui.location.empty()) {
            problem = "Choose where the copy goes";
        }
        const kit::DialogButton buttons[] = {
            {"Back", kit::ButtonRole::Cancel, session::Gate::ok()},
            {"Save the copy", kit::ButtonRole::Primary, gateOf(problem.empty(), problem)},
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
    if (!beginSheet(host, "Problem##studio-failure", f.has_value(), f && f->kind == FailureKind::OpenFailed && !f->path.empty() ? kFailureWidth : kSheetWidth, f ? std::string_view(f->title) : std::string_view())) {
        return;
    }
    if (!f) {
        endSheet(host, true);
        return;
    }
    bool close = false;
    if (!f->path.empty()) {
        kit::fitText(displayLocation(f->path, c.settings().home), palette().textMuted);
    }
    kit::beginDialogCard();
    const std::string next = f->kind != FailureKind::OpenFailed ? f->error.recovery
                             : state.phase == AppPhase::Home    ? std::string("No project is open now.")
                                                                : "The project that was open is still open, unchanged.";
    kit::beginAnswer(kit::Answer::Stops, f->error.message); // its code is in the details that are copied
    if (!next.empty()) {
        kit::muted(next, true);
    }
    kit::endAnswer();
    kit::endDialogCard();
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
        {"Copy details", kit::ButtonRole::Auxiliary, session::Gate::ok()},
        {"Close", openFailed ? kit::ButtonRole::Cancel : kit::ButtonRole::Primary, session::Gate::ok()},
    };
    if (openFailed) {
        buttons.push_back({"Check this project", kit::ButtonRole::Secondary, gateOf(!c.busy(), "Studio is busy")});
        buttons.push_back({"Show in Finder", kit::ButtonRole::Auxiliary, session::Gate::ok()});
        buttons.push_back({"Open another...", kit::ButtonRole::Primary, session::Gate::ok()});
    }
    bool openAnother = false;
    const int pressed = kit::dialogFooter(buttons);
    if (pressed >= 0) {
        const std::string pressedLabel = buttons[static_cast<std::size_t>(pressed)].label;
        if (pressedLabel == "Copy details" && host.copyText) {
            host.copyText(failureDetailsText(*f));
        } else if (pressedLabel == "Close") {
            close = true;
        } else if (pressedLabel == "Check this project") {
            (void)c.check(f->path);
        } else if (pressedLabel == "Show in Finder" && host.revealInFinder) {
            host.revealInFinder(app::package::shownItem(f->path));
        } else if (pressedLabel == "Open another...") {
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
    const kit::Metrics& m = kit::metrics();
    ImGui::PushStyleColor(ImGuiCol_WindowBg, palette().raised);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.dialogPadX, m.dialogPadY));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, m.radiusDialog);
    const bool shown = ImGui::Begin("##studio-opening", nullptr,
                                    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoInputs);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (shown) {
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
            ui::tooltip("%s", tip.c_str());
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
                ui::tooltip("%s", tip.c_str());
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
                ui::tooltip("%s", fix.detail.c_str());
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

void openNewProjectSheet(SurfaceState& ui) {
    ui.newSheet = true;
    ui.sheetError.clear();
    ui.locationSeeded = false; // the suggestion is read again: Recent may have moved on
    ui.focusName = true;
    ui.audio.clear(); // a new project starts with no music: the last one's files are not carried over
    ui.mainAudio = 0;
    ui.mainChosen = false;
    ui.start = static_cast<int>(StartingPoint::Empty);
}

void openSaveAsSheet(SurfaceState& ui, const std::string& suggestedName) {
    std::snprintf(ui.copyName.data(), ui.copyName.size(), "%s", suggestedName.c_str());
    ui.saveAsSheet = true;
    ui.locationSeeded = false;
    ui.focusName = true;
}

void openExportSheet(SurfaceState& ui, ProjectController& controller, app::exporting::Used used) {
    ui.exporting.open(std::move(used), controller.suggestedLocation());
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
    drawExportSheet(controller, ui, host);
    drawExportRunning(ui, host);
    drawAsk(controller, ui, host);
    drawFailure(controller, state, host);
}

} // namespace avgen::ui::studio
