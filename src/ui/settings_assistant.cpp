// Settings' pages about the assistant: who it runs on, its accounts and programs, and the agents (settings_panel.cpp has the
// window, the list of every setting and the other pages).

#include "ui/settings_panel.hpp"

#include "ai/gemini_roles.hpp"
#include "app/claude_accounts.hpp"
#include "app/gemini_account.hpp"
#include "app/settings.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/settings_parts.hpp"
#include "ui/shell/account_menu_logic.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cctype>

namespace avgen::ui {

using namespace settings_parts;
namespace cl = app::claude;
namespace gm = app::gemini;

namespace {

kit::Tone toneOf(shell::AccountTone t) {
    switch (t) {
    case shell::AccountTone::Good: return kit::Tone::Good;
    case shell::AccountTone::Warning: return kit::Tone::Warning;
    case shell::AccountTone::Error: return kit::Tone::Bad;
    case shell::AccountTone::Busy:
    case shell::AccountTone::Muted: break;
    }
    return kit::Tone::Muted;
}

// A state at the end of a card's heading: a green dot when all is well, a warning when it is not.
kit::Heading stateOf(const std::string& text, shell::AccountTone t) {
    const bool good = t == shell::AccountTone::Good;
    return {.text = text, .tone = good ? kit::Tone::Muted : toneOf(t), .dot = good ? 1 : -1, .tooltip = {}};
}

std::string versionText(const cl::BinaryInfo& bin) {
    return !bin.version.empty() ? bin.version : bin.checking ? std::string("Checking...") : std::string("Version unknown");
}

void versionAndPlace(const cl::BinaryInfo& bin) {
    if (!bin.installed()) {
        say("Not installed", palette().textMuted);
        return;
    }
    say(versionText(bin));
    ImGui::SameLine();
    say(shortPath(bin.location.path.string()), palette().textMuted);
}

std::string effortLabel(std::string_view effort) {
    if (effort == "xhigh") {
        return "Extra high";
    }
    std::string out(effort);
    if (!out.empty()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

constexpr std::array<std::string_view, 2> kGeminiModels{"gemini-helium", "gemini-4-hydrogen"};
constexpr std::array<std::string_view, 3> kGeminiAgentModels{"", "gemini-helium", "gemini-4-hydrogen"};
constexpr std::array<std::string_view, 4> kGeminiEfforts{"low", "medium", "high", "xhigh"};

std::string geminiModelLabel(std::string_view model) { return model.empty() ? std::string("Same as orchestrator") : ai::geminiModelName(model); }

} // namespace

bool SettingsPanel::geminiInUse() const { return assistantInUse && assistantInUse() == ai::AssistantKind::Gemini; }
bool SettingsPanel::claudeShown() const { return !geminiInUse(); }
bool SettingsPanel::geminiShown() const { return assistantInUse && assistantInUse() != ai::AssistantKind::Claude; }

// ---- Assistant ---------------------------------------------------------------------------------------------------------

void SettingsPanel::drawAssistant() {
    (void)kit::beginCard({.id = "Who", .title = "Assistant", .folds = false});
    row(Item::UseAgents);
    row(Item::RunsOn);
    kit::endCard();
    if (claudeShown()) {
        accountsCard();
        claudeCodeCard();
    }
    if (geminiShown()) {
        googleCards();
    }
}

// ADR-2276: manual-only, turned round.
void SettingsPanel::useAgents() {
    bool use = !settings->studio.manualOnly;
    if (kit::check("##use-agents", &use)) {
        settings->studio.manualOnly = !use;
        if (onManualOnlyChanged) {
            onManualOnlyChanged(!use);
        }
        changed();
    }
}

void SettingsPanel::runsOn() {
    const std::optional<ai::AssistantKind> now = assistantInUse ? assistantInUse() : std::optional(ai::AssistantKind::Claude);
    const bool can = chooseAssistant && !(assistantBusy && assistantBusy());
    const char* why = chooseAssistant ? "A request is running. Let it finish or stop it first." : nullptr;
    const kit::Segment both[] = {{.label = "Claude", .enabled = can, .reason = why}, {.label = "Gemini", .enabled = can, .reason = why}};
    const int at = !now ? -1 : *now == ai::AssistantKind::Gemini ? 1 : 0;
    if (const int to = kit::segmented("##runs-on", both, 2, at); to >= 0 && to != at) {
        assistantError_ = chooseAssistant(to == 1 ? ai::AssistantKind::Gemini : ai::AssistantKind::Claude);
    }
    if (!assistantError_.empty()) {
        kit::cardNote(kit::Tone::Bad, assistantError_);
    }
}

// ---- Claude's accounts (ADR-2298) --------------------------------------------------------------------------------------

void SettingsPanel::accountsCard() {
    (void)kit::beginCard({.id = "Accounts", .title = "Accounts", .folds = false});
    if (claude == nullptr) {
        kit::muted("This session has no preferences folder, so it keeps no Claude accounts.", true);
        kit::endCard();
        return;
    }
    if (!claudeChecked_) {
        claude->checkAll(); // opening the page reads each account's state again
        claudeChecked_ = true;
    }
    const cl::ClaudeSettings& cs = claude->settings();
    ask_ = {};
    bool first = true;
    for (const cl::AccountRecord& a : cs.accounts) {
        ImGui::PushID(a.id.c_str());
        accountRow(a, first);
        ImGui::PopID();
        first = false;
    }
    if (cs.accounts.empty()) {
        kit::muted("No accounts yet. Add one, then sign in with Claude in your browser.", true);
    } else if (cs.find(cs.activeAccount) == nullptr) {
        kit::cardNote(kit::Tone::Warning, "No account is chosen, so the assistant can't work.");
    }
    // Act after the loop: each of these can change the list being drawn.
    const auto report = [this](const Result<void>& r) { claudeError_ = r ? std::string{} : r.error().message; };
    const AccountAsk ask = ask_;
    if (!ask.choose.empty()) {
        report(claude->setActive(ask.choose));
        changed();
    }
    if (!ask.signIn.empty()) {
        report(claude->signIn(ask.signIn));
    }
    if (!ask.cancel.empty()) {
        claude->cancelSignIn(ask.cancel);
    }
    if (!ask.signOut.empty()) {
        report(claude->signOut(ask.signOut));
    }
    if (!ask.remove.empty()) {
        report(claude->remove(ask.remove, ask.force));
        changed();
    }

    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    const bool can = claude->binary().installed();
    const char* label = can ? "Add and sign in" : "Add";
    const kit::ButtonLook look{.tooltip = can ? "Signing in happens in your browser, with Anthropic. AV Gen never sees your password." : nullptr};
    room(claudeAddLabel_, 64);
    ImGui::SetNextItemWidth(std::min(220.0f, std::max(80.0f, ImGui::GetContentRegionAvail().x - kit::buttonSize(label, look).x - 8.0f)));
    const bool enter = ImGui::InputTextWithHint("##claude-add", "Name of a new account", claudeAddLabel_.data(), claudeAddLabel_.size(),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (kit::button(label, look) || enter) {
        if (auto id = claude->add(claudeAddLabel_.c_str()); !id) {
            claudeError_ = id.error().message;
        } else {
            claudeError_.clear();
            std::fill(claudeAddLabel_.begin(), claudeAddLabel_.end(), '\0');
            changed();
            if (can) {
                report(claude->signIn(*id));
            }
        }
    }
    if (!claudeError_.empty()) {
        kit::cardNote(kit::Tone::Bad, claudeError_);
    } else if (!claude->message().empty()) {
        kit::muted(claude->message(), true);
    }
    kit::endCard();
}

// One account: the mark of the one in use, its name over who it is, how it stands, and what can be done with it.
void SettingsPanel::accountRow(const cl::AccountRecord& a, bool first) {
    const Palette& p = palette();
    const kit::Metrics& m = kit::metrics();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool installed = claude->binary().installed();
    const cl::AccountStatus st = claude->status(a.id);
    const shell::AccountTone tone = installed ? shell::accountTone(st.state) : shell::AccountTone::Warning;
    const std::string state = installed ? cl::accountStateText(st.state) : "Claude Code not installed";
    constexpr float kHigh = 46.0f;
    constexpr float kName = 26.0f; // from the left edge to the name
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float midY = at.y + kHigh * 0.5f;
    const float top = midY - m.fieldHeight * 0.5f;
    if (!first) {
        dl->AddLine(at, ImVec2(at.x + width, at.y), ImGui::GetColorU32(p.line));
    }
    ImGui::SetCursorScreenPos(ImVec2(at.x, top));
    if (kit::radio("##active", claude->settings().activeAccount == a.id)) {
        ask_.choose = a.id;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ui::tooltip("Use %s", a.label.c_str());
    }
    if (claudeRenameId_ == a.id) {
        room(claudeRenameLabel_, 64);
        ImGui::SetCursorScreenPos(ImVec2(at.x + kName, top));
        ImGui::SetNextItemWidth(std::clamp(width - kName - 160.0f, 80.0f, 220.0f));
        const bool enter = ImGui::InputText("##rename", claudeRenameLabel_.data(), claudeRenameLabel_.size(), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (kit::button("Save") || enter) {
            if (auto r = claude->rename(a.id, claudeRenameLabel_.c_str()); !r) {
                claudeError_ = r.error().message;
            } else {
                claudeRenameId_.clear();
                claudeError_.clear();
                changed();
            }
        }
        ImGui::SameLine();
        if (kit::button("Cancel##rename")) {
            claudeRenameId_.clear();
        }
    } else {
        const bool busy = st.state == cl::AccountState::Checking || st.state == cl::AccountState::SigningOut || st.state == cl::AccountState::Removing;
        const session::Gate closed{session::GateState::Disabled, busy ? state : std::string("Claude Code is not installed."), {}};
        const bool signingIn = st.state == cl::AccountState::SigningIn;
        const bool in = st.state == cl::AccountState::SignedIn;
        const char* act = signingIn ? "Cancel sign-in" : in ? "Sign out" : st.state == cl::AccountState::Expired ? "Sign in again" : "Sign in";
        const kit::ButtonLook look{.kind = in ? kit::ButtonKind::Quiet : kit::ButtonKind::Normal};
        const float actWide = kit::buttonSize(act, look).x;
        float x = at.x + width - 2.0f * m.valueAction - 4.0f;
        const float markTop = midY - m.valueAction * 0.5f;
        const session::Gate idle = busy ? closed : session::Gate::ok();
        ImGui::SetCursorScreenPos(ImVec2(x, markTop));
        if (kit::iconButton("Rename", kit::icon::kEdit, "Rename", idle, p.textMuted)) {
            claudeRenameId_ = a.id;
            claudeRenameLabel_ = a.label;
        }
        ImGui::SetCursorScreenPos(ImVec2(x + m.valueAction + 4.0f, markTop));
        if (kit::iconButton("Remove", kit::icon::kTrash, "Remove", idle, p.textMuted)) {
            claudeRemoveId_ = a.id;
        }
        x -= actWide + 8.0f;
        ImGui::SetCursorScreenPos(ImVec2(x, top));
        if (kit::button(act, look, signingIn || (installed && !busy) ? session::Gate::ok() : closed)) {
            (signingIn ? ask_.cancel : in ? ask_.signOut : ask_.signIn) = a.id;
        }
        // How it stands.
        const float stateWide = ImGui::CalcTextSize(state.c_str()).x;
        x -= stateWide + 10.0f;
        const ImU32 ink = tone == shell::AccountTone::Good ? p.textMuted : kit::toneColour(toneOf(tone));
        ImGui::SetCursorScreenPos(ImVec2(x, top));
        say(state, ink, stateWide + 1.0f);
        if (tone == shell::AccountTone::Good) {
            x -= 14.0f;
            dl->AddCircleFilled(ImVec2(x + 4.0f, midY), 3.5f, ImGui::GetColorU32(p.success), 16);
        }
        // Who it is (read live from Claude Code, never stored) and until when.
        std::string who = st.email;
        const auto add = [&who](const std::string& part) { who += part.empty() ? "" : (who.empty() ? "" : ", ") + part; };
        add(st.organisation);
        add(signingIn ? std::string("finish signing in in your browser") : cl::expiryText(st));
        const float wide = std::max(40.0f, x - 12.0f - (at.x + kName));
        const float half = who.empty() ? 0.0f : 8.5f;
        ImGui::SetCursorScreenPos(ImVec2(at.x + kName, top - half));
        say(a.label, 0, wide);
        if (!who.empty()) {
            ImGui::PushFont(kit::uiFont(), m.fontCaption + 1.0f);
            ImGui::SetCursorScreenPos(ImVec2(at.x + kName, midY + half - ImGui::GetFrameHeight() * 0.5f));
            say(who, p.textMuted, wide);
            ImGui::PopFont();
        }
    }
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy(ImVec2(width, kHigh - ImGui::GetStyle().ItemSpacing.y));
    if (!st.detail.empty()) {
        kit::cardNote(st.state == cl::AccountState::Error ? kit::Tone::Bad : kit::Tone::Warning, st.detail);
    }
    if (claudeRemoveId_ == a.id) {
        kit::cardNote(kit::Tone::Warning, installed ? "Remove " + a.label + "? AV Gen signs it out first, then deletes its folder."
                                                    : "Claude Code is not installed, so " + a.label + " can't be signed out first. Remove it anyway? "
                                                      "Its sign-in may remain where Claude Code kept it.");
        if (kit::button(installed ? "Sign out and remove" : "Remove anyway", {.kind = kit::ButtonKind::Danger})) {
            ask_.remove = a.id;
            ask_.force = !installed;
            claudeRemoveId_.clear();
        }
        ImGui::SameLine();
        if (kit::button("Keep it")) {
            claudeRemoveId_.clear();
        }
        if (st.state == cl::AccountState::Error && installed) {
            kit::flow(kit::buttonSize("Remove without signing out").x);
            if (kit::button("Remove without signing out")) {
                ask_.remove = a.id;
                ask_.force = true;
                claudeRemoveId_.clear();
            }
        }
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
    }
}

void SettingsPanel::accountsShort() {
    std::string now = "None";
    if (claude != nullptr) {
        const cl::ClaudeSettings& cs = claude->settings();
        if (const cl::AccountRecord* a = cs.find(cs.activeAccount); a != nullptr) {
            now = a->label + ", " + cl::accountStateText(claude->status(a->id).state);
        }
    }
    if (sayAnd(now, 0, "Show")) {
        open(Section::Assistant, nullptr);
    }
}

// ---- Claude Code -------------------------------------------------------------------------------------------------------

void SettingsPanel::claudeCodeCard() {
    if (claude == nullptr) {
        return;
    }
    const cl::BinaryInfo& bin = claude->binary();
    const bool old = bin.installed() && bin.tooOld();
    (void)kit::beginCard({.id = "Claude Code", .title = "Claude Code",
                          .state = stateOf(!bin.installed() ? "Not installed" : old ? "Update needed" : "Installed",
                                           bin.installed() && !old ? shell::AccountTone::Good : shell::AccountTone::Warning),
                          .folds = false});
    row(Item::ClaudeVersion);
    row(Item::ClaudePath);
    if (!bin.installed()) {
        kit::cardNote(kit::Tone::Warning, bin.location.problem.empty() ? std::string("The assistant needs Claude Code. Install it from Anthropic's guide, then press Check again.")
                                                                        : bin.location.problem);
        if (kit::button("Open the install guide", {.icon = kit::icon::kWeb, .tooltip = cl::kInstallDocsUrl}) && openUrl) {
            openUrl(cl::kInstallDocsUrl);
        }
    } else if (old) {
        kit::cardNote(kit::Tone::Warning, std::string("AV Gen needs Claude Code ") + cl::kMinimumVersion + " or later. Run claude update in Terminal.");
    }
    kit::endCard();
}

void SettingsPanel::claudeVersion() {
    if (claude != nullptr) {
        versionAndPlace(claude->binary());
    }
}

void SettingsPanel::claudePath() {
    if (claude == nullptr) {
        return;
    }
    if (!claudePathSeeded_) {
        claudePath_ = claude->settings().executable;
        claudePathSeeded_ = true;
    }
    room(claudePath_, 1024);
    bool pressed = false;
    if (fieldAnd("##claude-path", "Found automatically", claudePath_, "Check again", pressed) || pressed) {
        if (settings != nullptr) {
            settings->claude.executable = typed(claudePath_);
            changed();
        }
        claude->refresh();
    }
}

// ---- Gemini (ADR-3400) -------------------------------------------------------------------------------------------------

void SettingsPanel::googleCards() {
    if (gemini == nullptr || settings == nullptr) {
        (void)kit::beginCard({.id = "Google account", .title = "Google account", .folds = false});
        kit::muted("This session has no preferences folder, so Gemini cannot be set up in it.", true);
        kit::endCard();
        return;
    }
    if (!geminiSeeded_) {
        gemini->refresh(); // opening the page asks agy itself
    }
    const cl::BinaryInfo& bin = gemini->binary();
    const std::string why = gemini->problem();
    (void)kit::beginCard({.id = "Google account", .title = "Google account", .state = stateOf(gemini->stateText(), shell::accountTone(*gemini)), .folds = false});
    row(Item::GoogleAccount);
    if (!why.empty() && bin.installed()) {
        kit::cardNote(kit::Tone::Warning, why);
    }
    kit::endCard();
    (void)kit::beginCard({.id = "Antigravity CLI", .title = "Antigravity CLI",
                          .state = stateOf(bin.installed() ? "Installed" : "Not installed", bin.installed() ? shell::AccountTone::Good : shell::AccountTone::Warning),
                          .folds = false});
    row(Item::AntigravityVersion);
    row(Item::AntigravityPath);
    if (!why.empty() && !bin.installed()) {
        kit::cardNote(kit::Tone::Warning, why);
    }
    kit::endCard();
}

void SettingsPanel::googleAccount() {
    if (gemini == nullptr) {
        return;
    }
    const bool in = gemini->state() == gm::GeminiAccount::SignIn::SignedIn;
    const session::Gate gate = !gemini->binary().installed() ? session::Gate{session::GateState::Disabled, "Antigravity CLI is not installed.", {}}
                               : in                          ? session::Gate{session::GateState::Disabled, "You are signed in.", {}}
                                                             : session::Gate::ok();
    if (sayAnd(gemini->stateText(), 0, "Sign in...", {.tooltip = "Opens Terminal, where Antigravity CLI signs you in with Google"}, gate)) {
        const auto r = gemini->signIn();
        geminiError_ = r ? std::string{} : r.error().message;
    }
    if (!geminiError_.empty()) {
        kit::cardNote(kit::Tone::Bad, geminiError_);
    }
}

void SettingsPanel::antigravityVersion() {
    if (gemini != nullptr) {
        versionAndPlace(gemini->binary());
    }
}

void SettingsPanel::antigravityPath() {
    if (gemini == nullptr || settings == nullptr) {
        return;
    }
    if (!geminiSeeded_) {
        geminiPath_ = settings->gemini.executable;
        geminiSeeded_ = true;
    }
    room(geminiPath_, 1024);
    bool pressed = false;
    if (fieldAnd("##gemini-path", "Found automatically", geminiPath_, "Check again", pressed) || pressed) {
        const std::string path = fullPath(typed(geminiPath_));
        geminiError_ = pathProblem(path);
        if (geminiError_.empty()) {
            settings->gemini.executable = path;
            changed();
        }
        gemini->refresh();
    }
}

// ---- Agents (ADR-2451, ADR-3371) ---------------------------------------------------------------------------------------

SettingsPanel::AgentRow SettingsPanel::agent(int i) const {
    const auto of = [i](auto& own, auto& engine, auto& art, auto& reviewer) {
        static constexpr const char* kNames[] = {"Orchestrator", "Engine agent", "Art agent", "Reviewer"};
        cl::AgentChoice* choice = i == 1 ? &engine : i == 2 ? &art : &reviewer;
        return i == 0 ? AgentRow{kNames[0], nullptr, &own.model, &own.effort}
                      : AgentRow{kNames[i], &choice->enabled, &choice->model, &choice->effort};
    };
    if (geminiInUse()) {
        gm::GeminiSettings& g = settings->gemini;
        return of(g, g.engine, g.art, g.reviewer);
    }
    cl::ClaudeSettings& c = settings->claude;
    return of(c, c.agents.engine, c.agents.art, c.agents.reviewer);
}

void SettingsPanel::agentCombos(const AgentRow& a, float modelWidth, float effortWidth, bool table) {
    const bool google = geminiInUse();
    const std::span<const std::string_view> models = !google          ? std::span<const std::string_view>(cl::kAgentModels)
                                                     : a.on == nullptr ? std::span<const std::string_view>(kGeminiModels)
                                                                       : std::span<const std::string_view>(kGeminiAgentModels);
    const std::span<const std::string_view> efforts =
        google ? std::span<const std::string_view>(kGeminiEfforts) : std::span<const std::string_view>(cl::kAgentEfforts);
    ImGui::BeginDisabled(a.on != nullptr && !*a.on);
    ImGui::SetNextItemWidth(modelWidth);
    bool other = choose("##model", *a.model, models, google ? geminiModelLabel : cl::agentModelName);
    table ? (void)ImGui::TableNextColumn() : ImGui::SameLine();
    ImGui::SetNextItemWidth(effortWidth);
    other = choose("##effort", *a.effort, efforts, effortLabel) || other;
    ImGui::EndDisabled();
    if (other) {
        changed();
    }
}

void SettingsPanel::drawAgents() {
    if (settings == nullptr) {
        return;
    }
    (void)kit::beginCard({.id = "Agents", .title = "Who works for you", .state = {.text = geminiInUse() ? "Gemini" : "Claude"}, .folds = false});
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(6.0f, 2.0f));
    if (ImGui::BeginTable("##agents", 3, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_NoSavedSettings)) {
        for (const float share : {1.3f, 1.4f, 1.0f}) {
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, share);
        }
        ImGui::TableNextRow();
        for (const char* head : {"Agent", "Model", "Effort"}) {
            ImGui::TableNextColumn();
            say(head, palette().textMuted);
        }
        for (int i = 0; i < 4; ++i) {
            const AgentRow a = agent(i);
            const char* tip = kEntries[static_cast<std::size_t>(Item::Orchestrator) + static_cast<std::size_t>(i)].tip;
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (a.on == nullptr) {
                say(a.name);
            } else if (kit::check(a.name, a.on)) {
                changed();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ui::tooltip("%s", tip);
            }
            ImGui::TableNextColumn();
            agentCombos(a, -1.0f, -1.0f, true);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    kit::endCard();
    (void)kit::beginCard({.id = "How many", .title = "How many", .folds = false});
    row(Item::AgentsAtOnce);
    kit::endCard();
}

template <int I>
void SettingsPanel::agentChoice() {
    const AgentRow a = agent(I);
    if (a.on != nullptr) {
        if (kit::check("##on", a.on)) {
            changed();
        }
        ImGui::SameLine();
    }
    const float left = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x;
    agentCombos(a, std::max(40.0f, left * 0.58f), std::max(40.0f, left * 0.42f), false);
}
template void SettingsPanel::agentChoice<0>();
template void SettingsPanel::agentChoice<1>();
template void SettingsPanel::agentChoice<2>();
template void SettingsPanel::agentChoice<3>();

void SettingsPanel::agentsAtOnce() {
    static_assert(cl::kAgentsAtOnceMin == 1 && cl::kAgentsAtOnceMax == 3);
    static constexpr kit::Segment kCounts[] = {{.label = "1"}, {.label = "2"}, {.label = "3"}};
    int& now = geminiInUse() ? settings->gemini.atOnce : settings->claude.agents.atOnce;
    if (const int to = kit::segmented("##agents-at-once", kCounts, 3, now - 1); to >= 0 && to != now - 1) {
        now = to + 1;
        changed();
    }
}

} // namespace avgen::ui
