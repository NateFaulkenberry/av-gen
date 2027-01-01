#include "ui/warning_words.hpp"
#include "ui/studio/project_surfaces.hpp"

#include "app/project_package.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/page_parts.hpp"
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
#include <array>
#include <cmath>
#include <cctype>
#include <cfloat>
#include <cstdio>
#include <map>

namespace avgen::ui::studio {

namespace fs = std::filesystem;

namespace {

constexpr const char* kSheetModal = "project-sheet";

session::Gate gateOf(const ActionGate& a) {
    return a.enabled ? session::Gate::ok() : session::Gate{session::GateState::Disabled, a.reason, {}};
}

session::Gate gateOf(bool enabled, const std::string& reason) { return gateOf(ActionGate{enabled, reason}); }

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

void openDescribed(SurfaceState& ui) {
    openNewProjectSheet(ui);
    ui.start = static_cast<int>(StartingPoint::Describe);
}

void openProject(ProjectController& c, const SurfaceHost& host) {
    if (host.pickProjectFile) {
        host.pickProjectFile([&c](std::string path) {
            if (!path.empty()) {
                (void)c.open(path);
            }
        });
    }
}

// Home's less used ways on: one after another.
void drawHomeMore(SurfaceState& ui, const SurfaceHost& host, const session::Gate& makes, bool describe) {
    if (describe) {
        if (kit::button("Describe a world...", {.icon = kit::icon::kCreate}, makes)) {
            openDescribed(ui);
        }
        ImGui::SameLine();
    }
    if (kit::button("Learn the basics") && host.openHelp) {
        host.openHelp();
    }
    ImGui::SameLine();
    if (kit::button("Work without a project", {.tooltip = "Opens Advanced with the built-in scene. Nothing is saved until you save it as a project."}) &&
        host.continueWithoutProject) {
        host.continueWithoutProject();
    }
}
float homeMoreWidth(bool describe) {
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    return kit::buttonSize("Learn the basics").x + gap + kit::buttonSize("Work without a project").x +
           (describe ? kit::buttonSize("Describe a world...", {.icon = kit::icon::kCreate}).x + gap : 0.0f);
}

void drawHomeCards(ProjectController& c, const AppState& state, const SurfaceHost& host, const HomeModel& m, float room, bool large) {
    const float gap = 20.0f;
    const float least = large ? 400.0f : 300.0f;
    const int across = std::max(1, static_cast<int>((room + gap) / (least + gap)));
    const float width = std::floor((room - gap * static_cast<float>(across - 1)) / static_cast<float>(across));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float height = kit::pictureCardHeight(width);
    for (std::size_t i = 0; i < m.recent.size(); ++i) {
        const RecentCard& r = m.recent[i];
        const int column = static_cast<int>(i) % across;
        const int row = static_cast<int>(i) / across;
        ImGui::SetCursorScreenPos(ImVec2(at.x + static_cast<float>(column) * (width + gap), at.y + static_cast<float>(row) * (height + gap)));
        ImGui::PushID(r.file.string().c_str());
        kit::PictureCard card{.name = r.name, .under = r.location, .end = r.lastOpened, .picture = {.mark = kit::icon::kBox}};
        const std::string place = r.missing ? "Not found in " + r.location : std::string();
        const std::string tip = r.missing ? r.missingText + "\n" + r.file.string() : r.file.string();
        card.tooltip = tip.c_str();
        if (r.missing) {
            card.under = place;
            card.underTone = kit::Tone::Warning;
            card.end = {};
            card.picture.mark = kit::icon::kNoPicture;
            const std::array<kit::PageAction, 2> ways{{{.label = "Find it..."}, {.label = "Remove"}}};
            const int pressed = kit::pictureCard("##missing", width, card, ways);
            if (pressed == 1) {
                (void)c.removeRecent(r.file);
            } else if (pressed != -1 && host.pickProjectFile) {
                const fs::path from = r.file;
                host.pickProjectFile([&c, from](std::string path) {
                    if (!path.empty()) {
                        (void)c.locate(from, path);
                    }
                });
            }
        } else {
            // Only what is in sight asks for its picture.
            if (host.projectPicture && ImGui::IsRectVisible(ImVec2(width, height))) {
                card.picture = host.projectPicture(r.file);
            }
            if (kit::pictureCard("##recent", width, card, {}, gateOf(state.open)) == kit::kRowPressed) {
                (void)c.openRecent(r.file);
            }
        }
        ImGui::PopID();
    }
}

void drawHome(ProjectController& c, const AppState& state, SurfaceState& ui, const SurfaceHost& host) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::SetNextWindowViewport(vp->ID);
    const Palette& p = palette();
    ImGui::PushStyleColor(ImGuiCol_WindowBg, p.panel);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f); // the bars above and under it have their own lines
    const bool open = ImGui::Begin("Home##studio", nullptr, flags);
    ImGui::PopStyleVar(2);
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
    const HomeModel m = c.home();
    const session::Gate makes = gateOf(state.newProject);
    const session::Gate opens = gateOf(state.open);
    const float width = ImGui::GetWindowWidth();
    const bool narrow = width < 900.0f;
    const float padX = 32.0f;
    const float padY = 20.0f;
    constexpr const char* kNew = "New project...";
    constexpr const char* kOpen = "Open...";
    constexpr const char* kDescribe = "Describe a world...";
    const kit::ButtonLook newLook{.kind = kit::ButtonKind::Primary, .size = kit::ButtonSize::Page, .icon = kit::icon::kAdd};
    const kit::ButtonLook openLook{.size = kit::ButtonSize::Page, .icon = kit::icon::kFolderOpen};
    const kit::ButtonLook describeLook{.size = kit::ButtonSize::Page, .icon = kit::icon::kCreate};
    const float gap = 10.0f;
    const auto closedNotice = [&] {
        if (!state.closedFromElsewhere) {
            return;
        }
        const std::array<kit::PageAction, 1> dismiss{{{.label = "Dismiss##closed"}}};
        if (kit::pageNotice("##closed-notice", kit::Tone::Warning, "The project was closed by " + *state.closedFromElsewhere + ".", dismiss) == 0) {
            c.dismissClosedNotice();
        }
    };

    if (m.recent.empty()) { // a first start: the name, and the ways to begin
        closedNotice();
        const ImVec2 size = ImGui::GetWindowSize();
        const float mark = std::min(520.0f, size.x - 2.0f * padX);
        const float markH = kit::wordmarkHeight(mark);
        const float button = kit::metrics().pageButton;
        const float row = kit::metrics().fieldHeight;
        const bool stacked = narrow;
        float y = std::max(ImGui::GetCursorPosY() + padY, (size.y - 60.0f - markH - 30.0f - button - 30.0f - row) * 0.5f);
        ImGui::SetCursorPos(ImVec2((size.x - mark) * 0.5f, y));
        kit::wordmark(mark);
        y += markH + 30.0f;
        const bool third = m.describe && !stacked;
        const float w = kit::buttonSize(kNew, newLook).x + gap + kit::buttonSize(kOpen, openLook).x +
                        (third ? gap + kit::buttonSize(kDescribe, describeLook).x : 0.0f);
        ImGui::SetCursorPos(ImVec2(std::round((size.x - w) * 0.5f), y));
        if (kit::button(kNew, newLook, makes)) {
            openNewProjectSheet(ui);
        }
        ImGui::SameLine(0.0f, gap);
        if (kit::button(kOpen, openLook, opens)) {
            openProject(c, host);
        }
        if (third) {
            ImGui::SameLine(0.0f, gap);
            if (kit::button(kDescribe, describeLook, makes)) {
                openDescribed(ui);
            }
        }
        y += button + 30.0f;
        ImGui::SetCursorPos(ImVec2(std::round((size.x - homeMoreWidth(m.describe && stacked)) * 0.5f), y));
        drawHomeMore(ui, host, makes, m.describe && stacked);
        ImGui::End();
        return;
    }

    // The name and the buttons, over a line.
    const float mark = narrow ? 150.0f : 210.0f;
    const float markH = kit::wordmarkHeight(mark);
    const ImVec2 corner = ImGui::GetWindowPos();
    ImGui::SetCursorPos(ImVec2(padX, padY));
    kit::wordmark(mark);
    const float headH = padY * 2.0f + markH;
    float x = width - padX - kit::buttonSize(kNew, newLook).x - gap - kit::buttonSize(kOpen, openLook).x;
    const bool describe = m.describe && !narrow;
    x -= describe ? gap + kit::buttonSize(kDescribe, describeLook).x : 0.0f;
    ImGui::SetCursorPos(ImVec2(std::round(x), std::round((headH - kit::metrics().pageButton) * 0.5f)));
    if (describe) {
        if (kit::button(kDescribe, describeLook, makes)) {
            openDescribed(ui);
        }
        ImGui::SameLine(0.0f, gap);
    }
    if (kit::button(kOpen, openLook, opens)) {
        openProject(c, host);
    }
    ImGui::SameLine(0.0f, gap);
    if (kit::button(kNew, newLook, makes)) {
        openNewProjectSheet(ui);
    }
    ImGui::GetWindowDrawList()->AddLine(ImVec2(corner.x, corner.y + headH), ImVec2(corner.x + width, corner.y + headH), p.line);
    ImGui::SetCursorPos(ImVec2(0.0f, headH + 1.0f));
    closedNotice();

    ImGui::SetCursorPosX(0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padX, padY));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0); // the page's own colour
    ImGui::BeginChild("##home-projects", ImVec2(width, std::max(1.0f, ImGui::GetWindowHeight() - ImGui::GetCursorPosY())),
                      ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    // A scroll bar stands in the margin, so the cards end where the buttons above them do.
    const float room = width - 2.0f * padX;
    const ImVec2 head = ImGui::GetCursorScreenPos();
    const float lineH = kit::metrics().fieldHeight;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const std::string many = std::to_string(m.recent.size());
    ImGui::PushFont(kit::strongFont(), kit::metrics().fontHeading + 2.0f);
    kit::textAt(dl, head.x, head.y + lineH * 0.5f, "Projects", p.text);
    const float after = head.x + textWidth("Projects") + 8.0f;
    ImGui::PopFont();
    kit::textAt(dl, after, head.y + lineH * 0.5f, many, p.textMuted);
    if (!narrow) {
        ImGui::SetCursorScreenPos(ImVec2(std::round(head.x + room - homeMoreWidth(false)), head.y));
        drawHomeMore(ui, host, makes, false);
    }
    ImGui::SetCursorScreenPos(ImVec2(head.x, head.y + lineH + 14.0f));
    drawHomeCards(c, state, host, m, room, width > 2000.0f);
    if (narrow) {
        ImGui::SetCursorScreenPos(ImVec2(head.x, ImGui::GetItemRectMax().y + 20.0f));
        drawHomeMore(ui, host, makes, m.describe);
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
                          b.kind == BannerKind::ReadOnly || b.kind == BannerKind::Arrived;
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
        case BannerKind::Arrived:
            row.actions.push_back({"Review", [&store] { (void)store.setWorkspace(shell::WorkspaceId::Overview); }});
            row.actions.push_back({"Dismiss", [&c] { c.dismissArrived(); }});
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

// What a box of the direction says of itself, kept for the on-screen suite: a page's words are drawn, not items.
std::map<std::string, std::string>& directionWords() {
    static std::map<std::string, std::string> words;
    return words;
}

// The five boxes, each with its status word and Keep over it. They are always all five, in the same places: the status
// word changes and Keep enables, nothing appears or moves.
void drawDirection(ProjectController& c, StudioStore& store, SurfaceState& ui, const AppState& state,
                   const std::vector<DirectionRow>& rows) {
    const Palette& p = palette();
    const bool editable = !state.readOnly && !c.busy() && store.availability.gate(session::tool::project_write_creative_direction).enabled();
    const session::Gate readOnly = session::Gate{session::GateState::Disabled, state.readOnly ? "The project is read-only" : "Busy", {}};
    const float boxH = 66.0f;
    const float labelH = 28.0f;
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
        // Its heading is drawn after it: what it says and whether Keep works follow this frame's typing.
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + labelH));
        const std::string id = "##direction-" + row.key;
        ImGui::BeginDisabled(!editable);
        const bool changed = ImGui::InputTextMultiline(id.c_str(), box.buf.data(), box.buf.size(), ImVec2(width, boxH),
                                                       ImGuiInputTextFlags_CallbackEdit | ImGuiInputTextFlags_WordWrap, directionEdited);
        const bool active = ImGui::IsItemActive();
        const bool left = ImGui::IsItemDeactivatedAfterEdit();
        const ImVec2 bottom = ImGui::GetItemRectMax();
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
        directionWords()[row.key] = status;
        const float midY = at.y + labelH * 0.5f;
        kit::textAt(ImGui::GetWindowDrawList(), at.x, midY, row.label, p.text);
        const std::string keep = "Keep##direction-" + row.key;
        const ImVec2 keepSize = kit::buttonSize(keep.c_str());
        kit::textAt(ImGui::GetWindowDrawList(), at.x + width - keepSize.x - 8.0f - textWidth(status), midY, status,
                    status == "Draft" ? p.warning : p.textMuted);
        ImGui::SetCursorScreenPos(ImVec2(at.x + width - keepSize.x, midY - keepSize.y * 0.5f));
        const session::Gate canKeep = !editable                               ? readOnly
                                      : status == "Empty"                     ? session::Gate{session::GateState::Disabled, "Nothing to keep yet", {}}
                                      : status != "Draft"                     ? session::Gate{session::GateState::Disabled, "It is yours already", {}}
                                      : box.edited || box.expecting           ? session::Gate{session::GateState::Disabled, "Busy", {}}
                                                                              : session::Gate::ok();
        if (kit::button(keep.c_str(), {.tooltip = "Makes this draft yours"}, canKeep)) {
            (void)c.keepDirection(row.key);
            box.expecting = true;
            box.expect = row.text;
            box.expectUntil = ImGui::GetTime() + kDirectionWait;
        }
        ImGui::SetCursorScreenPos(ImVec2(at.x, bottom.y + (i + 1 < rows.size() ? 10.0f : 0.0f) - ImGui::GetStyle().ItemSpacing.y));
        ImGui::Dummy(ImVec2(width, 0.0f));
    }
}

// ADR-3371: what the person said is right, each with a mark that takes it away.
void drawApproved(ProjectController& c, StudioStore& store, const AppState& state, const std::vector<ApprovedRow>& rows) {
    const session::Gate may = state.readOnly ? session::Gate{session::GateState::Disabled, "The project is read-only", {}}
                              : c.busy()     ? session::Gate{session::GateState::Disabled, "Busy", {}}
                                             : store.availability.gate(session::tool::project_withdraw_approval);
    bool first = true;
    for (const ApprovedRow& row : rows) {
        const std::string remove = "Remove##approved-" + row.id;
        const std::array<kit::RowMark, 1> marks{{{.id = remove.c_str(), .glyph = kit::icon::kClose, .tooltip = "Remove", .gate = may}}};
        if (kit::tallRow(row.id.c_str(), {.name = row.thing, .under = row.words, .first = first, .wraps = true}, marks) == 0) {
            (void)c.withdrawApproval(row.id);
        }
        first = false;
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

// The newest results: one large, the next in a row under it. A press opens it in Create.
void drawResults(const SurfaceHost& host) {
    const OverviewResults r = host.results ? host.results() : OverviewResults{};
    const kit::Heading state{.text = !r.error.empty() ? "" : !r.known ? "Looking..." : r.count == 0 ? "None yet" : std::to_string(r.count)};
    if (kit::beginCard({.id = "Latest results", .title = "Latest results", .state = state})) {
        const float width = ImGui::GetContentRegionAvail().x;
        const auto shown = [](kit::ImageCache* from, const OverviewResult& one) {
            return from != nullptr && !one.picture.empty() && ImGui::IsRectVisible(ImVec2(40.0f, 40.0f))
                       ? kit::pictureOf(from->get(one.picture, one.version), kit::icon::kImage)
                       : kit::Picture{.mark = kit::icon::kImage};
        };
        const auto press = [&host](const OverviewResult& one, float w, const kit::Picture& picture, const std::string& tip) {
            if (kit::pictureButton(("##result-" + one.job).c_str(), w, picture, tip.c_str()) && host.openResult) {
                host.openResult(one.job);
            }
        };
        if (!r.error.empty()) {
            kit::cardNote(kit::Tone::Bad, r.error);
        } else if (r.latest.empty()) {
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const ImVec2 size(width, std::round(width * 9.0f / 16.0f));
            kit::picture(ImGui::GetWindowDrawList(), at, ImVec2(at.x + size.x, at.y + size.y), {.mark = r.known ? kit::icon::kImage : nullptr}, 3.0f);
            ImGui::Dummy(size);
        } else {
            const OverviewResult& newest = r.latest.front();
            press(newest, width, shown(host.largeImages != nullptr ? host.largeImages : host.images, newest), newest.tooltip);
            const float whatW = textWidth(newest.what);
            kit::words(newest.name.size() > 0 ? kit::ellipsize(newest.name, std::max(40.0f, width - whatW - 12.0f), textWidth) : std::string(), palette().text);
            if (const float at = width - whatW; at > ImGui::GetItemRectSize().x + 8.0f) {
                ImGui::SameLine(0.0f, at - ImGui::GetItemRectSize().x);
            }
            kit::words(newest.what);
            const float gap = 8.0f;
            const float small = std::floor((width - 3.0f * gap) / 4.0f);
            for (std::size_t i = 1; i < r.latest.size(); ++i) {
                if (i > 1) {
                    ImGui::SameLine(0.0f, gap);
                }
                const OverviewResult& one = r.latest[i];
                press(one, small, shown(host.images, one), one.name + "\n" + one.what);
            }
        }
    }
    kit::endCard();
}

void drawOutside(ProjectController& c, const OverviewModel& m, const session::Gate& changes) {
    const std::size_t files = m.outside;
    const bool some = files > 0;
    // Two ids, here and for Approved: a card keeps how it was left, and one shut because it was empty would stay shut over what comes.
    if (kit::beginCard({.id = some ? "Outside this project" : "Nothing outside", .title = "Outside this project",
                        .state = {.text = !some ? "None" : files == 1 ? "1 file" : std::to_string(files) + " files",
                                  .tooltip = some ? "The project uses these files where they are" : ""},
                        .startsOpen = some})) {
        constexpr const char* kTip = "Copies the file into the project and points the project at the copy. The original stays where it is.";
        bool first = true;
        for (const ElsewhereRow& row : m.elsewhere) {
            const std::array<kit::PageAction, 1> import{{{.label = "Import", .tooltip = kTip, .gate = changes}}};
            const int pressed = kit::tallRow(row.path.empty() ? "##more" : row.path.c_str(),
                                             {.name = row.text, .under = row.folder, .first = first, .tooltip = row.path.empty() ? nullptr : row.path.c_str()},
                                             {}, std::span<const kit::PageAction>(import.data(), row.importable ? 1 : 0));
            if (pressed == 0) {
                (void)c.importOutside({row.path});
            }
            first = false;
        }
        if (some && kit::button("Import all", {.tooltip = kTip}, changes)) {
            (void)c.importOutside({});
        }
    }
    kit::endCard();
}

void drawAttention(ProjectController& c, const AppState& state, const OverviewModel& m, const session::Gate& changes) {
    const nlohmann::json none;
    const nlohmann::json& check = c.failure() ? none : c.checkResult();
    const bool checked = check.is_object();
    std::size_t found = 0;
    if (checked) {
        if (const auto list = check.find("findings"); list != check.end() && list->is_array()) {
            found = list->size();
        }
    }
    const std::size_t count = m.attention.size() + found;
    const bool clean = checked && check.value("valid", false);
    if (kit::beginCard({.id = "Needs attention", .title = "Needs attention",
                        .state = {.text = count == 0 ? "Nothing" : std::to_string(count), .tone = count == 0 ? kit::Tone::Muted : kit::Tone::Warning}})) {
        bool first = true;
        for (std::size_t i = 0; i < m.attention.size(); ++i) {
            const AttentionRow& row = m.attention[i];
            const bool allows = !row.allow.empty(); // ADR-3500
            const std::array<kit::PageAction, 1> fix{{{.label = allows ? "Allow" : row.fix.label.c_str(), .tooltip = row.fix.detail.empty() ? nullptr : row.fix.detail.c_str(),
                                                       .gate = allows ? gateOf(state.allow.enabled && !c.busy(), state.allow.enabled ? std::string("Busy") : state.allow.reason) : changes}}};
            ImGui::PushID(static_cast<int>(i));
            const int pressed = kit::tallRow(allows ? row.allow.c_str() : row.fix.id.empty() ? "##line" : row.fix.id.c_str(),
                                             {.name = row.title, .under = row.under, .icon = kit::icon::kWarning, .iconTone = kit::Tone::Warning,
                                              .first = first, .wraps = true, .tooltip = row.text.empty() || row.text == row.title ? nullptr : row.text.c_str()},
                                             {}, std::span<const kit::PageAction>(fix.data(), row.fix.id.empty() && !allows ? 0 : 1));
            ImGui::PopID();
            if (pressed == 0) {
                if (allows) {
                    (void)c.allowLeftOut(row.allow);
                } else {
                    (void)c.applyFix(row.fix.id);
                }
            }
            first = false;
        }
        if (checked) {
            if (found > 0) {
                int i = 0;
                for (const nlohmann::json& one : check.at("findings")) {
                    const bool warns = one.value("severity", std::string{}) == "warning";
                    const std::string said = one.value("message", std::string{});
                    const std::string where = one.value("pointer", std::string{});
                    const auto plain = warningWords(said);
                    std::string tip = one.value("code", std::string{}); // the engine's own words, for the one who looks for them
                    for (const std::string& more : {where, plain ? said : std::string()}) {
                        tip += (tip.empty() || more.empty() ? "" : "\n") + more;
                    }
                    ImGui::PushID(i++);
                    (void)kit::tallRow("##finding", {.name = plain ? std::string_view(plain->title) : warns ? "The check warns" : "The check found an error", .under = plain ? plain->under : said,
                                                     .icon = kit::icon::kWarning, .iconTone = warns ? kit::Tone::Warning : kit::Tone::Bad,
                                                     .first = first, .wraps = true, .tooltip = tip.empty() ? nullptr : tip.c_str()});
                    ImGui::PopID();
                    first = false;
                }
            }
            if (found == 0 || clean) {
                kit::cardNote(clean ? kit::Tone::Good : kit::Tone::Bad, clean ? "The check found no errors." : "The check found errors.");
            }
        }
        for (const OverviewAction& a : m.next) {
            if (a.id == "check" && kit::button((a.label + "###check").c_str(), {}, gateOf(a.enabled && !c.busy(), a.enabled ? std::string("Busy") : a.reason))) {
                (void)c.check(state.file);
            }
        }
        if (checked) {
            ImGui::SameLine();
            if (kit::button("Clear the check")) {
                c.dismissCheck();
            }
        }
    }
    kit::endCard();
}

void drawHolds(ProjectController& c, const OverviewModel& m, const SurfaceHost& host) {
    if (kit::beginCard({.id = "What's in it", .title = "What's in it", .state = {.text = m.facts.empty() ? "Reading the project..." : ""}})) {
        for (const OverviewFact& f : m.facts) {
            kit::textRow(f.label, f.value, f.none ? kit::Tone::Muted : kit::Tone::Plain);
        }
        for (const OverviewAction& a : m.next) {
            if (a.id == "import" && kit::button((a.label + "###import").c_str(), {}, gateOf(a.enabled && !c.busy(), a.enabled ? std::string("Busy") : a.reason)) &&
                host.pickImportFile) {
                host.pickImportFile([&c](std::string path) {
                    if (!path.empty()) {
                        ImportRequest r;
                        r.files = {path};
                        (void)c.importFiles(std::move(r));
                    }
                });
            }
        }
    }
    kit::endCard();
}

void drawOverviewBar(ProjectController& c, StudioStore& store, const OverviewModel& m) {
    std::array<kit::PageAction, 2> actions;
    std::array<std::string, 2> ids;
    std::size_t n = 0;
    bool refused = false;
    for (const char* id : {"save", "describe"}) {
        const auto it = std::ranges::find(m.next, std::string(id), &OverviewAction::id);
        if (it == m.next.end()) {
            continue;
        }
        // Save follows the menu's rule; pressed while something else runs, or greyed, it says why nothing was saved.
        const bool saves = it->id == "save";
        ids[n] = it->label + "###" + it->id;
        actions[n] = {.label = ids[n].c_str(),
                      .kind = saves ? kit::ButtonKind::Normal : kit::ButtonKind::Primary,
                      .icon = saves ? kit::icon::kSave : kit::icon::kCreate,
                      .gate = gateOf(it->enabled && (saves || !c.busy()), it->enabled ? std::string("Busy") : it->reason),
                      .wordless = saves,
                      .refused = saves && !m.saved ? &refused : nullptr};
        ++n;
    }
    const std::string summary = m.location.empty() ? m.state : m.state.empty() ? m.location : m.location + ", " + m.state;
    const int pressed = kit::pageBar("##bar", m.title, summary, std::span<const kit::PageAction>(actions.data(), n));
    if (refused) {
        c.sayNotSaved();
    }
    if (pressed < 0) {
        return;
    }
    if (ids[static_cast<std::size_t>(pressed)].ends_with("###save")) {
        (void)c.save();
    } else {
        (void)store.setWorkspace(shell::WorkspaceId::Create);
    }
}

void drawOverview(ProjectController& c, StudioStore& store, SurfaceState& ui, const AppState& state,
                  const SurfaceHost& host, ImGuiID dockspace) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar;
    ImGui::SetNextWindowClass(&cls);
    ImGui::SetNextWindowDockID(dockspace, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    const bool open = ImGui::Begin("Overview###studio-overview", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    if (!open) {
        ImGui::End();
        return;
    }
    const OverviewModel m = buildOverview(state, c.projectState(), c.settings().home, c.settings().manualOnly);
    drawOverviewBar(c, store, m);

    const session::Gate changes = state.readOnly                     ? session::Gate{session::GateState::Disabled, "The project is read-only", {}}
                                  : c.busy() || c.repairing()        ? session::Gate{session::GateState::Disabled, "Busy", {}}
                                                                     : session::Gate::ok();
    const bool problems = !m.attention.empty() || (c.checkResult().is_object() && !c.failure());
    const float width = ImGui::GetWindowWidth();
    const int across = std::min(3, kit::columnsFor(width));
    const auto direction = [&] {
        const auto drafts = std::ranges::count(m.direction, std::string("Draft"), &DirectionRow::status);
        const auto empty = static_cast<std::size_t>(std::ranges::count(m.direction, std::string("Empty"), &DirectionRow::status));
        if (kit::beginCard({.id = "Creative direction", .title = "Creative direction",
                            .state = {.text = drafts > 0                    ? std::to_string(drafts) + (drafts == 1 ? " draft" : " drafts")
                                              : empty == m.direction.size() ? "Empty"
                                                                            : ""}})) {
            drawDirection(c, store, ui, state, m.direction);
        }
        kit::endCard();
    };
    const auto approved = [&] {
        if (kit::beginCard({.id = m.approved.empty() ? "Nothing approved" : "Approved", .title = "Approved",
                            .state = {.text = m.approved.empty() ? "None" : std::to_string(m.approved.size())}, .startsOpen = !m.approved.empty()})) {
            drawApproved(c, store, state, m.approved);
        }
        kit::endCard();
    };
    const auto rest = [&](bool attention) {
        if (!problems) {
            drawHolds(c, m, host);
        }
        if (attention) {
            drawAttention(c, state, m, changes);
        }
        drawOutside(c, m, changes);
        if (problems) {
            drawHolds(c, m, host);
        }
        approved();
    };
    if (kit::beginPageBody("##body")) {
        // What is wrong comes first: at the top of its column, or of the page when there is one column.
        const std::array<float, 3> shares{across == 3 ? 1.5f : 1.0f, 1.0f, 1.0f};
        if (kit::beginColumns("##columns", std::span<const float>(shares.data(), static_cast<std::size_t>(across)))) {
            if (across == 1 && problems) {
                drawAttention(c, state, m, changes);
            }
            drawResults(host);
            if (across == 3) {
                kit::nextColumn();
            }
            direction();
            if (across > 1) {
                kit::nextColumn();
            }
            rest(across > 1 || !problems);
            kit::endColumns();
        }
    }
    kit::endPageBody();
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

std::string directionWord(const std::string& key) {
    const auto it = directionWords().find(key);
    return it == directionWords().end() ? std::string() : it->second;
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
