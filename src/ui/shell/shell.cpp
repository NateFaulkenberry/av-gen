#include "ui/shell/shell.hpp"

#include "ui/kit/dock_tabs.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <limits>

namespace avgen::ui::shell {

namespace {

constexpr ImGuiDockNodeFlags kDockspaceFlags = ImGuiDockNodeFlags_NoDockingOverCentralNode;
constexpr ImGuiWindowFlags kBarFlags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNavFocus;

const char* workspaceIcon(WorkspaceId id) {
    switch (id) {
    case WorkspaceId::Home: return kit::icon::kHome;
    case WorkspaceId::Overview: return kit::icon::kOverview;
    case WorkspaceId::Create: return kit::icon::kCreate;
    case WorkspaceId::Inspect: return kit::icon::kInspect;
    case WorkspaceId::Render: return kit::icon::kRender;
    case WorkspaceId::Advanced: return kit::icon::kAdvanced;
    case WorkspaceId::Perform: return kit::icon::kPerform;
    }
    return kit::icon::kHome;
}

WorkspaceContext contextOf(const studio::StudioStore& store) {
    WorkspaceContext ctx;
    ctx.projectOpen = store.session.projectOpen() || store.workspace.scratch;
    ctx.showActive = store.show.active;
    ctx.performanceMode = store.show.performanceMode;
    ctx.manualOnly = store.prefs.manualOnly;
    return ctx;
}

ImU32 severityColour(studio::Severity s) {
    const Palette& p = palette();
    switch (s) {
    case studio::Severity::Info: return p.accent;
    case studio::Severity::Success: return p.success;
    case studio::Severity::Warning: return p.warning;
    case studio::Severity::Error: return p.error;
    }
    return p.accent;
}

const char* severityIcon(studio::Severity s) {
    switch (s) {
    case studio::Severity::Info: return kit::icon::kInfo;
    case studio::Severity::Success: return kit::icon::kSuccess;
    case studio::Severity::Warning: return kit::icon::kWarning;
    case studio::Severity::Error: return kit::icon::kError;
    }
    return kit::icon::kInfo;
}

constexpr float kBetween = 23.0f;       // between two things the footer says: a thin line in the middle of it
constexpr float kFootMark = 21.0f;      // from the start of a mark to its words
constexpr float kFootGap = 11.0f;       // the same between two of its buttons, whose marks stand 6 points inside them
constexpr float kUsageBarWidth = 64.0f; // the project bar's usage meter (C0.3)

ImU32 toneColour(AccountTone t) {
    const Palette& p = palette();
    switch (t) {
    case AccountTone::Good: return p.success;
    case AccountTone::Warning: return p.warning;
    case AccountTone::Error: return p.error;
    case AccountTone::Busy: return p.processing;
    case AccountTone::Muted: return p.textMuted;
    }
    return p.textMuted;
}

// The account's button: its name and a dot; how it stands is said in words when it is not simply signed in.
std::string accountButtonLabel(const AccountMenu& m) {
    return m.label + (m.tone == AccountTone::Good || m.state.empty() ? std::string() : ": " + m.state) + "###account-menu-button";
}
kit::ButtonLook accountButtonLook(const AccountMenu& m, bool open) {
    return {.size = kit::ButtonSize::Bar, .after = kit::icon::kChevronDown, .on = open, .dot = toneColour(m.tone)};
}
float accountButtonWidth(const AccountMenu& m) { return kit::buttonSize(accountButtonLabel(m).c_str(), accountButtonLook(m, false)).x; }

// A bar's single line, vertically centred, its text on the controls' baseline (polish audit R1: a line that starts
// with text sat 3 pt above the buttons after it).
void centreLine(float barHeight) {
    const float y = (barHeight - ImGui::GetFrameHeight()) * 0.5f;
    ImGui::SetCursorPosY(std::max(0.0f, y));
    ImGui::AlignTextToFramePadding();
}

} // namespace

// ---- the frame ------------------------------------------------------------------------------------------------------

void StudioShell::draw(ShellHost& host, const FrameFacts& frame) {
    studio::StudioStore& store = *host.store;
    modals_.setPerform(store.workspace.current == WorkspaceId::Perform);

    // Landing (A1's rules; plan section 3): another project open lands where the rules say; nothing open goes Home
    // (or stays in Advanced for scratch work).
    if (store.session.generation != landedGeneration_ || firstFrame_) {
        landedGeneration_ = store.session.generation;
        if (store.session.projectOpen()) {
            LandingContext ctx;
            ctx.event = LandingEvent::OpenedExisting;
            ctx.manualOnly = store.prefs.manualOnly;
            if (const auto it = store.prefs.lastWorkspaceByProject.find(store.session.project.file);
                it != store.prefs.lastWorkspaceByProject.end()) {
                ctx.lastForProject = it->second;
            }
            const WorkspaceId target = pendingLanding.value_or(landing.land(ctx));
            pendingLanding.reset();
            (void)store.setWorkspace(target);
        } else if (store.workspace.scratch) {
            (void)store.setWorkspace(WorkspaceId::Advanced);
        } else {
            (void)store.setWorkspace(WorkspaceId::Home);
        }
    }
    firstFrame_ = false;

    // F-3 (ADR-2416): Perform is the whole window. No menu, project bar, banners or status bar: nothing the show is not.
    if (store.workspace.current != WorkspaceId::Perform) {
        drawMenuBar(host);
        drawProjectBar(host);
        drawBannerStrip(host); // after the project bar and before the workspaces: it takes their space
        drawStatusBar(host, frame);
    }
    drawWorkspaces(host);
    drawToasts(host);
    drawNotificationCentre(host);
    drawSettings(host);
    drawPalette(host);
}

namespace {
constexpr const char* kSettingsNested = "settings";
constexpr ImVec2 kSettingsSize(880.0f, 620.0f);

// Settings' window, in the look of a pop-up: it has its own heading and no room round its content.
void pushSettingsLook(ImGuiCond when) {
    const ImVec2 screen = ImGui::GetMainViewport()->WorkSize;
    const ImVec2 most(std::max(1.0f, screen.x - 24.0f), std::max(1.0f, screen.y - 24.0f));
    ImGui::SetNextWindowSize(ImVec2(std::min(kSettingsSize.x, most.x), std::min(kSettingsSize.y, most.y)), when);
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(480.0f, most.x), std::min(320.0f, most.y)), most);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, kit::metrics().radiusDialog);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, kit::metrics().radiusDialog);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, palette().panel);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, palette().panel);
}
void popSettingsLook() {
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}
} // namespace

void StudioShell::drawSettings(ShellHost& host) {
    if (!settingsOpen_ || !host.drawSettings) {
        modals_.unnest(kSettingsNested);
        return;
    }
    // ADR-2661: opened from a dialog, Settings is drawn inside that dialog's scope (ModalPolicy::nest, run by
    // kit::endDialog), so it is on top of it and takes the input. Drawn here instead it would sit behind the dialog's
    // dim, unclickable: the owner's New Project bug (2026-12-13).
    if (settingsOverModal_) {
        const bool nested = modals_.nest(kSettingsNested, [this, draw = host.drawSettings] {
            const char* id = "Settings###studio-settings-nested";
            if (!ImGui::IsPopupOpen(id)) {
                ImGui::OpenPopup(id);
            }
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            bool open = true;
            pushSettingsLook(ImGuiCond_Appearing);
            const bool shown = ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar);
            popSettingsLook();
            if (shown) {
                open = !kit::windowHeader("Settings");
                draw();
                if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) &&
                    ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
                    open = false;
                }
                if (!open) {
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
            if (!open) {
                settingsOpen_ = false;
                settingsOverModal_ = false;
                modals_.unnest(kSettingsNested);
            }
        });
        if (nested) {
            return;
        }
        settingsOverModal_ = false; // the dialog it was opened from has closed: Settings carries on as a window
    }
    // A window of the shell's, not a docked panel: Settings is reachable from every workspace, never only Advanced.
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    pushSettingsLook(ImGuiCond_FirstUseEver);
    const bool shown = ImGui::Begin("Settings###studio-settings-window", nullptr,
                                    ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar);
    popSettingsLook();
    if (shown) {
        // Over every workspace surface (Home brings itself forward each frame): Settings is never behind the page.
        if (ImGui::IsWindowAppearing()) {
            ImGui::SetWindowFocus();
        }
        settingsOpen_ = !kit::windowHeader("Settings");
        host.drawSettings();
    }
    ImGui::End();
}

void StudioShell::switchTo(ShellHost& host, WorkspaceId id) {
    const WorkspaceAvailability a = workspaceAvailability(id, contextOf(*host.store));
    if (!a.enabled) {
        studio::Notification n;
        n.severity = studio::Severity::Info;
        n.title = std::string(workspace(id).label) + " is not available";
        n.body = a.reason;
        n.source = "Studio";
        (void)host.store->notify(std::move(n), host.now);
        return;
    }
    (void)host.store->setWorkspace(id);
}

bool StudioShell::dispatch(ShellHost& host, const KeyChord& chord, const FocusState& focus) {
    const Command* c = host.commands->resolve(chord, focus);
    if (c == nullptr) {
        return false;
    }
    if (modals_.any() && !runsUnderModal(*c)) {
        // ADR-2664: the open dialog owns the keyboard. A modified chord is still swallowed, so it cannot reach the
        // window behind the dialog either.
        return (chord.mods & (kModCmd | kModCtrl | kModAlt)) != 0;
    }
    const session::Gate g = host.commands->gateOf(*c, host.gates);
    if (g.enabled()) {
        c->run();
        return true;
    }
    host.commands->refused(*c, g);
    // A modified chord that matched is the shell's, even when it cannot run now: Cmd+Z with nothing to undo must
    // not fall through and mean something else. A bare key that cannot run is left to whoever else wants it.
    return (chord.mods & (kModCmd | kModCtrl | kModAlt)) != 0;
}

// ---- the menu bar (ADR-2294) ----------------------------------------------------------------------------------------

void StudioShell::drawMenuBar(ShellHost& host) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f); // its line is drawn below
    const bool open = ImGui::BeginMainMenuBar();
    ImGui::PopStyleVar();
    if (!open) {
        return;
    }
    // The line that parts the menus from the top bar: the row's own last point, drawn first, so a menu's fill is over it.
    const ImVec2 row = ImGui::GetWindowPos();
    const float under = row.y + ImGui::GetWindowHeight();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRectFullScreen();
    dl->AddRectFilled(ImVec2(row.x, under - 1.0f), ImVec2(row.x + ImGui::GetWindowWidth(), under), palette().menuLine);
    dl->PopClipRect();
    if (modals_.any()) {
        menuWanted_.clear(); // ADR-2664: as for the palette
    }
    for (const std::string& menu : host.commands->menus()) {
        if (!menuWanted_.empty() && menu == menuWanted_) {
            menuWanted_.clear();
            ImGui::OpenPopup(menu.c_str());
        }
        kit::MenuLook look(false);
        if (!ImGui::BeginMenu(menu.c_str())) {
            continue;
        }
        look.beginRows();
        int section = std::numeric_limits<int>::min();
        bool any = false;
        // A section's commands sit together whatever order they were registered in: Close Project and Import are added
        // after the table, and in registration order the File menu met section 0 twice and drew its lists twice, so
        // the hovered row's id was submitted twice ("2 visible items with conflicting ID!").
        std::vector<const Command*> inOrder = host.commands->inMenu(menu);
        std::stable_sort(inOrder.begin(), inOrder.end(),
                         [](const Command* a, const Command* b) { return a->section < b->section; });
        for (const Command* c : inOrder) {
            const session::Gate gate = host.commands->gateOf(*c, host.gates);
            if (!gate.visible()) {
                continue;
            }
            if (any && c->section != section) {
                if (host.menuExtension) {
                    host.menuExtension(menu, section);
                }
                ImGui::Separator();
            }
            section = c->section;
            any = true;
            const bool checked = c->checked ? c->checked() : false;
            const std::string label = c->displayLabel();
            const std::string keys = c->keysLabel();
            ImGui::PushID(c->id.c_str());
            if (kit::gatedMenuItem(label.c_str(), keys.empty() ? nullptr : keys.c_str(), gate,
                                   c->checked ? &checked : nullptr)) {
                c->run();
            }
            // A greyed item still answers a click for the commands that must say why.
            if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) &&
                ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                host.commands->refused(*c, gate);
            }
            if (gate.enabled() && !c->help.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                // G-2: an Advanced panel says why it is still one.
                ui::tooltip("%s%s%s", c->help.c_str(), c->whyItStays.empty() ? "" : "\nStays in Advanced: ",
                                  c->whyItStays.c_str());
            }
            ImGui::PopID();
        }
        if (any && host.menuExtension) {
            host.menuExtension(menu, section);
        }
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
}

// ---- the project bar ------------------------------------------------------------------------------------------------

void StudioShell::drawProjectBar(ShellHost& host) {
    const kit::Metrics& m = kit::metrics();
    const Palette& p = palette();
    studio::StudioStore& store = *host.store;
    const float margin = 16.0f;
    ImGui::PushStyleColor(ImGuiCol_WindowBg, p.topBar);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(margin, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const bool open = ImGui::BeginViewportSideBar("##studio-project-bar", ImGui::GetMainViewport(), ImGuiDir_Up,
                                                  m.projectBarHeight, kBarFlags);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (!open) {
        ImGui::End();
        return;
    }
    const ImVec2 bar = ImGui::GetWindowPos();
    const float barRight = bar.x + ImGui::GetWindowWidth();
    const float midY = std::round(bar.y + m.projectBarHeight * 0.5f);
    const float top = midY - m.barButton * 0.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // A filled point, not a line: a line is drawn round its middle, and half of it was lost in the bar.
    kit::divider(dl, ImVec2(bar.x, bar.y + m.projectBarHeight - 1.0f), barRight - bar.x);

    // What is in the bar, measured first: the tabs are in the middle when there is room, and lose their words when not.
    const WorkspaceContext ctx = contextOf(store);
    struct Tab {
        WorkspaceId id;
        std::string label;
        std::string tip;
        session::Gate gate;
    };
    std::vector<Tab> tabs;
    for (const WorkspaceDef& w : workspaces()) {
        const WorkspaceAvailability a = workspaceAvailability(w.id, ctx);
        if (w.kind != WorkspaceKind::Workspace || !a.visible) {
            continue;
        }
        tabs.push_back({w.id, std::string(w.label), std::string(w.purpose),
                        a.enabled ? session::Gate::ok() : session::Gate{session::GateState::Disabled, a.reason, {}}});
    }
    const auto tabLook = [&](const Tab& t, bool words) {
        return kit::ButtonLook{.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::Bar, .icon = workspaceIcon(t.id),
                               .tooltip = t.tip.c_str(), .wordless = !words, .on = t.id == store.workspace.current,
                               .width = words ? 0.0f : 44.0f};
    };
    const float tabGap = 4.0f;
    const auto tabsWidth = [&](bool words) {
        float w = -tabGap;
        for (const Tab& t : tabs) {
            w += kit::buttonSize(t.label.c_str(), tabLook(t, words)).x + tabGap;
        }
        return std::max(w, 0.0f);
    };
    const float gap = 12.0f;
    const AccountMenu& account = host.accountMenu;
    const std::string show = showChipText(store.show);
    const kit::ButtonLook performLook{.kind = kit::ButtonKind::Primary, .size = kit::ButtonSize::Bar, .icon = kit::icon::kPerform,
                                      .join = kit::Join::Left};
    const auto goToLook = [](bool words) {
        return kit::ButtonLook{.size = kit::ButtonSize::Bar, .icon = kit::icon::kSearch, .after = words ? "\xe2\x8c\x98K" : nullptr,
                               .tooltip = words ? nullptr : "Go to... (Cmd+K)", .wordless = !words};
    };
    const float performWidth = kit::buttonSize("Perform", performLook).x;
    const float arrowWidth = 31.0f;
    const auto rightWidth = [&](bool words) {
        float w = performWidth + arrowWidth + gap + kit::buttonSize("Go to...", goToLook(words)).x;
        if (account.shown) {
            w += accountButtonWidth(account) + gap;
        }
        if (host.usageMeter.shown) {
            w += kUsageBarWidth + 9.0f + ImGui::CalcTextSize(host.usageMeter.text.c_str()).x + gap;
        }
        if (!show.empty()) {
            w += ImGui::CalcTextSize(show.c_str()).x + 20.0f + gap;
        }
        return w;
    };
    const bool dirty = store.session.projectOpen() && store.session.dirty();
    const std::string title = projectTitle(store.session, store.workspace.scratch);
    float titleWidth = 0.0f;
    {
        kit::StrongScope strong;
        titleWidth = ImGui::CalcTextSize(title.c_str()).x;
    }
    const float mark = dirty ? 16.0f : 0.0f;
    const float whole = barRight - bar.x - 2.0f * margin;
    const bool words = std::min(titleWidth, 220.0f) + mark + 24.0f + tabsWidth(true) + 24.0f + rightWidth(true) <= whole;
    const float right = barRight - margin - rightWidth(words);
    const float tabsW = tabsWidth(words);
    const float tabsX = std::max(bar.x + margin + 60.0f, std::min((bar.x + barRight - tabsW) * 0.5f, right - 24.0f - tabsW));

    // Left: the project, and a dot while it has unsaved changes (revisions.dirty, nothing else).
    {
        kit::StrongScope strong;
        const float room = std::max(20.0f, tabsX - 24.0f - mark - (bar.x + margin));
        const std::string shown = kit::ellipsize(title, room, [](std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; });
        const float w = ImGui::CalcTextSize(shown.c_str()).x;
        kit::textAt(dl, bar.x + margin, midY, shown, p.text);
        ImGui::SetCursorScreenPos(ImVec2(bar.x + margin, top));
        ImGui::Dummy(ImVec2(std::max(w, 1.0f), m.barButton));
        if (ImGui::IsItemHovered()) {
            const std::string& file = store.session.project.file;
            if (!file.empty()) {
                ui::tooltip("%s", file.c_str());
            } else if (shown != title) {
                ui::tooltip("%s", title.c_str());
            }
        }
        if (dirty) {
            dl->AddCircleFilled(ImVec2(bar.x + margin + w + 12.5f, midY), 3.5f, p.dirty, 16);
            ImGui::SetCursorScreenPos(ImVec2(bar.x + margin + w + 5.0f, top));
            ImGui::Dummy(ImVec2(15.0f, m.barButton));
            if (ImGui::IsItemHovered()) {
                ui::tooltip("Unsaved changes");
            }
        }
    }

    // Centre: the workspaces.
    float x = tabsX;
    ImGui::PushID("workspaces");
    for (const Tab& t : tabs) {
        ImGui::SetCursorScreenPos(ImVec2(x, top));
        const kit::ButtonLook look = tabLook(t, words);
        if (kit::button(t.label.c_str(), look, t.gate)) {
            switchTo(host, t.id);
        }
        x += kit::buttonSize(t.label.c_str(), look).x + tabGap;
    }
    ImGui::PopID();

    // Right: what Claude has left, the account, Go to Anything, the show, Perform.
    x = right;
    const auto next = [&](float width) {
        ImGui::SetCursorScreenPos(ImVec2(x, top));
        x += width + gap;
    };
    if (host.usageMeter.shown) {
        next(kUsageBarWidth + 9.0f + ImGui::CalcTextSize(host.usageMeter.text.c_str()).x);
        drawUsageMeter(host.usageMeter);
    }
    if (account.shown) {
        next(accountButtonWidth(account));
        drawAccountMenu(host);
    }
    next(kit::buttonSize("Go to...", goToLook(words)).x);
    if (kit::button("Go to...", goToLook(words))) {
        openPalette();
    }
    if (!show.empty()) {
        next(ImGui::CalcTextSize(show.c_str()).x + 20.0f);
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, midY - (ImGui::GetTextLineHeight() + 8.0f) * 0.5f));
        std::string tip = "A show is running (" + show + "): an audience may be watching.";
        if (store.show.remainingSeconds) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "\nEnds in %.0f s", *store.show.remainingSeconds);
            tip += buf;
        }
        if (const std::string lock = gpuLockText(store.show); !lock.empty()) {
            tip += "\n" + lock;
        }
        kit::chip("show", show, p.live, IM_COL32_WHITE, tip.c_str());
    }
    next(performWidth);
    const session::Gate performGate =
        host.commands->find(cmd::kPerform) != nullptr ? host.commands->gateOf(*host.commands->find(cmd::kPerform), host.gates)
                                                      : session::Gate{session::GateState::Disabled, "Not available", {}};
    if (kit::button("Perform", performLook, performGate)) {
        (void)host.commands->invoke(cmd::kPerform, host.gates);
    }
    // ADR-2426 (F-8): the Perform button's menu: Go live, and the Show setup page before it.
    ImGui::SetCursorScreenPos(ImVec2(barRight - margin - arrowWidth, top));
    if (kit::button("##perform-menu", {.kind = kit::ButtonKind::Primary, .size = kit::ButtonSize::Bar,
                                       .after = kit::icon::kChevronDown, .tooltip = "Perform: go live, or set the show up first",
                                       .width = arrowWidth, .join = kit::Join::Right})) {
        ImGui::OpenPopup("##perform-menu-popup");
    }
    if (const kit::MenuLook look; ImGui::BeginPopup("##perform-menu-popup")) {
        for (const char* id : {cmd::kPerform, cmd::kShowSetup}) {
            const Command* command = host.commands->find(id);
            if (command == nullptr) {
                continue;
            }
            const session::Gate gate = host.commands->gateOf(*command, host.gates);
            const std::string label = std::string(id == cmd::kPerform ? "Go live..." : "Show setup...");
            if (ImGui::MenuItem(label.c_str(), nullptr, false, gate.enabled())) {
                (void)host.commands->invoke(id, host.gates);
            }
            if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !gate.reason.empty()) {
                ui::tooltip("%s", gate.reason.c_str());
            }
        }
        ImGui::EndPopup();
    }
    ImGui::End();
}

// ---- the usage meter (C0.3) ------------------------------------------------------------------------------------------

void StudioShell::drawUsageMeter(const UsageMeter& meter) {
    const Palette& p = palette();
    const float height = kit::metrics().barButton;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float midY = at.y + height * 0.5f;
    const float h = 5.0f;
    const float words = at.x + kUsageBarWidth + 9.0f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::Dummy(ImVec2(words - at.x + ImGui::CalcTextSize(meter.text.c_str()).x, height));
    dl->AddRectFilled(ImVec2(at.x, midY - h * 0.5f), ImVec2(at.x + kUsageBarWidth, midY + h * 0.5f), p.track, h * 0.5f);
    if (meter.fraction >= 0.0f) {
        dl->AddRectFilled(ImVec2(at.x, midY - h * 0.5f),
                          ImVec2(at.x + std::max(h, kUsageBarWidth * std::min(meter.fraction, 1.0f)), midY + h * 0.5f),
                          meter.tone == AccountTone::Good ? p.accent : toneColour(meter.tone), h * 0.5f);
    }
    kit::textAt(dl, words, midY, meter.text, meter.tone == AccountTone::Good ? p.textMuted : toneColour(meter.tone));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && !meter.tooltip.empty()) {
        ui::tooltip("%s", meter.tooltip.c_str());
    }
}

// ---- the account menu (ADR-2298) -------------------------------------------------------------------------------------

void StudioShell::drawAccountMenu(ShellHost& host) {
    const AccountMenu& menu = host.accountMenu;
    const Palette& p = palette();
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const std::string label = accountButtonLabel(menu);
    const bool clicked = kit::button(label.c_str(), accountButtonLook(menu, ImGui::IsPopupOpen("##account-menu")));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && !ImGui::IsPopupOpen("##account-menu")) {
        ui::tooltip("%s: %s (%s)", menu.what.c_str(), menu.label.c_str(), menu.state.c_str());
    }
    if ((clicked || accountMenuWanted_) && !modals_.any()) {
        accountMenuWanted_ = false;
        ImGui::SetNextWindowPos(ImVec2(start.x, start.y + kit::metrics().barButton + 4.0f));
        ImGui::OpenPopup("##account-menu");
        if (menu.opened) {
            menu.opened();
        }
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(320.0f, 0.0f), ImVec2(460.0f, FLT_MAX));
    const kit::MenuLook look;
    if (!ImGui::BeginPopup("##account-menu")) {
        return;
    }
    kit::caption(menu.title);
    if (!menu.note.empty()) {
        kit::row();
        ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
        ImGui::TextUnformatted((std::string(kit::icon::kWarning) + "  " + menu.note).c_str());
        ImGui::PopStyleColor();
    }
    if (menu.rows.empty()) {
        kit::muted("No accounts yet.");
    }
    const float width = ImGui::GetContentRegionAvail().x;
    for (const AccountMenu::Row& row : menu.rows) {
        ImGui::PushID(row.id.c_str());
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float h = row.detail.empty() ? 20.0f : 36.0f;
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_BLACK_TRANS);
        const bool chosen = ImGui::Selectable((row.label + "##row").c_str(), row.active, 0, ImVec2(width, h));
        ImGui::PopStyleColor();
        if (chosen && menu.choose) {
            menu.choose(row.id);
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 tone = toneColour(row.tone);
        const float lineY = at.y + (row.detail.empty() ? h * 0.5f : 9.0f);
        dl->AddCircleFilled(ImVec2(at.x + 9.0f, lineY), 3.5f, tone);
        kit::textAt(dl, at.x + 24.0f, lineY, row.label, p.text);
        kit::textAt(dl, at.x + width - ImGui::CalcTextSize(row.state.c_str()).x - 4.0f, lineY, row.state, tone);
        if (!row.detail.empty()) {
            kit::textAt(dl, at.x + 24.0f, lineY + 18.0f, row.detail, p.textMuted);
        }
        ImGui::PopID();
    }
    // The usage meter's slot (C0.3) is not drawn until there is usage to show.
    ImGui::Separator();
    if (!menu.footer.empty()) {
        kit::caption(menu.footer);
    }
    if (ImGui::MenuItem("Manage accounts...") && menu.manage) {
        menu.manage();
    }
    ImGui::EndPopup();
}

// ---- the banner strip ------------------------------------------------------------------------------------------------

void StudioShell::drawBannerStrip(ShellHost& host) {
    if (host.banners.empty()) {
        return;
    }
    const kit::Metrics& m = kit::metrics();
    const Palette& p = palette();
    // A viewport side bar, like the project bar: ImGui takes its height out of the work area, so the workspace's
    // dockspace starts below it. One row per banner.
    const float line = kit::buttonSize("Save").y;
    const float pad = 7.0f;
    const float height = (line + m.itemSpacingY) * static_cast<float>(host.banners.size()) - m.itemSpacingY + pad * 2.0f;
    ImGui::PushStyleColor(ImGuiCol_WindowBg, p.raised);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, pad)); // as the top bar's ends
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const bool open = ImGui::BeginViewportSideBar("##studio-banner-strip", ImGui::GetMainViewport(), ImGuiDir_Up,
                                                  height, kBarFlags);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (open) {
        const ImVec2 corner = ImGui::GetWindowPos();
        const float bottom = corner.y + ImGui::GetWindowHeight() - 1.0f;
        kit::divider(ImGui::GetWindowDrawList(), ImVec2(corner.x, bottom), ImGui::GetWindowWidth());
        for (std::size_t i = 0; i < host.banners.size(); ++i) {
            const ShellBanner& b = host.banners[i];
            ImGui::PushID(static_cast<int>(i));
            const bool warn = b.tone == ShellBanner::Tone::Warning;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float midY = at.y + line * 0.5f;
            kit::markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + 8.0f, midY), warn ? kit::icon::kWarning : kit::icon::kInfo,
                        warn ? p.warning : p.accent, 16.0f);
            kit::textAt(ImGui::GetWindowDrawList(), at.x + 24.0f, midY, b.text, p.text);
            const float said = 24.0f + ImGui::CalcTextSize(b.text.c_str()).x + 4.0f;
            float buttons = 0.0f; // at the right end, or after the words when there is no room
            for (const ShellBanner::Action& a : b.actions) {
                buttons += kit::buttonSize(a.label.c_str()).x + m.itemSpacingX;
            }
            ImGui::Dummy(ImVec2(std::max(said, ImGui::GetContentRegionAvail().x - buttons), line));
            for (std::size_t a = 0; a < b.actions.size(); ++a) {
                ImGui::SameLine();
                ImGui::PushID(static_cast<int>(a));
                if (kit::button(b.actions[a].label.c_str()) && b.actions[a].run) {
                    b.actions[a].run();
                }
                ImGui::PopID();
            }
            ImGui::PopID();
        }
    }
    ImGui::End();
}

// ---- the status bar -------------------------------------------------------------------------------------------------

void StudioShell::openStatusTarget(ShellHost& host, const StatusTarget& target) {
    switchTo(host, target.workspace);
    if (!target.panel.empty() && host.store->workspace.current == target.workspace && host.revealPanel) {
        host.revealPanel(target.panel);
    }
}

void StudioShell::drawStatusBar(ShellHost& host, const FrameFacts& frame) {
    const kit::Metrics& m = kit::metrics();
    const Palette& p = palette();
    studio::StudioStore& store = *host.store;
    ImGui::PushStyleColor(ImGuiCol_WindowBg, p.ground);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 0.0f)); // as the top bar's ends
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const bool open = ImGui::BeginViewportSideBar("##studio-status-bar", ImGui::GetMainViewport(), ImGuiDir_Down,
                                                  m.statusBarHeight, kBarFlags);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (!open) {
        ImGui::End();
        return;
    }
    {
        const ImVec2 at = ImGui::GetWindowPos();
        kit::divider(ImGui::GetWindowDrawList(), at, ImGui::GetWindowWidth());
    }
    centreLine(m.statusBarHeight);

    // The items, most important first (A4 4.4). Each is a fact the engine reported.
    struct Item {
        std::string text;
        ImU32 colour;
        ImU32 fill = 0;
        int priority;
        bool mono = false;
        std::function<void()> click;
        std::string tip;
        bool forceTip = false; // a capture shows the tooltip without a pointer (ADR-2450)
        const char* icon = nullptr;
    };
    std::vector<Item> left;
    const bool dirty = store.session.projectOpen() && store.session.dirty();
    left.push_back({frame.saving ? std::string("Saving...") : saveStateText(store.session, store.workspace.scratch),
                    dirty ? p.dirty : p.textMuted, 0, 1});
    if (const std::string show = showChipText(store.show); !show.empty()) {
        left.push_back({show, IM_COL32_WHITE, p.live, 2});
    }
    if (const std::string lock = gpuLockText(store.show); !lock.empty()) {
        const bool waiting = store.show.gpuLock && store.show.gpuLock->contended;
        left.push_back({.text = lock, .colour = waiting ? p.waiting : p.textMuted, .priority = 2, .icon = kit::icon::kGpu});
    }
    if (const std::string jobs = jobsText(store.jobs); !jobs.empty()) {
        const bool held = store.jobs.headline && store.jobs.headline->job.heldOrWaiting();
        Item it{.text = jobs, .colour = held ? p.held : p.processing, .priority = 3, .icon = kit::icon::kJobs};
        it.tip = jobsTip(store.jobs);
        if (store.jobs.headline) {
            it.click = [this, &host, target = jobTarget(*store.jobs.headline)] { openStatusTarget(host, target); };
        }
        left.push_back(std::move(it));
    }
    if (!host.exporting.empty()) {
        Item it{.text = host.exporting, .colour = p.processing, .priority = 3, .icon = kit::icon::kJobs};
        it.tip = "Show the export, or stop it";
        it.click = host.openExporting;
        left.push_back(std::move(it));
    }
    if (!frame.playingLine.empty()) {
        left.push_back({frame.playingLine, p.held, 0, 2}); // ADR-3342
    }
    if (const std::string agent = agentText(store.agents); !agent.empty()) {
        Item it{.text = agent, .colour = p.agent, .priority = 4, .icon = kit::icon::kAgent};
        // Held and paused are states the person can act on: they read as waiting, not as the agent's own colour.
        const studio::AgentTask* task = store.agents.active();
        if (task != nullptr && task->phase != studio::AgentTask::Phase::Working) {
            it.colour = p.held;
        }
        it.tip = agentTip(store.agents);
        it.forceTip = agentTipForced_;
        it.click = [this, &host] { openStatusTarget(host, agentTarget()); };
        left.push_back(std::move(it));
    }
    if (const std::string assets = assetChipText(host.assets); !assets.empty()) {
        left.push_back({.text = assets, .colour = p.warning, .priority = 4, .icon = kit::icon::kExternal});
    }
    if (frame.pausedForSpeed) {
        left.push_back({"Paused while measuring speed", p.processing, 0, 2});
    }
    left.push_back({frame.playhead, frame.playing ? p.text : p.textMuted, 0, 5, true});
    if (!frame.message.empty()) {
        left.push_back({frame.message, p.textMuted, 0, 7});
    }

    // Right: the bell, and the performance details in the corner. Nothing here changes its size. Part of the footer's line until the pointer is on them.
    const std::size_t unread = store.notifications.unread();
    const std::string bellTip = unread == 0 ? std::string("Notifications") : std::to_string(unread) + (unread == 1 ? " new notification" : " new notifications");
    const kit::ButtonLook bellLook{.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::Foot, .icon = kit::icon::kBell,
                                   .tooltip = bellTip.c_str(), .on = notificationsOpen_};
    const kit::ButtonLook infoLook{.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::Foot, .icon = kit::icon::kInfo,
                                   .tooltip = "Performance", .on = ImGui::IsPopupOpen("##fps-popover"),
                                   .ink = frame.fps >= 30.0f ? 0 : p.warning};
    const float infoWidth = kit::buttonSize("###studio-fps", infoLook).x;
    const float bellWidth = kit::buttonSize("###studio-bell", bellLook).x;
    const float rightWidth = bellWidth + kFootGap + infoWidth + 8.0f;
    const float available = ImGui::GetContentRegionAvail().x - rightWidth;

    std::vector<kit::StatusItemSize> sizes;
    for (const Item& it : left) {
        float w = 0.0f;
        if (it.mono) {
            kit::MonoScope mono;
            w = ImGui::CalcTextSize(it.text.c_str()).x;
        } else {
            w = ImGui::CalcTextSize(it.text.c_str()).x;
        }
        sizes.push_back({it.priority, w + (it.fill != 0 ? 12.0f : 0.0f) + (it.icon != nullptr ? kFootMark : 0.0f), !it.text.empty()});
    }
    const std::vector<bool> shown = kit::fitStatusItems(sizes, available, kBetween);
    const float footMid = ImGui::GetWindowPos().y + m.statusBarHeight * 0.5f;
    bool first = true;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (!shown[i]) {
            continue;
        }
        if (!first) {
            kit::barLine(ImGui::GetWindowDrawList(), std::floor(ImGui::GetItemRectMax().x + kBetween * 0.5f), footMid);
            ImGui::SameLine(0.0f, kBetween);
        }
        first = false;
        const Item& it = left[i];
        ImGui::BeginGroup(); // a mark and its words are one thing to point at
        if (it.icon != nullptr) {
            kit::markAt(ImGui::GetWindowDrawList(), ImVec2(ImGui::GetCursorScreenPos().x + 8.0f, footMid), it.icon, it.colour);
            ImGui::Dummy(ImVec2(kFootMark, ImGui::GetTextLineHeight()));
            ImGui::SameLine(0.0f, 0.0f);
        }
        if (it.fill != 0) {
            kit::chip(("status" + std::to_string(i)).c_str(), it.text, it.fill, it.colour, nullptr);
        } else if (it.mono) {
            kit::monoText(it.text, it.colour);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, it.colour);
            ImGui::TextUnformatted(it.text.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::EndGroup();
        if (!it.tip.empty() && ImGui::IsItemHovered()) {
            ui::tooltip("%s", it.tip.c_str());
        } else if (!it.tip.empty() && it.forceTip) {
            ImGui::SetNextWindowPos(ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y - 6.0f), ImGuiCond_Always,
                                    ImVec2(0.0f, 1.0f));
            if (ImGui::BeginTooltip()) {
                ImGui::TextUnformatted(it.tip.c_str());
                ImGui::EndTooltip();
            }
        }
        if (it.click && ImGui::IsItemHovered()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                it.click();
            }
        }
    }

    const float footTop = ImGui::GetWindowPos().y + std::round((m.statusBarHeight - m.footButton) * 0.5f);
    const float footRight = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - 8.0f;
    const ImVec2 info(footRight - infoWidth, footTop);
    const ImVec2 bell(info.x - kFootGap - bellWidth, footTop);
    ImGui::SetCursorScreenPos(info);
    if (kit::button("###studio-fps", infoLook)) {
        ImGui::OpenPopup("##fps-popover");
    }
    kit::barLine(ImGui::GetWindowDrawList(), info.x - std::ceil(kFootGap * 0.5f), footMid);
    ImGui::SetCursorScreenPos(bell);
    if (kit::button("###studio-bell", bellLook)) {
        toggleNotifications();
    }
    bellRight_ = bell.x + bellWidth;
    if (unread > 0) { // on the bell's shoulder, parted from it by what is behind them both
        studio::Severity worst = studio::Severity::Info;
        for (const studio::Notification& n : store.notifications.history) {
            worst = n.read || n.severity == studio::Severity::Success ? worst : std::max(worst, n.severity);
        }
        const ImVec2 at(bell.x + bellWidth * 0.5f + 4.5f, footMid - 4.0f);
        const bool raised = bellLook.on || ImGui::IsItemHovered();
        ImGui::GetWindowDrawList()->AddCircleFilled(at, 4.5f, raised ? p.raised : p.ground, 24);
        ImGui::GetWindowDrawList()->AddCircleFilled(at, 3.0f, severityColour(worst), 24);
    }
    // On its own mark, whose end it keeps to.
    ImGui::SetNextWindowPos(ImVec2(info.x + infoWidth, ImGui::GetWindowPos().y - 4.0f), ImGuiCond_Always, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
    const bool details = ImGui::BeginPopup("##fps-popover");
    ImGui::PopStyleVar();
    if (details) {
        {
            kit::StrongScope strong;
            ImGui::TextUnformatted("Performance");
        }
        const auto row = [](const char* label, const std::string& value) {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(palette().textMuted), "%s", label);
            ImGui::SameLine(160.0f);
            kit::monoText(value);
        };
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%.0f", static_cast<double>(frame.fps));
        row("Frames per second", buf);
        std::snprintf(buf, sizeof(buf), "%.1f ms", frame.frameMs);
        row("Frame", buf);
        std::snprintf(buf, sizeof(buf), "%.1f ms", frame.cpuMs);
        row("CPU", buf);
        if (frame.gpuMs >= 0.0) {
            std::snprintf(buf, sizeof(buf), "%.2f ms", frame.gpuMs);
        } else {
            std::snprintf(buf, sizeof(buf), "not measured");
        }
        row("GPU", buf);
        std::snprintf(buf, sizeof(buf), "%u x %u", frame.width, frame.height);
        row("Canvas", buf);
        if (frame.sceneWidth > 0 && frame.sceneHeight != frame.height) {
            std::snprintf(buf, sizeof(buf), "%u x %u", frame.sceneWidth, frame.sceneHeight);
            row("Scene", buf);
        }
        std::snprintf(buf, sizeof(buf), "%u draws / %u tris", frame.draws, frame.triangles);
        row("Geometry", buf);
        row("Adapter", frame.adapter);
        ImGui::EndPopup();
    }
    ImGui::End();
}

// ---- the workspaces -------------------------------------------------------------------------------------------------

void StudioShell::drawWorkspaces(ShellHost& host) {
    studio::StudioStore& store = *host.store;
    const WorkspaceId current = store.workspace.current;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::SetNextWindowViewport(vp->ID);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, palette().ground);
    const ImGuiWindowFlags hostFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoDocking |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                       ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoSavedSettings;
    ImGui::Begin("##studio-workspaces", nullptr, hostFlags);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);

    // One dock tree per workspace, all kept alive, so a switch is one frame and never rebuilds anything.
    ImGuiID currentDock = 0;
    for (const WorkspaceDef& w : workspaces()) {
        if (w.dockspace.empty()) {
            continue;
        }
        const ImGuiID id = ImGui::GetID(w.dockspace.data(), w.dockspace.data() + w.dockspace.size());
        if (w.id == current) {
            currentDock = id;
            if (resetWanted_ && w.id != WorkspaceId::Advanced) {
                ImGui::DockBuilderRemoveNodeChildNodes(id);
            }
            // The Advanced centre is the canvas's alone (editor_shell); the new workspaces set their own rules.
            kit::dockSpace(id, ImVec2(0.0f, 0.0f), w.id == WorkspaceId::Advanced ? kDockspaceFlags : 0);
        } else {
            kit::dockSpace(id, ImVec2(0.0f, 0.0f),
                             (w.id == WorkspaceId::Advanced ? kDockspaceFlags : 0) | ImGuiDockNodeFlags_KeepAliveOnly);
        }
    }
    if (current == WorkspaceId::Home) {
        // Home is a state, not a workspace (A1 builds it): until then, what it is and the actions that leave it.
        kit::emptyState(kit::icon::kHome, "No project open",
                        "Create a project or open one. Recent projects are in File > Open Recent and in Go to "
                        "Anything (Cmd+K).");
        const float w = 420.0f;
        ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetWindowWidth() - w) * 0.5f));
        for (const char* id : {cmd::kNewProject, cmd::kOpenProject}) {
            if (const Command* c = host.commands->find(id)) {
                ImGui::PushID(id);
                if (kit::gatedButton(c->label.c_str(), host.commands->gateOf(*c, host.gates))) {
                    c->run();
                }
                ImGui::PopID();
                ImGui::SameLine();
            }
        }
        if (ImGui::Button("Continue without a project")) {
            store.setScratch(true);
            (void)store.setWorkspace(WorkspaceId::Advanced);
        }
        if (ImGui::IsItemHovered()) {
            ui::tooltip("Work in the Advanced workspace on the built-in scene. Nothing is saved until you save "
                              "it as a project.");
        }
    }
    ImGui::End();

    if (current == WorkspaceId::Advanced && host.drawAdvanced) {
        host.drawAdvanced(currentDock, rebuildAdvanced_ || (resetWanted_ && current == WorkspaceId::Advanced));
        rebuildAdvanced_ = false;
    } else if (current != WorkspaceId::Home && currentDock != 0 && host.drawWorkspace &&
               host.drawWorkspace(current, currentDock, resetWanted_)) {
        // The workspace drew its own body.
    } else if (current != WorkspaceId::Home && currentDock != 0) {
        // The labelled empty state, docked into the workspace's own tree until its owner fills it.
        const WorkspaceDef& w = workspace(current);
        ImGuiWindowClass cls;
        cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar;
        ImGui::SetNextWindowClass(&cls);
        ImGui::SetNextWindowDockID(currentDock, ImGuiCond_Always);
        const std::string title = std::string(w.label) + "###studio-empty-" + std::string(w.key);
        if (ImGui::Begin(title.c_str(), nullptr, ImGuiWindowFlags_NoCollapse)) {
            kit::emptyState(workspaceIcon(w.id), w.emptyTitle, w.emptyBody);
            const float room = ImGui::GetContentRegionAvail().x;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (room - std::min(room - 32.0f, kit::kEmptyStateWidth)) * 0.5f));
            ImGui::PushStyleColor(ImGuiCol_Text, palette().textDisabled);
            ImGui::TextUnformatted("The Advanced workspace (Cmd+5) has every panel.");
            ImGui::PopStyleColor();
        }
        ImGui::End();
    }
    resetWanted_ = false;
}

// ---- toasts and the notification centre -----------------------------------------------------------------------------

namespace {

constexpr float kNoticeWidth = 360.0f;
constexpr float kNoticeMark = 24.0f; // from its mark to its words

// The rounded window a notice or the list of them is in. Two to pop.
void pushNoticeWindow() {
    const kit::Metrics& m = kit::metrics();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.cardPad, m.cardPad));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, m.radiusDialogCard);
}

// One notice: its mark, its title, who says it, what it says and what can be done about it. `closed` null: no close mark.
void drawNotice(ShellHost& host, const studio::Notification& n, bool strong, std::initializer_list<std::string> commands,
                bool* closed, bool& acted) {
    const Palette& p = palette();
    const kit::Metrics& m = kit::metrics();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    kit::markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + 8.0f, at.y + ImGui::GetTextLineHeight() * 0.5f), severityIcon(n.severity),
                ImGui::GetColorU32(severityColour(n.severity)), 16.0f);
    if (closed != nullptr) {
        ImGui::SetCursorScreenPos(ImVec2(at.x + width - m.valueAction + 4.0f, at.y - 4.0f));
        *closed = kit::iconButton("##dismiss", kit::icon::kClose, "Dismiss", session::Gate::ok(), p.textMuted);
    }
    ImGui::SetCursorScreenPos(ImVec2(at.x + kNoticeMark, at.y));
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - kNoticeMark - (closed != nullptr ? m.valueAction : 0.0f));
    if (strong) {
        kit::StrongScope face;
        ImGui::TextUnformatted(n.title.c_str());
    } else {
        ImGui::TextUnformatted(n.title.c_str());
    }
    ImGui::PopTextWrapPos();
    if (!n.body.empty()) {
        kit::muted(n.body, true);
    }
    if (!n.source.empty() && closed == nullptr) {
        kit::caption(n.source);
    }
    bool beside = false;
    for (const std::string& id : commands) {
        const Command* c = id.empty() ? nullptr : host.commands->find(id);
        if (c == nullptr || !host.commands->gateOf(*c, host.gates).visible()) {
            continue;
        }
        if (std::exchange(beside, true)) {
            ImGui::SameLine();
        } else {
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
        }
        if (kit::button(c->displayLabel().c_str(), {}, host.commands->gateOf(*c, host.gates))) {
            c->run();
            acted = true;
        }
    }
    ImGui::EndGroup();
}

} // namespace

void StudioShell::drawToasts(ShellHost& host) {
    studio::StudioStore& store = *host.store;
    const bool overShow = store.workspace.current == WorkspaceId::Perform;
    auto toasts = store.notifications.toasts(host.now);
    if (overShow) {
        // No toasts over a show (they stay in the centre), except one that answers what the person just asked for.
        std::erase_if(toasts, [](const studio::Notification* n) { return !n->overShow; });
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    float y = vp->WorkPos.y + vp->WorkSize.y - 12.0f;
    const Palette& p = palette();
    std::uint64_t dismiss = 0;
    for (auto it = toasts.rbegin(); it != toasts.rend(); ++it) {
        const studio::Notification& n = **it;
        const float age =
            std::chrono::duration<float, std::milli>(host.now - n.raised).count();
        const float life = std::chrono::duration<float, std::milli>(n.toastUntil - n.raised).count();
        const float alpha = kit::toastAlpha(age, life);
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - 12.0f, y), ImGuiCond_Always, ImVec2(1.0f, 1.0f));
        ImGui::SetNextWindowSizeConstraints(ImVec2(kNoticeWidth, 0.0f), ImVec2(kNoticeWidth, 260.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, p.raised);
        pushNoticeWindow();
        const std::string name = "##toast" + std::to_string(n.id);
        ImGui::Begin(name.c_str(), nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking);
        ImGui::PopStyleVar(2);
        bool closed = false;
        bool acted = false;
        drawNotice(host, n, true, {n.actionCommand, n.secondCommand}, &closed, acted);
        if (closed || acted) {
            dismiss = n.id;
        }
        y -= ImGui::GetWindowHeight() + 8.0f;
        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
    }
    if (dismiss != 0) {
        store.dismissToast(dismiss);
    }
}

void StudioShell::drawNotificationCentre(ShellHost& host) {
    if (!notificationsOpen_) {
        return;
    }
    studio::StudioStore& store = *host.store;
    const Palette& p = palette();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(std::max(bellRight_, vp->WorkPos.x + 428.0f), vp->WorkPos.y + vp->WorkSize.y - 8.0f),
                            ImGuiCond_Always, ImVec2(1.0f, 1.0f)); // it ends where the bell does
    ImGui::SetNextWindowSize(ImVec2(420.0f, std::min(520.0f, vp->WorkSize.y * 0.7f)), ImGuiCond_Always);
    pushNoticeWindow();
    const bool open = ImGui::Begin("Notifications###studio-notifications", &notificationsOpen_,
                                   ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize);
    ImGui::PopStyleVar(2);
    if (open) {
        const kit::Metrics& m = kit::metrics();
        const auto& history = store.notifications.history;
        const kit::ButtonLook quiet{.kind = kit::ButtonKind::Quiet};
        kit::row();
        kit::title("Notifications");
        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        kit::sameLineRight(kit::buttonSize("Mark all read", quiet).x + kit::buttonSize("Clear", quiet).x + m.valueAction + 2.0f * spacing);
        if (kit::button("Mark all read", quiet,
                        store.notifications.unread() > 0 ? session::Gate::ok()
                                                         : session::Gate{session::GateState::Disabled, "Everything is read", {}})) {
            store.markAllRead();
        }
        ImGui::SameLine();
        if (kit::button("Clear", quiet,
                        !history.empty() ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "There is nothing to clear", {}})) {
            store.clearNotifications();
        }
        ImGui::SameLine();
        if (kit::iconButton("##close", kit::icon::kClose, "Close", session::Gate::ok(), p.textMuted, ImVec2(m.valueAction, kit::buttonSize("Clear", quiet).y))) {
            notificationsOpen_ = false;
        }
        ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
        if (ImGui::BeginChild("##list")) {
            if (history.empty()) {
                kit::emptyState(kit::icon::kBell, "Nothing yet", "What Studio tells you appears here, newest first.");
            }
            for (auto it = history.rbegin(); it != history.rend(); ++it) {
                ImGui::PushID(static_cast<int>(it->id));
                const ImVec2 at = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddLine(at, ImVec2(at.x + ImGui::GetContentRegionAvail().x, at.y), p.line);
                ImGui::Dummy(ImVec2(0.0f, 2.0f));
                bool acted = false;
                drawNotice(host, *it, !it->read, {it->actionCommand}, nullptr, acted);
                ImGui::Dummy(ImVec2(0.0f, 2.0f));
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }
    ImGui::End();
}

// ---- Go to Anything (ADR-2295) ---------------------------------------------------------------------------------------

void StudioShell::drawPalette(ShellHost& host) {
    static char buffer[256] = {};
    const char* popup = "Go to Anything###studio-palette";
    if (paletteWanted_ && modals_.any()) {
        paletteWanted_ = false; // ADR-2664: opening a popup from outside the dialog would close the dialog
        paletteInitial_.clear();
    }
    if (paletteWanted_) {
        paletteWanted_ = false;
        buffer[0] = '\0';
        if (!paletteInitial_.empty()) {
            const std::size_t n = std::min(paletteInitial_.size(), sizeof(buffer) - 1);
            paletteInitial_.copy(buffer, n);
            buffer[n] = '\0';
            paletteInitial_.clear();
        }
        paletteCursor_ = 0;
        ImGui::OpenPopup(popup);
        paletteOpen_ = true;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + 48.0f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(600.0f, 0.0f), ImGuiCond_Always);
    const kit::MenuLook look;
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, kit::metrics().radiusDialog);
    const bool shown = ImGui::BeginPopup(popup, ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar();
    if (!shown) {
        paletteOpen_ = false;
        return;
    }
    // Escape closes Go to, from the field too. The field would otherwise take the first Escape to let go of the
    // keyboard and leave the palette up, so a second press was needed to close it (ADR-2697).
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ImGui::CloseCurrentPopup();
    }
    if (ImGui::IsWindowAppearing()) {
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, (kit::metrics().pageButton - kit::metrics().fontUi) * 0.5f));
    const bool enter = ImGui::InputTextWithHint("##query", "Type a command, a workspace, a recent project, or ? for help",
                                                buffer, sizeof(buffer), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::PopStyleVar();
    PaletteSources sources;
    sources.commands = host.commands;
    sources.gates = host.gates;
    sources.recent = host.recentProjects;
    sources.help = host.helpTopics;
    sources.perform = host.store->workspace.current == WorkspaceId::Perform;
    // ADR-2368: @ nodes and # assets come from Inspect's finder, asked every frame (it debounces).
    if (const PaletteQuery q = parsePaletteQuery(buffer); (q.prefix == '@' || q.prefix == '#') && host.find) {
        host.find(q.prefix, q.text);
    }
    if (host.found) {
        sources.found = host.found();
    }
    const std::vector<PaletteItem> items = paletteItems(buffer, sources, 12);
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        paletteCursor_ = std::min(paletteCursor_ + 1, static_cast<int>(items.size()) - 1);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
        paletteCursor_ = std::max(paletteCursor_ - 1, 0);
    }
    paletteCursor_ = std::clamp(paletteCursor_, 0, std::max(0, static_cast<int>(items.size()) - 1));
    const Palette& p = palette();
    int chosen = enter ? paletteCursor_ : -1;
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const PaletteItem& item = items[static_cast<std::size_t>(i)];
        ImGui::PushID(i);
        const bool enabled = item.gate.enabled();
        const char* glyph = item.kind == PaletteKind::Recent ? kit::icon::kFolderOpen
                            : item.kind == PaletteKind::Help ? kit::icon::kInfo
                            : item.kind == PaletteKind::NotYet ? kit::icon::kHeld
                            : item.kind == PaletteKind::Node ? kit::icon::kInspect
                            : item.kind == PaletteKind::Asset ? kit::icon::kFolderOpen
                            : item.kind == PaletteKind::Info ? kit::icon::kSearch
                                                               : kit::icon::kCommand;
        ImGui::BeginDisabled(!enabled);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_BLACK_TRANS); // the words are drawn below, clear of the mark
        if (ImGui::Selectable((item.label + "##row").c_str(), i == paletteCursor_)) {
            chosen = i;
        }
        ImGui::PopStyleColor();
        const float midY = at.y + ImGui::GetTextLineHeight() * 0.5f;
        kit::markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + 9.0f, midY), glyph, ImGui::GetColorU32(p.textMuted), 16.0f);
        kit::textAt(ImGui::GetWindowDrawList(), at.x + 26.0f, midY, item.label, ImGui::GetColorU32(ImGuiCol_Text));
        ImGui::EndDisabled();
        kit::gateTooltip(item.gate);
        if (!item.whyItStays.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ui::tooltip("Stays in Advanced: %s", item.whyItStays.c_str()); // G-2
        }
        const std::string right = !item.keys.empty() ? item.keys : item.detail;
        if (!right.empty()) {
            const float w = ImGui::CalcTextSize(right.c_str()).x;
            ImGui::SameLine(ImGui::GetWindowWidth() - w - 16.0f);
            ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
            ImGui::TextUnformatted(right.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::PopID();
    }
    if (items.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextUnformatted("Nothing matches.");
        ImGui::PopStyleColor();
    }
    if (chosen >= 0 && chosen < static_cast<int>(items.size())) {
        const PaletteItem item = items[static_cast<std::size_t>(chosen)];
        if (!item.gate.enabled() && item.kind == PaletteKind::Command) {
            if (const Command* command = host.commands->find(item.id)) {
                host.commands->refused(*command, item.gate);
            }
        }
        if (item.gate.enabled()) {
            ImGui::CloseCurrentPopup();
            switch (item.kind) {
            case PaletteKind::Command: (void)host.commands->invoke(item.id, host.gates); break;
            case PaletteKind::Recent:
                if (host.openRecent) {
                    host.openRecent(item.id);
                }
                break;
            case PaletteKind::Help:
                if (host.openHelp) {
                    host.openHelp(item.id);
                }
                break;
            case PaletteKind::Node:
            case PaletteKind::Asset:
                if (host.choose) {
                    host.choose(item);
                }
                break;
            case PaletteKind::NotYet:
            case PaletteKind::Info: break;
            }
        }
    }
    ImGui::EndPopup();
}

} // namespace avgen::ui::shell
