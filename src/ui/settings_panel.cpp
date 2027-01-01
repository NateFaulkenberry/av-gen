#include "ui/settings_panel.hpp"

#include "footage/reader.hpp"

#include "ui/style.hpp"
#include "app/engine.hpp"
#include "app/interactive_resolution.hpp"
#include "app/claude_accounts.hpp"
#include "ai/gemini_roles.hpp"
#include "ui/claude_notice.hpp"
#include "ui/google_notice.hpp"
#include "app/settings.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/widgets.hpp"

#include <cstdarg>
#include "ui/shell/account_menu_logic.hpp"
#include "ui/theme.hpp"

#include <imgui.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <cctype>
#include <cfloat>
#include <cstdio>

namespace avgen::ui {
namespace {

constexpr std::array<const char*, static_cast<std::size_t>(SettingsPanel::Section::Count)>
    kSectionNames{{"General", "Rendering", "Claude", "Gemini", "Filmed takes", "Advanced"}};

void resizableBuffer(std::string& buffer, std::size_t capacity) {
    if (buffer.size() < capacity) {
        buffer.resize(capacity, '\0');
    }
}

// ADR-2663: a section is a strong title with its muted detail, a rule, and a group gap; a section gap above every one
// but the first, so a heading groups with what it heads.
void sectionHeading(const char* title, const char* detail = nullptr) {
    if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1.0f) {
        kit::gap(kit::Gap::Section);
    }
    kit::strong(title);
    if (detail != nullptr) {
        ImGui::SameLine();
        kit::muted(detail);
    }
    ImGui::Separator();
    kit::gap(kit::Gap::Group);
}

// An explanatory line: muted (readable), not the disabled grey, and wrapped.
void hint(const char* text) { kit::muted(text, true); }

// A row's explanation: muted, wrapped, under its control (the label and value are the row's strong text).
void mutedWrapped(const char* fmt, ...) IM_FMTARGS(1);
void mutedWrapped(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(palette().textMuted));
    ImGui::TextWrappedV(fmt, args);
    ImGui::PopStyleColor();
    va_end(args);
}

void propertyLabel(const char* label, const char* detail = nullptr) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    float labelEnd = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
    if (detail != nullptr) {
        ImGui::SameLine();
        kit::muted(detail);
        labelEnd = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
    }
    // 190 points is the column, not a promise. "Theme" plus "System follows macOS" is wider than
    // that, and `SameLine(190.0f)` put the combo box *on top of* the hint -- two strings in the
    // same pixels, neither readable, which is worse than one of them being cut. The column holds
    // wherever the label fits and yields where it does not.
    ImGui::SameLine(labelColumnX(190.0f, labelEnd, ImGui::GetStyle().ItemSpacing.x));
}

} // namespace

void SettingsPanel::draw(app::Engine& engine) {
    (void)engine;

    // Sections down the left, content on the right. The shape every settings window in every
    // creative tool has, for the reason they all have it: the list is the table of contents.
    const float listWidth = ImGui::CalcTextSize("Rendering").x * 2.4f;
    if (ImGui::BeginChild("settings-sections", ImVec2(listWidth, 0), ImGuiChildFlags_Borders)) {
        for (int i = 0; i < static_cast<int>(Section::Count); ++i) {
            const bool selected = static_cast<int>(section_) == i;
            if (ImGui::Selectable(kSectionNames[static_cast<std::size_t>(i)], selected,
                                  ImGuiSelectableFlags_AllowOverlap, ImVec2(0.0f, 30.0f))) {
                section_ = static_cast<Section>(i);
            }
        }
    }
    ImGui::EndChild();

    ImGui::SameLine();
    if (ImGui::BeginChild("settings-content", ImVec2(0, 0), ImGuiChildFlags_None)) {
        const WrapText wrapChildText;
        switch (section_) {
        case Section::General: drawGeneral(); break;
        case Section::Rendering: drawRendering(); break;
        case Section::Claude: drawClaude(); break;
        case Section::Gemini: drawGemini(); break;
        case Section::FilmedTakes: drawFilmReader(); break;
        case Section::Advanced: drawAdvanced(); break;
        default: break;
        }
        if (!status_.empty()) {
            ImGui::Separator();
            ImGui::TextWrapped("%s", status_.c_str());
        }
    }
    ImGui::EndChild();
}

void SettingsPanel::drawGeneral() {
    sectionHeading("Appearance", "Application-wide");
    hint("Installation preferences apply across projects and follow this machine.");
    if (settings != nullptr) {
        int appearance = static_cast<int>(settings->appearance);
        propertyLabel("Theme", "System follows macOS");
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##appearance-theme", &appearance, "System\0Dark\0Light\0")) {
            settings->appearance = static_cast<app::AppearanceTheme>(std::clamp(appearance, 0, 2));
            if (onAppearanceChanged) {
                onAppearanceChanged(settings->appearance);
            }
            if (onChanged) {
                onChanged();
            }
        }
    }
    // ADR-2276.
    if (settings != nullptr) {
        sectionHeading("Agents", "Agentic or manual");
        bool manual = settings->studio.manualOnly;
        if (ImGui::Checkbox("Do not use agents (manual-only)", &manual)) {
            settings->studio.manualOnly = manual;
            if (onManualOnlyChanged) {
                onManualOnlyChanged(manual);
            }
            if (onChanged) {
                onChanged();
            }
        }
        hint("Create leaves the workspace bar, and new projects open in Inspect.");
    }
    // ADR-3351.
    if (settings != nullptr) {
        sectionHeading("Saving", "Autosave");
        if (ImGui::Checkbox("Save automatically", &settings->studio.autosave) && onChanged) {
            onChanged();
        }
        propertyLabel("Every (minutes)");
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::InputInt("##autosave-minutes", &settings->studio.autosaveMinutes)) {
            settings->studio.autosaveMinutes = std::clamp(settings->studio.autosaveMinutes, 1, 60);
            if (onChanged) {
                onChanged();
            }
        }
    }
    // ADR-3385. Moving the slider removes nothing: it counts from the next clean-up.
    if (settings != nullptr) {
        sectionHeading("Clean-up");
        if (ImGui::Checkbox("Clean up projects automatically", &settings->studio.cleanup) && onChanged) {
            onChanged();
        }
        if (settings->studio.cleanup && !cleanupPaused.empty()) {
            ImGui::TextWrapped("%s", cleanupPaused.c_str());
        }
        static constexpr const char* kStops[] = {"Least", "Balanced", "More"};
        int keep = std::clamp(static_cast<int>(settings->studio.cleanupKeep), 0, 2);
        propertyLabel("How much to keep");
        ImGui::BeginDisabled(!settings->studio.cleanup);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::SliderInt("##cleanup-keep", &keep, 0, 2, kStops[keep], ImGuiSliderFlags_NoInput)) {
            settings->studio.cleanupKeep = static_cast<app::cleanup::Level>(std::clamp(keep, 0, 2));
            if (onChanged) {
                onChanged();
            }
        }
        ImGui::EndDisabled();
    }
    if (settings != nullptr) {
        sectionHeading("Videos");
        propertyLabel("Finished videos go to");
        std::string& folder = settings->studio.videosFolder;
        ImGui::TextWrapped("%s", folder.empty() ? "Inside the project" : folder.c_str());
        const auto set = [this](std::string to) {
            settings->studio.videosFolder = std::move(to);
            if (onChanged) {
                onChanged();
            }
        };
        ImGui::BeginDisabled(!pickFolder);
        if (ImGui::Button("Choose Folder...##videos") && pickFolder) {
            pickFolder([set](std::string chosen) {
                if (!chosen.empty()) {
                    set(std::move(chosen));
                }
            });
        }
        ImGui::EndDisabled();
        if (!folder.empty()) {
            ImGui::SameLine();
            if (ImGui::Button("Keep Inside the Project##videos")) {
                set({});
            }
        }
    }
    // ADR-3417.
    if (settings != nullptr && updateStatus) {
        sectionHeading("Updates", "Newer versions of AV Gen");
        const bool possible = updatesPossible && updatesPossible();
        ImGui::BeginDisabled(!possible);
        bool automatic = settings->studio.updates.automatic;
        if (ImGui::Checkbox("Update automatically", &automatic)) {
            onAutomaticUpdates(automatic);
        }
        if (ImGui::Button("Check Now")) {
            onCheckForUpdates();
        }
        ImGui::EndDisabled();
        hint(updateStatus().c_str());
        if (possible) {
            hint("Asks GitHub once a day. A newer version installs when you quit, never during a show.");
        }
    }
    sectionHeading("Workspace", "Editor layout");
    // ADR-3010: the timeline's track height for projects that have not chosen their own.
    if (settings != nullptr) {
        static constexpr const char* kNames[] = {"compact", "normal", "expanded"};
        int density = 1;
        for (int i = 0; i < 3; ++i) {
            if (settings->timelineDensity == kNames[i]) {
                density = i;
            }
        }
        propertyLabel("Timeline track height", "A project can choose its own");
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##timeline-density", &density, "Compact\0Normal\0Expanded\0")) {
            settings->timelineDensity = kNames[std::clamp(density, 0, 2)];
            if (onChanged) {
                onChanged();
            }
        }
    }
    mutedWrapped(
        "Panel layout is stored separately and restored automatically. Use View > Restore Default "
        "Layout to put the panels back.");
}

void SettingsPanel::drawRendering() {
    if (canvasRenderScale == nullptr) {
        hint("No renderer is attached to this session.");
        return;
    }
    sectionHeading("Viewport", "Editor rendering");
    hint("Offline render settings remain per-project in the Render workspace.");
    propertyLabel("Render scale", "Performance / sharpness");
    float scale = *canvasRenderScale;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##canvas-render-scale", &scale, 0.25f, 1.0f, "%.2f")) {
        *canvasRenderScale = scale;
        if (settings != nullptr) {
            settings->canvasRenderScale = scale;
        }
        if (onChanged) {
            onChanged();
        }
    }
    mutedWrapped(
        "The world is rendered at this fraction of the viewport's pixels and shown stretched to "
        "fill it. Below 1.0 trades sharpness for frame rate, which on a high-density display is "
        "often the better trade.");

    // §15-§17. The slider above has existed since ADR-084 and, being a manual control that nobody
    // finds, has never once been the thing that fixed a slow editor -- the same diagnosis was
    // filed twice, on two different scenes, and both times the answer was "the lever exists".
    // This is the same lever driven by the frame time instead of by a person.
    if (settings != nullptr) {
        ImGui::Spacing();
        // ADR-1080/1083: the same two choices the Live panel shows, kept in the same settings.
        propertyLabel("Live quality", "Auto holds the target frame rate");
        static const char* levels[] = {"Auto", "Ultra", "High", "Medium", "Low", "Emergency"};
        int level = settings->liveQualityPinned ? 1 + static_cast<int>(*settings->liveQualityPinned) : 0;
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##live-quality", &level, levels, 6)) {
            if (level == 0) {
                settings->liveQualityPinned.reset();
            } else {
                settings->liveQualityPinned = static_cast<app::LiveQualityLevel>(level - 1);
            }
            if (onChanged) {
                onChanged();
            }
        }
        mutedWrapped(
            "When the GPU cannot hold the target, Auto lowers the live picture step by step (resolution, then the "
            "fog's detail, motion blur, depth of field and shadow detail, in the order the project asks for) and "
            "raises it again once frames have fit comfortably for a couple of seconds. It only acts when the GPU, not "
            "the interface, is holding up the frame, and it never changes a render. Ultra to Emergency hold one level. "
            "Perform shows the level in force.");
        const bool automatic = !settings->liveQualityPinned.has_value();
        propertyLabel("Target frame rate", "What Auto aims at");
        char target[16];
        std::snprintf(target, sizeof(target), "%d fps", settings->liveTargetFps);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##live-target", target)) {
            for (const int fps : app::kLiveTargetChoices) {
                char label[16];
                std::snprintf(label, sizeof(label), "%d fps", fps);
                if (ImGui::Selectable(label, fps == settings->liveTargetFps)) {
                    settings->liveTargetFps = fps;
                    if (onChanged) {
                        onChanged();
                    }
                }
            }
            ImGui::EndCombo();
        }
        {
            const app::LiveBudget b = app::liveBudget(settings->liveTargetFps);
            mutedWrapped("A %.1f ms frame; the GPU is given %.1f ms of it (12%% is kept for the interface and "
                               "the projector). The display's refresh rate does not set this.",
                               b.targetFrameMs, b.qualityBudgetMs);
        }
        ImGui::BeginDisabled(!automatic);
        // ADR-1024/1083. The ladder's own scales, so the choice is one it can actually hold.
        propertyLabel("Lowest scale", "How far Auto may go");
        char current[16];
        std::snprintf(current, sizeof(current), "%.2fx", static_cast<double>(settings->adaptiveCanvasFloor));
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##adaptive-canvas-floor", current)) {
            for (const float choice : app::kLiveScaleFloorChoices) {
                char label[16];
                std::snprintf(label, sizeof(label), "%.2fx", static_cast<double>(choice));
                if (ImGui::Selectable(label, std::abs(choice - settings->adaptiveCanvasFloor) < 1e-3f)) {
                    settings->adaptiveCanvasFloor = choice;
                    if (onChanged) {
                        onChanged();
                    }
                }
            }
            ImGui::EndCombo();
        }
        mutedWrapped(
            "Below about 0.7x, thin geometry -- rings, wires, tubes a few pixels wide -- breaks up "
            "into dots, and no antialiasing can put it back. Raise this when edges matter more than "
            "frame rate; the lower levels then keep their other reductions at this scale.");
        ImGui::EndDisabled();
    }

    // ADR-1024. Live only: a render keeps the project's own antialiasing and supersampling.
    if (settings != nullptr) {
        ImGui::Spacing();
        propertyLabel("Anti-aliasing", "Live viewport edges");
        const char* modes[] = {"Off", "FXAA"};
        int mode = settings->liveAntialias ? 1 : 0;
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##live-antialias", &mode, modes, 2)) {
            settings->liveAntialias = mode == 1;
            if (onChanged) {
                onChanged();
            }
        }
        mutedWrapped(
            "FXAA smooths stair-stepped edges in the viewport for under half a millisecond; a scene "
            "that asks for more antialiasing still gets more. It cannot restore geometry thinner "
            "than a pixel. Offline renders are unaffected: they use the project's own settings and "
            "supersampling.");
    }

    // ADR-364. Here rather than in the Render panel because it is a property of how this person
    // works on this machine, like the render scale above it, and not of the piece -- opening
    // someone else's project must not change whether your viewport keeps running.
    if (settings != nullptr) {
        ImGui::Spacing();
        propertyLabel("Suspend while rendering", "Give the render the machine");
        bool suspend = settings->suspendViewportDuringRender;
        if (ImGui::Checkbox("##suspend-viewport-during-render", &suspend)) {
            settings->suspendViewportDuringRender = suspend;
            if (onChanged) {
                onChanged();
            }
        }
        mutedWrapped(
            "While an offline render or a path trace is running, stop drawing the world into the canvas. The "
            "interface, the progress and Cancel keep working, and the canvas shows the last frame before the render "
            "started. Turn it off to keep working while a render goes, which suits iterating more than delivering.");
    }
}

// ---- Claude (ADR-2298) -----------------------------------------------------------------------------------------------

namespace {

ImU32 toneColour(shell::AccountTone t) {
    const Palette& p = palette();
    switch (t) {
    case shell::AccountTone::Good: return p.success;
    case shell::AccountTone::Warning: return p.warning;
    case shell::AccountTone::Error: return p.error;
    case shell::AccountTone::Busy: return p.processing;
    case shell::AccountTone::Muted: return p.textMuted;
    }
    return p.textMuted;
}

void colouredText(ImU32 colour, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}

} // namespace

void SettingsPanel::drawClaude() {
    namespace cl = app::claude;
    if (claude == nullptr) {
        ImGui::TextDisabled("This session has no preferences folder, so it keeps no Claude accounts.");
        return;
    }
    const Palette& p = palette();
    if (!claudeChecked_) {
        claude->checkAll(); // opening the section reads each account's state again
        claudeChecked_ = true;
    }
    auto saved = [this] {
        if (onChanged) {
            onChanged();
        }
    };

    drawAssistantChoice();

    // ---- Claude Code itself ----
    sectionHeading("Claude Code", "The assistant runs the Claude Code installed on this Mac");
    const cl::BinaryInfo& bin = claude->binary();
    if (!bin.installed()) {
        colouredText(p.warning, std::string(kit::icon::kWarning) + "  Claude Code is not installed.");
        if (!bin.location.problem.empty()) {
            ImGui::TextWrapped("%s", bin.location.problem.c_str());
        }
        ImGui::TextWrapped("Install it from Anthropic's guide, then come back here. Studio never downloads it.");
        if (ImGui::Button("Open the install guide") && openUrl) {
            openUrl(cl::kInstallDocsUrl);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", cl::kInstallDocsUrl);
    } else {
        propertyLabel("Installed", bin.location.configured ? "From the path below" : "Found on PATH");
        kit::monoText(bin.version.empty() ? (bin.checking ? std::string("checking...") : std::string("version unknown"))
                                          : bin.version);
        ImGui::SameLine();
        kit::monoText(bin.location.path.string(), p.textMuted);
        if (bin.tooOld()) {
            colouredText(p.warning, std::string("Studio needs Claude Code ") + cl::kMinimumVersion +
                                        " or later. Run `claude update` in Terminal.");
        }
    }
    if (!claudePathSeeded_) {
        claudePath_ = claude->settings().executable;
        claudePathSeeded_ = true;
    }
    resizableBuffer(claudePath_, 1024);
    propertyLabel("Path", "Empty: find claude on PATH");
    ImGui::SetNextItemWidth(-90.0f);
    ImGui::InputTextWithHint("##claude-path", "found on PATH", claudePath_.data(), claudePath_.size());
    const bool pathDone = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SameLine();
    if (ImGui::Button("Check Again") || pathDone) {
        if (settings != nullptr) {
            settings->claude.executable = std::string(claudePath_.c_str());
            saved();
        }
        claude->refresh();
    }

    // ---- accounts ----
    sectionHeading("Accounts", "Each account is its own Claude Code sign-in");
    const cl::ClaudeSettings& cs = claude->settings();
    if (cs.accounts.empty()) {
        ImGui::TextWrapped("No accounts yet. Add one below, then sign in with Claude in your browser.");
    }
    std::string chooseId;
    std::string signInId;
    std::string cancelId;
    std::string signOutId;
    std::string removeId;
    bool removeForce = false;
    for (const cl::AccountRecord& a : cs.accounts) {
        ImGui::PushID(a.id.c_str());
        const cl::AccountStatus st = claude->status(a.id);
        const shell::AccountTone tone = bin.installed() ? shell::accountTone(st.state) : shell::AccountTone::Warning;
        const char* stateText = bin.installed() ? cl::accountStateText(st.state) : "Claude Code not installed";
        // Row 1: active, the label, the state.
        if (ImGui::RadioButton("##active", cs.activeAccount == a.id)) {
            chooseId = a.id;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Make %s the active account", a.label.c_str());
        }
        ImGui::SameLine();
        if (claudeRenameId_ == a.id) {
            resizableBuffer(claudeRenameLabel_, 64);
            ImGui::SetNextItemWidth(220.0f);
            const bool enter = ImGui::InputText("##rename", claudeRenameLabel_.data(), claudeRenameLabel_.size(),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            if (ImGui::SmallButton("Save") || enter) {
                if (auto r = claude->rename(a.id, claudeRenameLabel_.c_str()); !r) {
                    claudeError_ = r.error().message;
                } else {
                    claudeRenameId_.clear();
                    claudeError_.clear();
                    saved();
                }
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Cancel##rename")) {
                claudeRenameId_.clear();
            }
        } else {
            {
                kit::StrongScope strong;
                ImGui::TextUnformatted(a.label.c_str());
            }
            ImGui::SameLine();
            kit::chip("state", stateText, 0, toneColour(tone));
        }
        // Row 2: who it is (read live from Claude Code, never stored) and the expiry.
        ImGui::Indent(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x);
        std::string who = st.email;
        if (!st.organisation.empty()) {
            who += (who.empty() ? "" : " · ") + st.organisation;
        }
        if (const std::string exp = cl::expiryText(st); !exp.empty()) {
            who += (who.empty() ? "" : " · ") + exp;
        }
        if (!who.empty()) {
            ImGui::TextDisabled("%s", who.c_str());
        }
        if (st.state == cl::AccountState::SigningIn) {
            colouredText(p.processing, "Signing in... complete it in your browser.");
        }
        if (st.state == cl::AccountState::Expired) {
            colouredText(p.warning, "This sign-in has expired. Sign in again to use the account.");
        }
        if (!st.detail.empty()) {
            colouredText(st.state == cl::AccountState::Error ? p.error : p.warning, st.detail);
        }
        // Row 3: the actions.
        const bool busy = st.state == cl::AccountState::Checking || st.state == cl::AccountState::SigningOut ||
                          st.state == cl::AccountState::Removing;
        if (claudeRemoveId_ == a.id) {
            const bool canSignOut = bin.installed();
            ImGui::TextWrapped(canSignOut ? "Remove %s? Studio signs it out first, then deletes its folder."
                                          : "Claude Code is not installed, so %s cannot be signed out first. Remove "
                                            "it anyway? Its sign-in may remain where Claude Code kept it.",
                               a.label.c_str());
            if (ImGui::Button(canSignOut ? "Sign out and remove" : "Remove anyway")) {
                removeId = a.id;
                removeForce = !canSignOut;
                claudeRemoveId_.clear();
            }
            ImGui::SameLine();
            if (ImGui::Button("Keep it")) {
                claudeRemoveId_.clear();
            }
            if (st.state == cl::AccountState::Error && canSignOut) {
                ImGui::SameLine();
                if (ImGui::Button("Remove without signing out")) {
                    removeId = a.id;
                    removeForce = true;
                    claudeRemoveId_.clear();
                }
            }
        } else {
            ImGui::BeginDisabled(!bin.installed() || busy);
            if (st.state == cl::AccountState::SigningIn) {
                ImGui::EndDisabled();
                if (ImGui::Button("Cancel sign-in")) {
                    cancelId = a.id;
                }
                ImGui::BeginDisabled(true);
            } else if (st.state == cl::AccountState::SignedIn) {
                if (ImGui::Button("Sign out")) {
                    signOutId = a.id;
                }
            } else {
                if (ImGui::Button(st.state == cl::AccountState::Expired ? "Sign in again" : "Sign in")) {
                    signInId = a.id;
                }
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(busy);
            if (ImGui::Button("Rename")) {
                claudeRenameId_ = a.id;
                claudeRenameLabel_ = a.label;
            }
            ImGui::SameLine();
            if (ImGui::Button("Remove")) {
                claudeRemoveId_ = a.id;
            }
            ImGui::EndDisabled();
        }
        ImGui::Unindent(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x);
        ImGui::Spacing();
        ImGui::PopID();
    }
    // Act after the loop: each of these can change the list being drawn.
    auto report = [this](const Result<void>& r) { claudeError_ = r ? std::string{} : r.error().message; };
    if (!chooseId.empty()) {
        report(claude->setActive(chooseId));
        saved();
    }
    if (!signInId.empty()) report(claude->signIn(signInId));
    if (!cancelId.empty()) claude->cancelSignIn(cancelId);
    if (!signOutId.empty()) report(claude->signOut(signOutId));
    if (!removeId.empty()) {
        report(claude->remove(removeId, removeForce));
        saved();
    }

    // Add an account.
    ImGui::Separator();
    resizableBuffer(claudeAddLabel_, 64);
    ImGui::SetNextItemWidth(220.0f);
    const bool enter = ImGui::InputTextWithHint("##claude-add", "Account name (Personal, Studio...)",
                                                claudeAddLabel_.data(), claudeAddLabel_.size(),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    const char* addLabel = bin.installed() ? "Add and sign in" : "Add";
    if (ImGui::Button(addLabel) || enter) {
        if (auto id = claude->add(claudeAddLabel_.c_str()); !id) {
            claudeError_ = id.error().message;
        } else {
            claudeError_.clear();
            std::fill(claudeAddLabel_.begin(), claudeAddLabel_.end(), '\0');
            saved();
            if (bin.installed()) {
                report(claude->signIn(*id));
            }
        }
    }
    if (!claudeError_.empty()) {
        colouredText(p.error, claudeError_);
    } else if (!claude->message().empty()) {
        ImGui::TextDisabled("%s", claude->message().c_str());
    }

    ImGui::Spacing();
    if (const cl::AccountRecord* active = cs.find(cs.activeAccount); active != nullptr) {
        ImGui::TextWrapped("Active: %s. %s", active->label.c_str(), cl::kActiveNotUsedYet);
    } else {
        ImGui::TextDisabled("No active account. %s", cl::kNoActiveAccount);
    }
    ImGui::TextDisabled("Signing in happens in your browser, with Anthropic. Studio never sees or keeps your password "
                        "or a token: Claude Code keeps each account's sign-in in that account's own folder.");
    drawClaudeAgents();
    drawClaudeFolders();
    drawClaudeNotice();
}

// ADR-3424: the last two sections of the page. Nothing here is agreed to or switches anything.
void SettingsPanel::drawClaudeNotice() {
    namespace cl = ui::anthropic;
    const auto items = [](const std::vector<std::pair<std::string, std::string>>& text) {
        for (const auto& [heading, words] : text) {
            ImGui::Spacing();
            kit::strong(heading.c_str());
            ImGui::TextWrapped("%s", words.c_str());
        }
        ImGui::Spacing();
    };
    sectionHeading(cl::kSentTitle);
    items(cl::sentText());
    // A button that does not fit beside the one before it goes under it.
    const auto link = [this](const char* label, const char* url, bool first) {
        if (!first) {
            const ImGuiStyle& style = ImGui::GetStyle();
            const float wide = ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.0f;
            const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
            if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + wide <= right) {
                ImGui::SameLine();
            }
        }
        if (ImGui::Button(label) && openUrl) {
            openUrl(url);
        }
    };
    link("Privacy settings", cl::kPrivacyUrl, true);
    link("Anthropic's terms", cl::kConsumerTermsUrl, false);
    link("Terms for organizations", cl::kCommercialTermsUrl, false);
    sectionHeading(cl::kAbilitiesTitle);
    items(cl::abilitiesText());
}

void SettingsPanel::drawClaudeFolders() {
    namespace cl = app::claude;
    if (settings == nullptr) {
        return;
    }
    const Palette& p = palette();
    std::vector<std::string>& folders = settings->claude.readableFolders;
    bool changed = false;
    sectionHeading("Readable folders");
    // Each folder, everything under it included. The orchestrator and the engine agent may list, search and read here;
    // nothing is ever written. A folder that cannot be read right now says why.
    for (std::size_t i = 0; i < folders.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(folders[i].c_str());
        if (readableFolderProblem) {
            if (const std::string why = readableFolderProblem(folders[i]); !why.empty()) {
                ImGui::SameLine();
                colouredText(p.warning, why);
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Remove")) {
            folders.erase(folders.begin() + static_cast<std::ptrdiff_t>(i));
            foldersError_.clear();
            changed = true;
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
    }
    // The one other folder of the person's the agents take from (ADR-3449). It is set, changed and cleared in its own field.
    if (const std::string& library = settings->claude.agents.materialLibrary; !library.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(library.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("Material library");
    }
    if (folders.size() < cl::kReadableFoldersMax && ImGui::Button("Add folder...") && pickFolder) {
        pickFolder([this](std::string chosen) {
            if (chosen.empty() || settings == nullptr) {
                return; // cancelled
            }
            // Under the home folder it is kept as "~/...", so the setting reads the same on any account.
            std::string entry = chosen;
            while (entry.size() > 1 && entry.back() == '/') {
                entry.pop_back();
            }
            if (const char* home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
                const std::string h = std::filesystem::path(home).lexically_normal().string();
                const std::string hs = h.ends_with('/') ? h : h + "/";
                if (entry == h || entry + "/" == hs) {
                    entry = "~";
                } else if (entry.starts_with(hs)) {
                    entry = "~/" + entry.substr(hs.size());
                }
            }
            std::string why;
            if (!cl::validFolderEntry(entry)) {
                why = "That is not a folder path.";
            } else if (cl::looksLikeCredential(entry)) {
                why = "That folder's name looks like a key or token, which Studio never stores. Rename the folder.";
            } else if (readableFolderProblem) {
                why = readableFolderProblem(entry);
            }
            if (!why.empty()) {
                foldersError_ = why;
                return;
            }
            foldersError_.clear();
            std::vector<std::string>& list = settings->claude.readableFolders;
            if (std::find(list.begin(), list.end(), entry) == list.end()) {
                list.push_back(entry);
                if (onChanged) {
                    onChanged();
                }
            }
        });
    }
    if (!foldersError_.empty()) {
        colouredText(p.error, foldersError_);
    }
    ImGui::Dummy(ImVec2(0.0f, ImGui::GetTextLineHeight()));
    if (changed && onChanged) {
        onChanged();
    }
}

namespace {

// "opus" -> "Opus"; a full model name is shown as it is.
std::string modelLabel(std::string_view model) {
    std::string out(model);
    if (!out.empty() && std::find(app::claude::kAgentModels.begin(), app::claude::kAgentModels.end(), model) !=
                            app::claude::kAgentModels.end()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

std::string effortLabel(std::string_view effort) {
    if (effort == "xhigh") return "Extra high";
    std::string out(effort);
    if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

// A combo over `options` (plus the current value when it is not one of them). True when the person picked another.
bool choiceCombo(const char* id, std::string& value, const auto& options, std::string (*label)(std::string_view)) {
    bool changed = false;
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo(id, label(value).c_str())) {
        const auto row = [&](std::string_view option) {
            const bool selected = value == option;
            if (ImGui::Selectable(label(option).c_str(), selected) && !selected) {
                value = std::string(option);
                changed = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        };
        if (!value.empty() && std::find(options.begin(), options.end(), value) == options.end()) {
            row(value);
        }
        for (std::string_view option : options) row(option);
        ImGui::EndCombo();
    }
    return changed;
}

} // namespace

void SettingsPanel::drawClaudeAgents() {
    namespace cl = app::claude;
    if (settings == nullptr) {
        return;
    }
    const Palette& p = palette();
    cl::ClaudeSettings& cs = settings->claude;
    bool changed = false;

    sectionHeading("Agents", "The orchestrator can hand work to these");
    if (scrollToAgents) {
        ImGui::SetScrollHereY(0.0f);
        scrollToAgents = false;
    }
    ImGui::TextWrapped("The orchestrator is the one you talk to in Create. It may start the agents below for larger "
                       "pieces of work: the engine agent builds and rewires the scene; the art agent makes 3D assets; "
                       "the reviewer looks at the pictures and says what is wrong with them. A change here applies to your next message.");
    ImGui::Spacing();
    if (ImGui::BeginTable("##claude-agents", 4,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoSavedSettings)) {
        ImGui::TableSetupColumn("Agent", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthStretch, 0.5f);
        ImGui::TableSetupColumn("Model", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Effort", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableHeadersRow();
        const auto row = [&](const char* id, const char* name, bool* on, std::string& model, std::string& effort) {
            ImGui::PushID(id);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(name);
            ImGui::TableNextColumn();
            if (on != nullptr) {
                changed |= ImGui::Checkbox("##on", on);
            } else {
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("always");
            }
            ImGui::TableNextColumn();
            changed |= choiceCombo("##model", model, cl::kAgentModels, modelLabel);
            ImGui::TableNextColumn();
            changed |= choiceCombo("##effort", effort, cl::kAgentEfforts, effortLabel);
            ImGui::PopID();
        };
        row("orchestrator", "Orchestrator", nullptr, cs.model, cs.effort);
        row("engine", "Engine agent", &cs.agents.engine.enabled, cs.agents.engine.model, cs.agents.engine.effort);
        row("art", "Art agent", &cs.agents.art.enabled, cs.agents.art.model, cs.agents.art.effort);
        row("reviewer", "Reviewer", &cs.agents.reviewer.enabled, cs.agents.reviewer.model, cs.agents.reviewer.effort);
        ImGui::EndTable();
    }

    ImGui::Spacing();
    propertyLabel("Agents at once", "Each agent uses your weekly limit");
    ImGui::SetNextItemWidth(120.0f);
    changed |= ImGui::SliderInt("##agents-at-once", &cs.agents.atOnce, cl::kAgentsAtOnceMin, cl::kAgentsAtOnceMax);
    cs.agents.atOnce = std::clamp(cs.agents.atOnce, cl::kAgentsAtOnceMin, cl::kAgentsAtOnceMax);
    // The number is fixed when Claude Code starts; the next message after the running work ends starts it again
    // (ControlPlane compares maxConcurrentAgents) and resumes the same conversation.
    hint("A change takes effect with your next message after all running agents have finished.");
    if (changed && onChanged) {
        onChanged();
    }
    drawArtApps(cs.agents.art.enabled);
}

void SettingsPanel::drawArtApps(bool artAgentOn) {
    namespace cl = app::claude;
    if (settings == nullptr) {
        return;
    }
    const Palette& p = palette();
    cl::ClaudeSettings& cs = settings->claude; // where these have always been kept
    bool changed = false;

    // ---- Blender, for the art agent ----
    if (!blenderPathsSeeded_) {
        blenderPath_ = cs.agents.blender;
        blenderMcpPath_ = cs.agents.blenderMcp;
        designerPath_ = cs.agents.designer;
        painterPath_ = cs.agents.painter;
        materialLibraryPath_ = cs.agents.materialLibrary;
        blenderPathsSeeded_ = true;
    }
    resizableBuffer(blenderPath_, 1024);
    resizableBuffer(blenderMcpPath_, 1024);
    resizableBuffer(designerPath_, 1024);
    resizableBuffer(painterPath_, 1024);
    resizableBuffer(materialLibraryPath_, 1024);
    ImGui::Spacing();
    // Each path has its label above it and the field below, across the whole width: beside a long label the field was
    // squeezed and its hint cut off.
    ImGui::TextUnformatted("Blender");
    ImGui::SameLine();
    ImGui::TextDisabled("Empty: look where it is usually installed");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##blender-path", "found automatically", blenderPath_.data(), blenderPath_.size());
    bool pathsDone = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::Spacing();
    ImGui::TextUnformatted("blender-mcp");
    ImGui::SameLine();
    ImGui::TextDisabled("The launcher inside its Python environment");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##blender-mcp-path", "found automatically", blenderMcpPath_.data(), blenderMcpPath_.size());
    pathsDone |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::Spacing();
    ImGui::TextUnformatted("Substance 3D Designer");
    ImGui::SameLine();
    ImGui::TextDisabled("The .app; empty: look in Applications");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##designer-path", "found automatically", designerPath_.data(), designerPath_.size());
    pathsDone |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::Spacing();
    ImGui::TextUnformatted("Substance 3D Painter");
    ImGui::SameLine();
    ImGui::TextDisabled("The .app; empty: look in Applications");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##painter-path", "found automatically", painterPath_.data(), painterPath_.size());
    pathsDone |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::Spacing();
    ImGui::TextUnformatted("Material library");
    ImGui::SameLine();
    ImGui::TextDisabled("A folder of .sbsar materials you downloaded");
    const float chooseWidth = ImGui::CalcTextSize("Choose...").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    ImGui::SetNextItemWidth(-(chooseWidth + ImGui::GetStyle().ItemSpacing.x));
    ImGui::InputTextWithHint("##material-library", "none", materialLibraryPath_.data(), materialLibraryPath_.size());
    pathsDone |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SameLine();
    if (ImGui::Button("Choose...##material-library") && pickFolder) {
        pickFolder([this](std::string chosen) {
            if (chosen.empty() || settings == nullptr || chosen.front() != '/') {
                return; // cancelled
            }
            while (chosen.size() > 1 && chosen.back() == '/') {
                chosen.pop_back();
            }
            materialLibraryPath_ = chosen;
            materialLibraryPath_.resize(1024);
            settings->claude.agents.materialLibrary = chosen;
            if (onChanged) {
                onChanged();
            }
        });
    }
    {
        // What the folder holds, or that it is not there; re-read every couple of seconds so a download shows up.
        const std::string shown = std::string(materialLibraryPath_.c_str());
        const double now = ImGui::GetTime();
        if (shown != libraryNoteFor_ || now - libraryNoteAt_ > 2.0) {
            libraryNoteFor_ = shown;
            libraryNoteAt_ = now;
            const int n = shown.empty() || !materialLibraryCount ? 0 : materialLibraryCount(shown);
            libraryNoteFound_ = shown.empty() || n >= 0;
            libraryNote_ = shown.empty() ? std::string{}
                           : n < 0       ? std::string("Folder not found")
                           : n == 0      ? std::string("No materials in it")
                                         : std::to_string(n) + (n == 1 ? " material" : " materials");
        }
        if (!libraryNote_.empty()) {
            // A disabled row, not bare text, so it is something the E2E suite can find by its words.
            ImGui::Selectable((libraryNote_ + "##material-library-note").c_str(), false, ImGuiSelectableFlags_Disabled);
        }
    }
    if (pathsDone) {
        // An absolute path or nothing (the settings reader drops anything else); trim stray spaces from a paste.
        const auto trimmed = [](const std::string& text) {
            const std::string t(text.c_str());
            const auto a = t.find_first_not_of(" \t\r\n");
            const auto b = t.find_last_not_of(" \t\r\n");
            return a == std::string::npos ? std::string{} : t.substr(a, b - a + 1);
        };
        const std::string blender = trimmed(blenderPath_);
        const std::string mcp = trimmed(blenderMcpPath_);
        const std::string designer = trimmed(designerPath_);
        const std::string painter = trimmed(painterPath_);
        const std::string library = trimmed(materialLibraryPath_);
        const bool ok = (blender.empty() || blender.front() == '/') && (mcp.empty() || mcp.front() == '/') &&
                        (designer.empty() || designer.front() == '/') && (painter.empty() || painter.front() == '/') &&
                        (library.empty() || library.front() == '/');
        if (ok) {
            cs.agents.blender = blender;
            cs.agents.blenderMcp = mcp;
            cs.agents.designer = designer;
            cs.agents.painter = painter;
            cs.agents.materialLibrary = library;
            changed = true;
            agentsError_.clear();
        } else {
            agentsError_ = "A path must start with / (the full path), or be empty.";
        }
    }
    if (!agentsError_.empty()) {
        colouredText(p.error, agentsError_);
    }
    if (artAppNotes) {
        std::string running;
        int count = 0;
        const std::vector<ArtAppNote> notes = artAppNotes();
        for (const ArtAppNote& n : notes) {
            if (!n.available) {
                colouredText(p.warning, std::string(kit::icon::kWarning) + "  The art agent has no " + n.title + " tools: " + n.reason);
            }
        }
        for (const ArtAppNote& n : notes) {
            if (n.available) {
                running += (count == 0 ? "" : " and ") + n.title;
                ++count;
            }
        }
        if (count > 0 && artAgentOn) {
            ImGui::TextDisabled("The art agent can run %s (without a window, in a sandbox, on the CPU).", running.c_str());
        }
    }
    ImGui::Dummy(ImVec2(0.0f, ImGui::GetTextLineHeight())); // room under the last line, so a wrapped note is not cut at the edge
    if (changed && onChanged) {
        onChanged();
    }
}

void SettingsPanel::drawAssistantChoice() {
    sectionHeading("Assistant");
    const std::optional<ai::AssistantKind> now = assistantInUse ? assistantInUse() : std::optional(ai::AssistantKind::Claude);
    const bool busy = assistantBusy && assistantBusy();
    ImGui::BeginDisabled(busy || !chooseAssistant);
    const auto choice = [&](const char* label, ai::AssistantKind kind) {
        if (ImGui::RadioButton(label, now == kind) && now != kind) {
            assistantError_ = chooseAssistant(kind);
        }
        if (busy && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("A request is running. Let it finish or stop it first.");
        }
    };
    choice("Use Claude", ai::AssistantKind::Claude);
    ImGui::SameLine();
    choice("Use Gemini", ai::AssistantKind::Gemini);
    ImGui::EndDisabled();
    if (!assistantError_.empty()) {
        colouredText(palette().error, assistantError_);
    }
}

namespace {

constexpr std::array<std::string_view, 2> kGeminiModels{"gemini-helium", "gemini-4-hydrogen"};
constexpr std::array<std::string_view, 3> kGeminiAgentModels{"", "gemini-helium", "gemini-4-hydrogen"};
constexpr std::array<std::string_view, 4> kGeminiEfforts{"low", "medium", "high", "xhigh"};

std::string geminiModelLabel(std::string_view model) { return model.empty() ? std::string("Same as orchestrator") : ai::geminiModelName(model); }

} // namespace

void SettingsPanel::drawGemini() {
    namespace gm = app::gemini;
    if (gemini == nullptr || settings == nullptr) {
        ImGui::TextDisabled("This session has no preferences folder, so Gemini cannot be set up in it.");
        return;
    }
    const Palette& p = palette();
    gm::GeminiSettings& gs = settings->gemini;
    if (!geminiSeeded_) {
        gemini->refresh(); // opening the section asks agy itself
        geminiPath_ = gs.executable;
        geminiSeeded_ = true;
    }
    bool changed = false;
    drawAssistantChoice();

    // ---- agy ----
    sectionHeading("Antigravity CLI", "Gemini runs through Google's own program, with your Google account");
    const app::claude::BinaryInfo& bin = gemini->binary();
    if (bin.installed()) {
        propertyLabel("Installed");
        kit::monoText(bin.version.empty() ? (bin.checking ? std::string("checking...") : std::string("version unknown")) : bin.version);
        ImGui::SameLine();
        kit::monoText(bin.location.path.string(), p.textMuted);
        propertyLabel("Google account");
        kit::chip("gemini-state", gemini->stateText(), 0, toneColour(shell::accountTone(*gemini)));
    }
    if (const std::string why = gemini->problem(); !why.empty()) {
        ImGui::TextWrapped("%s", why.c_str());
    }
    const bool canSignIn = bin.installed() && gemini->state() != gm::GeminiAccount::SignIn::SignedIn;
    ImGui::BeginDisabled(!canSignIn);
    if (ImGui::Button("Sign in##gemini")) {
        const auto r = gemini->signIn();
        geminiError_ = r ? std::string{} : r.error().message;
    }
    ImGui::EndDisabled();
    if (canSignIn && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Opens Terminal, where Antigravity CLI signs you in with Google");
    }
    if (!geminiError_.empty()) {
        colouredText(p.error, geminiError_);
    }
    resizableBuffer(geminiPath_, 1024);
    propertyLabel("Path", "Empty: find agy");
    ImGui::SetNextItemWidth(-110.0f);
    ImGui::InputTextWithHint("##gemini-path", "found automatically", geminiPath_.data(), geminiPath_.size());
    const bool pathDone = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SameLine();
    if (ImGui::Button("Check Again##gemini") || pathDone) {
        const std::string path(geminiPath_.c_str());
        if (path.empty() || path.front() == '/') {
            geminiError_.clear();
            gs.executable = path;
            changed = true;
        } else {
            geminiError_ = "A path must start with / (the full path), or be empty.";
        }
        gemini->refresh();
    }

    // ---- agents ----
    sectionHeading("Agents", "The orchestrator can hand work to these");
    if (ImGui::BeginTable("##gemini-agents", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoSavedSettings)) {
        ImGui::TableSetupColumn("Agent", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthStretch, 0.5f);
        ImGui::TableSetupColumn("Model", ImGuiTableColumnFlags_WidthStretch, 1.5f);
        ImGui::TableSetupColumn("Effort", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableHeadersRow();
        const auto row = [&](const char* name, bool* on, std::string& model, std::string& effort, const auto& models) {
            ImGui::PushID(name);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(name);
            ImGui::TableNextColumn();
            if (on != nullptr) {
                changed |= ImGui::Checkbox("##on", on);
            } else {
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("always");
            }
            ImGui::TableNextColumn();
            changed |= choiceCombo("##model", model, models, geminiModelLabel);
            ImGui::TableNextColumn();
            changed |= choiceCombo("##effort", effort, kGeminiEfforts, effortLabel);
            ImGui::PopID();
        };
        row("Orchestrator", nullptr, gs.model, gs.effort, kGeminiModels);
        row("Engine agent", &gs.engine.enabled, gs.engine.model, gs.engine.effort, kGeminiAgentModels);
        row("Art agent", &gs.art.enabled, gs.art.model, gs.art.effort, kGeminiAgentModels);
        row("Reviewer", &gs.reviewer.enabled, gs.reviewer.model, gs.reviewer.effort, kGeminiAgentModels);
        ImGui::EndTable();
    }
    ImGui::Spacing();
    propertyLabel("Agents at once", "Each agent uses your allowance");
    ImGui::SetNextItemWidth(120.0f);
    changed |= ImGui::SliderInt("##gemini-at-once", &gs.atOnce, app::claude::kAgentsAtOnceMin, app::claude::kAgentsAtOnceMax);
    gs.atOnce = std::clamp(gs.atOnce, app::claude::kAgentsAtOnceMin, app::claude::kAgentsAtOnceMax);
    if (changed && onChanged) {
        onChanged();
    }
    drawArtApps(gs.art.enabled);
    drawClaudeFolders();

    // ---- what goes to Google ----
    sectionHeading("What goes to Google");
    googleNotice();
    if (ImGui::Button("Google's terms") && openUrl) {
        openUrl(gm::kTermsUrl);
    }
}

void SettingsPanel::poll() {
    if (filmTaken_ || settings == nullptr) {
        return;
    }
    const footage::InstallState s = filmInstaller_.state();
    if (s.stage != footage::InstallState::Stage::Done) {
        return;
    }
    filmTaken_ = true; // whole and agreed to: from here on the agents may use it
    settings->claude.agents.filmReader = s.folder.string();
    settings->claude.agents.filmReaderAgreed = true;
    filmCheckedAt_ = -100.0;
    if (onChanged) {
        onChanged();
    }
}

void SettingsPanel::drawFilmReader() {
    using Stage = footage::InstallState::Stage;
    if (settings == nullptr) {
        return;
    }
    const Palette& p = palette();
    app::claude::AgentSettings& a = settings->claude.agents;
    const auto shown = [this] {
        const std::string t(filmFolder_.c_str());
        const auto from = t.find_first_not_of(" \t\r\n");
        return from == std::string::npos ? std::string{} : t.substr(from, t.find_last_not_of(" \t\r\n") - from + 1);
    };
    if (!filmSeeded_) {
        filmFolder_ = a.filmReader;
        filmAgreed_ = a.filmReaderAgreed;
        filmSeeded_ = true;
    }
    resizableBuffer(filmFolder_, 1024);
    const footage::InstallState s = filmInstaller_.state();
    const bool running = s.stage == Stage::Running;
    if (const double now = ImGui::GetTime(); now - filmCheckedAt_ > 2.0) { // whether it is still there
        filmCheckedAt_ = now;
        const footage::ReaderCheck c = a.filmReader.empty() || !a.filmReaderAgreed ? footage::ReaderCheck{} : footage::checkReader(a.filmReader, false);
        filmReady_ = c.ready;
        filmProblem_ = c.problems.empty() ? std::string{} : c.problems.front();
    }

    sectionHeading("Filmed takes", "Film yourself acting, and a character does what you did");
    ImGui::TextWrapped("Attach a video in Create and say what you do in it: the agents find the parts, read your movement from them and put it on "
                       "a character. Reading needs GEM-X, a separate program that is not part of AV Gen. It takes about 9 GB, runs on this "
                       "Mac with the network off, and is slow: about a minute for each second of video.");
    ImGui::Spacing();
    const std::string state = filmReady_                                      ? "Ready"
                              : !a.filmReader.empty() && a.filmReaderAgreed ? "Not complete: " + filmProblem_
                                                                             : std::string("Not set up");
    // A disabled row, not bare text, so it is something the E2E suite can find by its words.
    ImGui::Selectable((state + "##film-state").c_str(), false, ImGuiSelectableFlags_Disabled);

    ImGui::TextUnformatted("What its licences ask of you");
    if (ImGui::BeginChild("##film-licences", ImVec2(0.0f, ImGui::GetTextLineHeightWithSpacing() * 10.0f), ImGuiChildFlags_Borders)) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(footage::licencesText());
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
    if (ImGui::Button("SAM License") && openUrl) {
        openUrl("https://github.com/facebookresearch/sam-3d-body/blob/main/LICENSE");
    }
    ImGui::SameLine();
    if (ImGui::Button("NVIDIA Open Model License") && openUrl) {
        openUrl("https://www.nvidia.com/en-us/agreements/enterprise-software/nvidia-open-model-license/");
    }
    ImGui::SameLine();
    if (ImGui::Button("Apache License 2.0") && openUrl) {
        openUrl("https://github.com/NVlabs/GEM-X/blob/main/LICENSE");
    }
    ImGui::BeginDisabled(running);
    if (ImGui::Checkbox("I have read the licences and agree to them", &filmAgreed_) && !filmAgreed_ && a.filmReaderAgreed) {
        a.filmReaderAgreed = false; // taken back: the agents stop using it at once
        filmCheckedAt_ = -100.0;
        if (onChanged) {
            onChanged();
        }
    }
    ImGui::Spacing();
    ImGui::TextUnformatted("Folder");
    ImGui::SameLine();
    ImGui::TextDisabled("Outside any project. Delete the folder to remove it");
    const float chooseWidth = ImGui::CalcTextSize("Choose...").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    ImGui::SetNextItemWidth(-(chooseWidth + ImGui::GetStyle().ItemSpacing.x));
    ImGui::InputTextWithHint("##film-folder", "where to install it, or where it already is", filmFolder_.data(), filmFolder_.size());
    ImGui::SameLine();
    if (ImGui::Button("Choose...##film-folder") && pickFolder) {
        pickFolder([this](std::string chosen) {
            if (!chosen.empty() && chosen.front() == '/') {
                filmFolder_ = chosen;
                filmFolder_.resize(1024);
            }
        });
    }
    ImGui::EndDisabled();
    const std::string folder = shown();
    const bool may = !running && filmAgreed_ && !folder.empty() && folder.front() == '/';
    ImGui::BeginDisabled(!may || (filmReady_ && folder == a.filmReader));
    if (ImGui::Button("Install##film")) {
        filmTaken_ = false;
        filmInstaller_.install(folder, filmAgreed_);
    }
    ImGui::SameLine();
    if (ImGui::Button("Use an existing one##film")) {
        filmTaken_ = false;
        filmInstaller_.check(folder, filmAgreed_);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!running);
    if (ImGui::Button("Stop##film")) {
        filmInstaller_.stop();
    }
    ImGui::EndDisabled();
    const std::string words = running ? s.doing : s.stage == Stage::Done ? "Installed" : s.stage == Stage::Stopped ? "Stopped. What arrived is kept; Install goes on from there" : std::string{};
    ImGui::ProgressBar(static_cast<float>(s.progress), ImVec2(-FLT_MIN, 0.0f), words.c_str());
    if (s.stage == Stage::Failed) {
        colouredText(p.error, s.message);
    }
    ImGui::Dummy(ImVec2(0.0f, ImGui::GetTextLineHeight()));
}

void SettingsPanel::drawAdvanced() {
    ImGui::TextDisabled("Where things are stored.");
    ImGui::Separator();
    if (settingsFile.empty()) {
        ImGui::TextWrapped("This session has no preferences directory, so settings are not saved.");
    } else {
        ImGui::TextWrapped("Settings: %s", settingsFile.c_str());
    }
    ImGui::Spacing();
    ImGui::TextWrapped("Claude accounts: Claude Code keeps each account's sign-in in that account's own folder. AV Gen "
                       "never reads, stores or passes a Claude credential.");
    ImGui::Spacing();
    ImGui::TextWrapped("Gemini: Antigravity CLI keeps your Google sign-in in the macOS keychain, and its chats in the .gemini folder in "
                       "your home folder. AV Gen never reads, stores or passes a Google credential.");
}

} // namespace avgen::ui
