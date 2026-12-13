#include "ui/workspace/create_workspace.hpp"

#include "ui/workspace/change_set_logic.hpp"
#include "ui/workspace/create_claude.hpp"
#include "ui/workspace/create_usage_logic.hpp"

#include "ai/control_plane.hpp"
#include "app/edit_system.hpp"
#include "core/log.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h>

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstring>

namespace avgen::ui::workspace {

namespace {

constexpr const char* kHeaderWindow = "Create###create.header";
constexpr const char* kThreadWindow = "Conversation###create.thread";
constexpr const char* kResultsWindow = "Results###create.results";
constexpr const char* kDetailsWindow = "Details###create.details";

constexpr float kRowSpacing = 10.0f;
constexpr float kAvatar = 22.0f;

const char* glyphFor(IterationStatus s) {
    switch (s) {
    case IterationStatus::Working: return kit::icon::kBusy;
    case IterationStatus::NeedsDecision:
    case IterationStatus::HeldDecision:
    case IterationStatus::HeldShow:
    case IterationStatus::ShowEnded: return kit::icon::kHeld;
    case IterationStatus::Done: return kit::icon::kSuccess;
    case IterationStatus::Failed: return kit::icon::kFailed;
    case IterationStatus::Stopped:
    case IterationStatus::Declined: return kit::icon::kClose;
    case IterationStatus::NoOutcome: return kit::icon::kWarning;
    case IterationStatus::Paused: return kit::icon::kHeld;
    }
    return kit::icon::kDot;
}

ImU32 colourFor(IterationStatus s) {
    const Palette& p = palette();
    switch (s) {
    case IterationStatus::Working: return p.agent;
    case IterationStatus::NeedsDecision:
    case IterationStatus::HeldDecision:
    case IterationStatus::ShowEnded: return p.waiting;
    case IterationStatus::HeldShow: return p.held;
    case IterationStatus::Done: return p.success;
    case IterationStatus::Failed: return p.error;
    case IterationStatus::Stopped:
    case IterationStatus::Declined: return p.textMuted;
    case IterationStatus::NoOutcome: return p.warning;
    case IterationStatus::Paused: return p.held;
    }
    return p.textMuted;
}

ImU32 colourFor(ChipRole r) {
    const Palette& p = palette();
    switch (r) {
    case ChipRole::Muted: return p.textMuted;
    case ChipRole::Agent: return p.agent;
    case ChipRole::Held: return p.held;
    case ChipRole::Waiting: return p.waiting;
    case ChipRole::Success: return p.success;
    case ChipRole::Error: return p.error;
    case ChipRole::Warning: return p.warning;
    }
    return p.textMuted;
}

// ADR-2420: one kit token per agent, so a row's chip reads by its word and its colour. The orchestrator is the agent token,
// the art agent the draft one (the creative work), the engine agent the processing one.
ImU32 agentColour(std::string_view role) {
    const Palette& p = palette();
    if (role == "art") {
        return p.draft;
    }
    if (role == "engine") {
        return p.processing;
    }
    return p.agent;
}

ImU32 withAlpha(ImU32 c, float a) {
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    v.w *= a;
    return ImGui::ColorConvertFloat4ToU32(v);
}

// The longest prefix of `text` (one line) that fits `width`, with an ellipsis when cut.
std::string fitLine(std::string_view text, float width) {
    std::string line(text.substr(0, text.find('\n')));
    if (ImGui::CalcTextSize(line.c_str()).x <= width) {
        return line;
    }
    const float ell = ImGui::CalcTextSize("...").x;
    while (!line.empty() && ImGui::CalcTextSize(line.c_str()).x + ell > width) {
        line.pop_back();
        // Never leave half a UTF-8 sequence.
        while (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xC0) == 0x80) {
            line.pop_back();
        }
        if (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xC0) == 0xC0) {
            line.pop_back();
        }
    }
    return line + "...";
}

void heading(std::string_view text) {
    kit::StrongScope strong;
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

void muted(std::string_view text, bool wrap = false) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    if (wrap) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(text.data(), text.data() + text.size());
        ImGui::PopTextWrapPos();
    } else {
        ImGui::TextUnformatted(text.data(), text.data() + text.size());
    }
    ImGui::PopStyleColor();
}

void wrapped(std::string_view text, ImU32 colour = 0) {
    if (colour != 0) {
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopTextWrapPos();
    if (colour != 0) {
        ImGui::PopStyleColor();
    }
}

// A small upper-case group label ("ITERATION 3").
void groupLabel(std::string_view text) {
    std::string upper(text);
    for (char& c : upper) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    kit::StrongScope strong;
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::TextUnformatted(upper.c_str());
    ImGui::PopStyleColor();
}

bool beginRegion(const char* name, ImGuiWindowFlags extra = 0) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoWindowMenuButton;
    ImGui::SetNextWindowClass(&cls);
    return ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoCollapse | extra);
}

// Spans laid out word by word inside `width` from the cursor: the orchestrator's text with its code spans in the
// mono face and its strong spans in the strong face. Advances the cursor past it.
void flowSpans(const std::vector<TextSpan>& spans, float width, ImU32 colour) {
    const Palette& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float lineH = ImGui::GetTextLineHeight();
    const float lineStep = lineH + 2.0f;
    float x = 0.0f;
    float y = 0.0f;
    for (const TextSpan& span : spans) {
        std::unique_ptr<kit::MonoScope> mono;
        std::unique_ptr<kit::StrongScope> strong;
        if (span.code) {
            mono = std::make_unique<kit::MonoScope>();
        } else if (span.strong) {
            strong = std::make_unique<kit::StrongScope>();
        }
        std::string_view rest = span.text;
        while (!rest.empty()) {
            // One word and the spaces after it.
            std::size_t end = 0;
            while (end < rest.size() && rest[end] != ' ') {
                ++end;
            }
            std::size_t spaces = end;
            while (spaces < rest.size() && rest[spaces] == ' ') {
                ++spaces;
            }
            const std::string word(rest.substr(0, end));
            const std::string gap(rest.substr(end, spaces - end));
            rest.remove_prefix(spaces);
            const float w = ImGui::CalcTextSize(word.c_str()).x;
            if (x > 0.0f && x + w > width) {
                x = 0.0f;
                y += lineStep;
            }
            const ImVec2 at(start.x + x, start.y + y);
            if (span.code && !word.empty()) {
                dl->AddRectFilled(ImVec2(at.x - 2.0f, at.y - 1.0f), ImVec2(at.x + w + 2.0f, at.y + lineH + 1.0f),
                                  p.raised, 3.0f);
            }
            dl->AddText(at, span.code ? p.text : colour, word.c_str());
            x += w + ImGui::CalcTextSize(gap.c_str()).x;
        }
    }
    ImGui::SetCursorScreenPos(start);
    ImGui::Dummy(ImVec2(width, y + lineH));
}

// Text that looks like plain text and behaves like text in any chat window: a frameless, transparent, read-only
// multiline field sized to its wrapped height, so a drag selects, a double-click picks a word, Cmd+A takes the whole
// message and Cmd+C copies. The field has no scrollbar and exactly fits its text, so the mouse wheel falls through
// to the thread. `id` must be stable per piece of text (the row key plus a part index): the selection lives in it.
void selectableText(const std::string& id, std::string_view text, float width, ImU32 colour,
                    const std::string* whole = nullptr) {
    if (text.empty()) {
        return;
    }
    const std::string buf(text);
    const float lineH = ImGui::GetTextLineHeight();
    const float h = std::max(lineH, ImGui::CalcTextSize(buf.c_str(), nullptr, false, std::max(10.0f, width - 1.0f)).y) + 2.0f;
    ImGui::PushStyleColor(ImGuiCol_FrameBg, 0);
    ImGui::PushStyleColor(ImGuiCol_Border, 0);
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 0.0f);
    ImGui::InputTextMultiline(("##sel" + id).c_str(), const_cast<char*>(buf.c_str()), buf.size() + 1,
                              ImVec2(width, h), ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_WordWrap);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(3);
    // The right-click menu: Copy (the selection, or the whole message when nothing is selected) and Select all.
    // `whole` is the text of the entire message (several fields can make one message); null: this field's text.
    static std::string selection; // captured at the click: opening the popup takes the field's focus
    static ImGuiID selectAllId = 0;
    const ImGuiID fieldId = ImGui::GetItemID();
    if (selectAllId == fieldId) {
        if (ImGuiInputTextState* state = ImGui::GetInputTextState(fieldId)) {
            state->SelectAll();
            selectAllId = 0;
        }
    }
    const bool rightClicked = ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGui::PushID(id.c_str());
    if (rightClicked) {
        selection.clear();
        if (const ImGuiInputTextState* state = ImGui::GetInputTextState(fieldId); state && state->HasSelection()) {
            const int a = std::min(state->GetSelectionStart(), state->GetSelectionEnd());
            const int b = std::max(state->GetSelectionStart(), state->GetSelectionEnd());
            if (a >= 0 && static_cast<std::size_t>(b) <= buf.size()) {
                selection = buf.substr(static_cast<std::size_t>(a), static_cast<std::size_t>(b - a));
            }
        }
        ImGui::OpenPopup("##msgmenu");
    }
    if (ImGui::BeginPopup("##msgmenu")) {
        if (ImGui::MenuItem("Copy")) {
            ImGui::SetClipboardText(!selection.empty() ? selection.c_str()
                                    : whole != nullptr ? whole->c_str()
                                                       : std::string(text).c_str());
        }
        if (ImGui::MenuItem("Select all")) {
            ImGui::ActivateItemByID(fieldId);
            selectAllId = fieldId;
        }
        ImGui::EndPopup();
    }
    ImGui::PopID();
}

// The orchestrator's text: headings, lists and code, each block a selectable field (inline bold and `code` marks are
// dropped from the text, so what is copied is what is read).
void richText(const std::string& key, std::string_view text, float width, const std::string& whole) {
    const Palette& p = palette();
    bool first = true;
    int index = 0;
    for (const TextBlock& b : parseBlocks(text)) {
        if (!first) {
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
        }
        first = false;
        const std::string id = key + "/" + std::to_string(index++);
        const std::string plain = blockPlainText(b);
        switch (b.kind) {
        case TextBlockKind::Paragraph: selectableText(id, plain, width, p.text, &whole); break;
        case TextBlockKind::Heading: {
            kit::StrongScope strong;
            selectableText(id, plain, width, p.text, &whole);
            break;
        }
        case TextBlockKind::Bullet: {
            const float indent = ImGui::CalcTextSize("\xe2\x80\xa2 ").x + 4.0f;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddText(at, p.textMuted, "\xe2\x80\xa2");
            ImGui::SetCursorScreenPos(ImVec2(at.x + indent, at.y));
            selectableText(id, plain, std::max(20.0f, width - indent), p.text, &whole);
            ImGui::SetCursorScreenPos(ImVec2(at.x, ImGui::GetCursorScreenPos().y));
            break;
        }
        case TextBlockKind::Code: {
            kit::MonoScope mono;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const std::string code = b.spans.empty() ? std::string{} : b.spans.front().text;
            const ImVec2 size = ImGui::CalcTextSize(code.c_str(), nullptr, false, width - 12.0f);
            ImGui::GetWindowDrawList()->AddRectFilled(at, ImVec2(at.x + width, at.y + size.y + 10.0f), p.raised, 3.0f);
            ImGui::SetCursorScreenPos(ImVec2(at.x + 6.0f, at.y + 5.0f));
            selectableText(id, code, width - 12.0f, p.text, &whole);
            ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + size.y + 10.0f));
            ImGui::Dummy(ImVec2(width, 0.0f));
            break;
        }
        }
    }
}

constexpr std::string_view kExamples[] = {
    "Make the fog breathe with the bass",
    "Add a slow camera push toward the centre over the first chorus",
    "Warmer light, and let the highs sparkle on the surfaces",
};

} // namespace

// ---- commands ----------------------------------------------------------------------------------------------------

CreateWorkspace::CreateWorkspace(std::string runToken) : model_(std::move(runToken)) {
    // The notes read Studio through this workspace's own hooks, at the time they are used (the host sets them later).
    notes_.model = &model_;
    // The result viewer draws the notes over its panes (ADR-2360 amendment).
    viewer_.overlay = [this](ImDrawList& dl, const ViewerPane& pane) { notes_.drawViewerPane(dl, pane); };
    viewer_.claimsInput = [this] { return notes_.viewerClaimsInput(); };
    viewer_.toolbarExtra = [this] { notes_.drawViewerToolbar(); };
    NotesHost& h = notes_.host;
    h.nodeExists = [this](const std::string& node) { return !nodeExists || nodeExists(node); };
    h.openInInspect = [this](const std::string& node) {
        if (openNote) {
            openNote(node);
        }
    };
    h.seekTo = [this](double t) {
        if (seekTo) {
            seekTo(t);
        }
    };
    h.playhead = [this] { return playhead ? playhead() : 0.0; };
    h.selectedNode = [this] { return selectedNode ? selectedNode() : std::string{}; };
    h.pickViewport = [this](double u, double v) {
        if (pickViewport) {
            pickViewport(u, v);
        }
    };
    h.requestRevision = [this] { requestRevision(); };
    h.revisionGate = [this] { return revisionGate(composerFacts(), model_.notes().openCount()); };
}

void CreateWorkspace::registerCommands() {
    if (commands == nullptr) {
        return;
    }
    const auto add = [this](shell::Command c) {
        if (auto r = commands->add(std::move(c)); !r) {
            log::error("create: {}", r.error().message);
        }
    };
    {
        shell::Command c;
        c.id = cmd::kSend;
        c.label = "Send Message";
        c.category = "Create";
        // Text scope: Cmd+Enter while typing the message. The app's key dispatch leaves a text field alone, so the
        // composer resolves the chord through the registry itself (`drawComposer`).
        c.keys = {*shell::KeyChord::parse("Cmd+Return")}; // Enter sends too (the composer); Shift+Enter is a new line
        c.scope = shell::Scope::text();
        c.help = "send your message to the orchestrator (Enter; Shift+Enter for a new line); while an iteration runs it "
                 "waits for the next turn";
        c.gate = [this] { return sendGate(composerFacts()); };
        c.run = [this] { send(); };
        add(std::move(c));
    }
    {
        shell::Command c;
        c.id = cmd::kRequestRevision;
        c.label = "Request Revision";
        c.category = "Create";
        c.help = "start the next iteration with the open notes in its briefing";
        c.gate = [this] { return revisionGate(composerFacts(), model_.notes().openCount()); };
        c.run = [this] { requestRevision(); };
        add(std::move(c));
    }
    {
        shell::Command c;
        c.id = cmd::kStop;
        c.label = "Stop Iteration";
        c.category = "Create";
        c.liveSafe = true; // Stop is always reachable (decision O2)
        c.help = "stop the running iteration; what it changed so far is rolled back";
        c.gate = [this] { return stopGate(composerFacts()); };
        c.run = [this] { stop(); };
        add(std::move(c));
    }
    {
        shell::Command c;
        c.id = cmd::kUndoIteration;
        c.label = "Undo Iteration";
        c.category = "Create";
        c.help = "take back the newest iteration as one undo (the same as Edit > Undo)";
        c.gate = [this] {
            const Iteration* it = model_.log().newest();
            return edits == nullptr ? session::Gate{session::GateState::Hidden, "No edit history", {}}
                                    : undoIterationGate(it, edits->history().stateId(), edits->history().canUndo());
        };
        c.run = [this] { undoIteration(); };
        add(std::move(c));
    }
    {
        shell::Command c;
        c.id = cmd::kToggleDetails;
        c.label = "Show Details";
        c.category = "Create";
        c.liveSafe = true;
        c.help = "an iteration's details: each step it took, what it changed, and Undo iteration";
        c.checked = [this] { return detailsOpen_; };
        c.run = [this] { toggleDetails(); };
        add(std::move(c));
    }
}

void CreateWorkspace::setDraft(const std::string& text) {
    std::fill(draft_.begin(), draft_.end(), '\0');
    text.copy(draft_.data(), std::min(text.size(), draft_.size() - 1));
    focusComposer_ = true;
    status_.clear();
}

void CreateWorkspace::compose(const std::string& reference) {
    std::string text = "About " + reference + ": ";
    const std::string kept(draft_.c_str()); // a draft already typed is kept, after the reference
    text += kept;
    if (text.size() >= draft_.size()) {
        text.resize(draft_.size() - 1);
    }
    std::fill(draft_.begin(), draft_.end(), '\0');
    text.copy(draft_.data(), text.size());
    focusComposer_ = true;
    status_.clear();
}

void CreateWorkspace::send() {
    const ComposerFacts facts = composerFacts();
    if (!sendGate(facts).enabled()) {
        return;
    }
    std::string text = composerSendText(draft_.c_str());
    if (text.empty() && facts.waiting == 0) {
        std::fill(draft_.begin(), draft_.end(), '\0');
        return;
    }
    if (sendAction(facts) == SendAction::Queue) {
        // The orchestrator is mid-turn: the message waits for its next one.
        model_.queue(std::move(text));
        std::fill(draft_.begin(), draft_.end(), '\0');
        status_.clear();
        return;
    }
    if (!weeklyGuardAllows(false)) {
        return;
    }
    if (model_.sendWithWaiting(std::move(text), std::chrono::system_clock::now())) {
        std::fill(draft_.begin(), draft_.end(), '\0');
        selectedId_.clear();
        status_.clear();
    } else {
        status_ = "The orchestrator could not start: an iteration is already running";
    }
}

bool CreateWorkspace::weeklyGuardAllows(bool revision) {
    if (weeklyPass_) {
        weeklyPass_ = false; // Send anyway: this one message goes, and the next is asked about again
        weeklyPrompt_.clear();
        return true;
    }
    const std::string text = weeklyGuardText(captureWeekly_ ? captureWeekly_ : weeklyUtilisation(model_.plane));
    if (text.empty()) {
        weeklyPrompt_.clear();
        return true;
    }
    weeklyPrompt_ = text;
    weeklyPromptRevision_ = revision;
    status_.clear();
    return false;
}

void CreateWorkspace::drawWeeklyGuard() {
    const Palette& p = palette();
    ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
    ImGui::TextUnformatted(kit::icon::kWarning);
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::TextWrapped("%s", weeklyPrompt_.c_str());
    ImGui::PushStyleColor(ImGuiCol_Button, p.accentMuted);
    const bool anyway = ImGui::Button("Send anyway");
    ImGui::PopStyleColor();
    ImGui::SameLine();
    const bool switchAccount = ImGui::Button("Switch account");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    muted("Your message is kept in the box below.");
    if (anyway) {
        weeklyPass_ = true;
        if (weeklyPromptRevision_) {
            requestRevision();
        } else {
            send();
        }
        weeklyPass_ = false;
        weeklyPrompt_.clear();
    } else if (switchAccount) {
        // One other signed-in account: switch to it, and the next send is asked about against that one. Otherwise the
        // accounts are in Settings.
        std::vector<AccountChoice> others;
        if (accounts) {
            for (const AccountChoice& a : accounts()) {
                if (a.signedIn && !a.active) {
                    others.push_back(a);
                }
            }
        }
        weeklyPrompt_.clear();
        if (others.size() == 1 && chooseAccount && chooseAccount(others.front().id)) {
            status_ = "Switched to " + others.front().label + ". Send again when you are ready.";
        } else if (openSettings) {
            openSettings();
        }
    }
}

void CreateWorkspace::requestRevision() {
    if (!revisionGate(composerFacts(), model_.notes().openCount()).enabled()) {
        return;
    }
    std::string text(draft_.c_str());
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.pop_back();
    }
    if (!weeklyGuardAllows(true)) {
        return;
    }
    BriefingFacts facts;
    facts.nodeExists = [this](const std::string& node) { return !nodeExists || nodeExists(node); };
    if (model_.requestRevision(std::move(text), facts, std::chrono::system_clock::now())) {
        std::fill(draft_.begin(), draft_.end(), '\0');
        selectedId_.clear();
        status_.clear();
    } else {
        status_ = "The revision could not start: an iteration is already running";
    }
}

void CreateWorkspace::stop() {
    if (plane == nullptr || !stopGate(composerFacts()).enabled()) {
        return;
    }
    if (currentPause()) {
        stopPaused(false);
        return;
    }
    if (const std::shared_ptr<ai::AgentTask> task = plane->currentTask();
        task != nullptr && task->state() == ai::TaskState::Held) {
        // Held: the card has the choice. This button never undoes under a running show.
        const auto card = heldCardFor(*task);
        stopHeld(card && card->showRunning);
        return;
    }
    // Reaches the running tool call and Claude Code's turn; what the task changed is rolled back together.
    plane->cancelCurrentTask();
    status_ = "Stopping; what it changed so far is rolled back";
}

void CreateWorkspace::undoIteration() {
    if (commands == nullptr || edits == nullptr) {
        return;
    }
    const Iteration* it = model_.log().newest();
    if (!undoIterationGate(it, edits->history().stateId(), edits->history().canUndo()).enabled()) {
        return;
    }
    // One Cmd+Z: the registry's own Edit > Undo, so the person's undo and the iteration's are the same command.
    const shell::GateContext ctx = gates ? gates() : shell::GateContext{};
    const session::Gate g = commands->invoke(shell::cmd::kUndo, ctx);
    status_ = g.enabled() ? fmt::format("Undid iteration {}", it->n) : "Could not undo: " + g.reason;
}

void CreateWorkspace::switchAndResume(const std::string& accountId) {
    if (plane == nullptr || !chooseAccount) {
        return;
    }
    const Iteration* it = model_.log().newest();
    const std::string label = accountLabel(accountId);
    if (!chooseAccount(accountId)) {
        status_ = "Could not switch to " + label;
        return;
    }
    if (claude::resume(*plane)) {
        if (it != nullptr) {
            notices_[it->id].push_back(fmt::format("Switched to {}; the iteration continues.", label));
        }
        status_.clear();
    } else {
        status_ = "Switched to " + label + ", but the iteration could not resume";
    }
}

void CreateWorkspace::answerDecision(const std::string& decisionId, const std::string& option) {
    if (plane == nullptr) {
        return;
    }
    std::string why;
    if (plane->answerDecision(decisionId, option, &why)) {
        status_.clear();
    } else {
        status_ = "Could not answer: " + (why.empty() ? std::string("the question is no longer open") : why);
    }
}

void CreateWorkspace::resumeHeld() {
    if (plane != nullptr && !plane->resumeCurrentTask()) {
        status_ = "Could not resume: a show is still running, or nothing is held";
    } else {
        status_.clear();
    }
}

void CreateWorkspace::stopHeld(bool keepChanges) {
    if (plane == nullptr) {
        return;
    }
    if (plane->stopCurrentTask(keepChanges)) {
        status_ = keepChanges ? "Stopped; what it changed is kept" : "Stopped; what it changed was undone";
    } else {
        status_ = "Could not stop: nothing is held";
    }
}

void CreateWorkspace::resumePaused() {
    if (plane != nullptr && !claude::resume(*plane)) {
        status_ = "Could not resume: the iteration is not paused";
    }
}

void CreateWorkspace::stopPaused(bool keepChanges) {
    if (plane == nullptr) {
        return;
    }
    if (claude::stop(*plane, keepChanges)) {
        status_ = keepChanges ? "Stopped; what it changed is kept" : "Stopped; what it changed was undone";
    } else {
        status_ = "Could not stop: the iteration is not paused";
    }
}

bool CreateWorkspace::captureOpen(const std::string& what) {
    if (what == "create-details") {
        detailsOpen_ = true;
        return true;
    }
    if (what.starts_with("create-weekly:")) { // ADR-2451: a weekly reading, and a message that meets the guard
        try {
            captureWeekly_ = std::stod(what.substr(14));
        } catch (const std::exception&) {
            return false;
        }
        scriptGuard_ = true;
        return true;
    }
    if (what == "create-expand") { // ADR-2420: every delegation row open
        expandAll_ = true;
        return true;
    }
    if (what.starts_with("create-changes:")) { // ADR-2450: Details > What changed, filtered to an agent ("art", "engine", "avgen")
        detailsOpen_ = true;
        changesFilter_ = what.substr(15);
        return true;
    }
    if (what.starts_with("create-steps:")) { // ADR-2420: Details > Steps, filtered to an agent ("art", "engine", "avgen")
        detailsOpen_ = true;
        stepsFilter_ = what.substr(13);
        return true;
    }
    if (what.starts_with("create-filter:")) {
        if (const auto f = filterFromName(what.substr(14))) {
            filter_ = *f;
            return true;
        }
        return false;
    }
    if (what.starts_with("create-viewer:")) {
        if (const auto m = modeFromName(what.substr(14))) {
            captureMode_ = *m;
            return true;
        }
        return false;
    }
    if (what == "create-note-viewer") { // C1: pin notes on the pictures the viewer shows (A, and B when there is one)
        scriptNoteViewer_ = true;
        return true;
    }
    if (what == "create-note-result") { // C1: open the newest result's picture and pin a note on it
        scriptNoteResult_ = true;
        return true;
    }
    if (what.starts_with("create-send:")) {
        scriptedSends_.push_back(what.substr(12));
        return true;
    }
    return false;
}

std::string CreateWorkspace::accountLabel(const std::string& id) const {
    if (accounts) {
        for (const AccountChoice& a : accounts()) {
            if (a.id == id) {
                return a.label;
            }
        }
    }
    return {};
}

std::optional<claude::Pause> CreateWorkspace::currentPause() const {
    if (plane == nullptr) {
        return std::nullopt;
    }
    const std::shared_ptr<ai::AgentTask> task = plane->currentTask();
    if (task == nullptr || task->finished()) {
        return std::nullopt;
    }
    return claude::pauseOf(*task);
}

// ---- per frame ---------------------------------------------------------------------------------------------------

void CreateWorkspace::update() {
    model_.plane = plane;
    model_.store = store;
    notes_.client = client;
    notes_.images = images;
    const auto now = std::chrono::system_clock::now();
    model_.update(now);
    notes_.update();
    if (model_.resets() != seenResets_) {
        seenResets_ = model_.resets();
        notes_.reset();
        selectedId_.clear();
        std::fill(draft_.begin(), draft_.end(), '\0');
        status_.clear();
        detailsOpen_ = false;
        expanded_.clear();
        stepsFilter_.clear();
        notices_.clear();
        heights_.clear();
        rowsSeen_ = 0;
        outputs_ = nlohmann::json();
        outputsKnown_ = false;
        outputsError_.clear();
        viewer_.reset();
    }
    // A capture's scripted messages: each as the person's, once nothing runs.
    if (!scriptedSends_.empty()) {
        const ComposerFacts f = model_.composerFacts(true);
        if (f.hasPlane && f.configured && f.projectOpen && !f.taskRunning && !f.showActive) {
            if (model_.submit(scriptedSends_.front(), now)) {
                scriptedSends_.pop_front();
            }
        }
    }
    if (scriptGuard_) { // a capture: the message that meets the weekly guard, once Create can send
        const ComposerFacts f = model_.composerFacts(true);
        if (f.hasPlane && f.configured && f.projectOpen && !f.taskRunning && !f.showActive) {
            const std::string text = "Add the obelisk and let the bass move the fog";
            std::fill(draft_.begin(), draft_.end(), '\0');
            text.copy(draft_.data(), std::min(text.size(), draft_.size() - 1));
            scriptGuard_ = false;
            send();
        }
    }
    nameIterationEdits();
    refreshResults(std::chrono::steady_clock::now());
    if (client != nullptr && store != nullptr) {
        reviewDriver_.tick(model_, *client, *store, now); // C1: the review set's renders, for a finished iteration
    }
    if (scriptNoteViewer_ && outputsKnown_ && !notes_.composing() && !viewer_.state().a.empty()) {
        // One scripted note per step: a note is added once its snap answers, and a new gesture would replace it.
        const std::vector<ResultCard> cards = parseOutputs(outputs_);
        const auto find = [&](const std::string& job) -> const ResultCard* {
            for (const ResultCard& c : cards) {
                if (c.job == job) {
                    return &c;
                }
            }
            return nullptr;
        };
        const ResultCard* a = find(viewer_.state().a);
        const ResultCard* bCard = find(viewer_.state().b);
        switch (scriptNoteViewerStep_++) {
        case 0:
            if (a != nullptr) {
                notes_.scriptPaneGesture(*a, 0.62, 0.45, 0.62, 0.45, "the sky is too white here");
            }
            break;
        case 1:
            if (a != nullptr) {
                notes_.scriptPaneGesture(*a, 0.15, 0.55, 0.40, 0.85, "this shape should flare on the kick");
            }
            break;
        default:
            if (bCard != nullptr) {
                notes_.scriptPaneGesture(*bCard, 0.70, 0.30, 0.70, 0.30, "warmer than the last pass");
            }
            scriptNoteViewer_ = false;
            break;
        }
    }
    if (scriptNoteResult_ && outputsKnown_ && !notes_.composing()) {
        if (const std::vector<ResultCard> cards = parseOutputs(outputs_); !cards.empty()) {
            if (!notes_.resultOpen()) {
                notes_.openResult(cards.front());
                notes_.scriptGesture(0.62, 0.45, 0.62, 0.45, "the sky is too white here", true);
            } else {
                notes_.scriptGesture(0.15, 0.55, 0.40, 0.85, "this shape should flare on the kick", true);
                scriptNoteResult_ = false;
            }
        }
    }
}

void CreateWorkspace::nameIterationEdits() {
    if (edits != nullptr) {
        workspace::nameIterationEdits(model_.log(), edits->history(), labelled_);
    }
}

const Iteration* CreateWorkspace::selected() const {
    if (!selectedId_.empty()) {
        if (const Iteration* it = model_.log().find(selectedId_)) {
            return it;
        }
    }
    return model_.log().newest();
}

void CreateWorkspace::refreshResults(std::chrono::steady_clock::time_point now) {
    if (client == nullptr || store == nullptr || !store->session.projectOpen() || outputsPending_) {
        return;
    }
    std::size_t outcomes = 0;
    for (const Iteration& it : model_.log().iterations()) {
        outcomes += it.outcome ? 1 : 0;
    }
    const std::size_t iterations = model_.log().iterations().size();
    const std::size_t unfinished = store->jobs.unfinished;
    // Asked again when another project opens, an iteration starts or ends, a job finishes, and every 15 s.
    const bool due = !outputsKnown_ || outputsGeneration_ != store->session.generation ||
                     outputsIterations_ != iterations || outputsOutcomes_ != outcomes ||
                     unfinished < outputsUnfinishedJobs_ || now - outputsAt_ > std::chrono::seconds(15);
    outputsUnfinishedJobs_ = unfinished;
    if (!due) {
        return;
    }
    outputsAt_ = now;
    outputsGeneration_ = store->session.generation;
    outputsIterations_ = iterations;
    outputsOutcomes_ = outcomes;
    if (const session::Gate g = store->availability.gate(session::tool::output_list); !g.enabled()) {
        outputsKnown_ = true;
        outputsError_ = g.reason.empty() ? std::string("Results are not in this build") : g.reason;
        return;
    }
    outputsPending_ = true;
    const std::uint64_t generation = store->session.generation;
    nlohmann::json args{{"limit", 200}};
    if (!store->session.project.folder.empty()) {
        args["under"] = store->session.project.folder;
    }
    session::CallSpec spec;
    spec.route = session::Route::Deferred; // walks the project's folders: never on the frame
    spec.onDone = [this, generation](const api::CallResult& r) {
        outputsPending_ = false;
        if (store == nullptr || store->session.generation != generation) {
            outputsKnown_ = false; // another project: ask again
            return;
        }
        outputsKnown_ = true;
        if (r.success) {
            outputs_ = r.result;
            outputsError_.clear();
        } else {
            outputsError_ = r.error ? r.error->message : std::string("output.list failed");
        }
    };
    (void)client->call(session::tool::output_list, std::move(args), std::move(spec));
}

// ---- layout ------------------------------------------------------------------------------------------------------

void CreateWorkspace::buildLayout(ImGuiID dockspace) {
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    const ImVec2 size = ImGui::GetMainViewport()->WorkSize;
    ImGui::DockBuilderSetNodeSize(dockspace, size);
    ImGuiID body = dockspace;
    ImGuiID header = 0;
    ImGuiID left = 0;
    ImGuiID right = 0;
    const float headerH = ImGui::GetFrameHeight() + ImGui::GetStyle().WindowPadding.y * 2.0f + 2.0f;
    ImGui::DockBuilderSplitNode(body, ImGuiDir_Up, std::clamp(headerH / std::max(1.0f, size.y), 0.02f, 0.2f), &header,
                                &body);
    ImGui::DockBuilderSplitNode(body, ImGuiDir_Left, 0.55f, &left, &right);
    ImGui::DockBuilderDockWindow(kHeaderWindow, header);
    ImGui::DockBuilderDockWindow(kThreadWindow, left);
    ImGui::DockBuilderDockWindow(kResultsWindow, right);
    ImGui::DockBuilderFinish(dockspace);
    headerNode_ = header;
}

void CreateWorkspace::draw(ImGuiID dockspace, bool rebuildLayout) {
    const ImGuiDockNode* node = ImGui::DockBuilderGetNode(dockspace);
    if (rebuildLayout || node == nullptr || (node->IsLeafNode() && node->Windows.Size == 0) || headerNode_ == 0 ||
        ImGui::DockBuilderGetNode(headerNode_) == nullptr) {
        buildLayout(dockspace);
    }
    // The header keeps to its content: one row, and the limit banner under it while an iteration is paused.
    const LimitBanner banner = limitBannerFor(
        currentPause(), accounts ? accounts() : std::vector<AccountChoice>{}, store != nullptr && store->show.active,
        [](double at) { return resetText(at, std::chrono::system_clock::now()); });
    const ImGuiStyle& style = ImGui::GetStyle();
    float want = ImGui::GetFrameHeight() + style.WindowPadding.y * 2.0f + 2.0f;
    if (banner.shown) {
        want += ImGui::GetTextLineHeightWithSpacing() + ImGui::GetFrameHeightWithSpacing() + 16.0f;
    }
    if (ImGuiDockNode* h = ImGui::DockBuilderGetNode(headerNode_); h != nullptr && std::abs(h->Size.y - want) > 1.0f) {
        ImGui::DockBuilderSetNodeSize(headerNode_, ImVec2(h->Size.x, want));
    }
    drawHeader(banner);
    drawThreadRegion();
    drawResults();
    notes_.drawResultWindow();
    if (detailsOpen_) {
        drawDetails(dockspace);
    }
}

// ---- the header --------------------------------------------------------------------------------------------------

void CreateWorkspace::drawHeader(const LimitBanner& banner) {
    if (!beginRegion(kHeaderWindow, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        ImGui::End();
        return;
    }
    const Palette& p = palette();
    const ImGuiStyle& style = ImGui::GetStyle();
    const ComposerFacts facts = composerFacts();
    HeaderFacts hf;
    hf.hasPlane = facts.hasPlane;
    hf.configured = facts.configured;
    hf.unconfiguredReason = plane != nullptr ? plane->unconfiguredReason() : std::string{};
    hf.projectOpen = facts.projectOpen;
    hf.newest = model_.log().newest();
    hf.pause = currentPause();
    hf.accountLabel = [this](const std::string& id) { return accountLabel(id); };
    const HeaderState h = headerFor(hf);

    const ImU32 role = colourFor(h.role);
    ImGui::AlignTextToFramePadding();
    kit::chip("create-state", h.chip, withAlpha(role, 0.18f), role);
    ImGui::SameLine();
    const shell::GateContext ctx = gates ? gates() : shell::GateContext{};
    // Right: Approve and Reject only while a decision waits; Copy chat; Details. Stop is the composer's button while
    // an iteration runs (owner, 2026-12-07: the Send button becomes Stop, as in a chat app).
    const float pad = style.FramePadding.x * 2.0f;
    float right = ImGui::CalcTextSize("Details").x + ImGui::CalcTextSize("Copy chat").x + pad * 2.0f +
                  style.ItemSpacing.x * 2.0f;
    if (h.decision) {
        right += ImGui::CalcTextSize("Approve").x + ImGui::CalcTextSize("Reject").x + pad * 2.0f +
                 style.ItemSpacing.x * 2.0f;
    }
    const float startX = ImGui::GetCursorPosX();
    const float endX = ImGui::GetWindowContentRegionMax().x - right;
    std::string line = h.activity;
    if (!h.agents.empty()) {
        line += "    \xc2\xb7    " + h.agents;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, h.role == ChipRole::Error ? p.error : p.textMuted);
    ImGui::TextUnformatted(fitLine(line, std::max(40.0f, endX - startX - 8.0f)).c_str());
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && !line.empty()) {
        ImGui::SetTooltip("%s", line.c_str());
    }
    ImGui::SameLine(std::max(ImGui::GetCursorPosX(), endX));
    if (h.decision && plane != nullptr) {
        const Iteration* it = model_.log().newest();
        const bool current = it != nullptr && it->task != nullptr && it->task == plane->currentTask();
        ImGui::SameLine();
        ImGui::BeginDisabled(!current);
        if (ImGui::Button("Approve")) {
            status_ = plane->approveCurrentTask() ? "Approved and applied" : "Could not apply the plan";
        }
        ImGui::SameLine();
        if (ImGui::Button("Reject")) {
            (void)plane->rejectCurrentTask();
            status_ = "Rejected; nothing was changed";
        }
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    if (ImGui::Button("Copy chat")) {
        ThreadInputs in;
        in.log = &model_.log();
        in.waiting = &model_.waiting();
        in.notices = &notices_;
        in.accountLabel = [this](const std::string& id) { return accountLabel(id); };
        ImGui::SetClipboardText(conversationText(buildThread(in)).c_str());
        status_ = "Copied the conversation";
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ImGui::SetTooltip("Copy the whole conversation as plain text");
    }
    ImGui::SameLine();
    {
        const bool on = detailsOpen_;
        if (on) {
            ImGui::PushStyleColor(ImGuiCol_Button, p.selected);
        }
        if (ImGui::Button("Details")) {
            if (commands != nullptr) {
                (void)commands->invoke(cmd::kToggleDetails, ctx);
            } else {
                toggleDetails();
            }
        }
        if (on) {
            ImGui::PopStyleColor();
        }
    }
    if (banner.shown) {
        drawBanner(banner);
    }
    ImGui::End();
}

void CreateWorkspace::drawBanner(const LimitBanner& b) {
    const Palette& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImDrawListSplitter split;
    split.Split(dl, 2);
    split.SetCurrentChannel(dl, 1);
    const ImVec2 top = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    ImGui::SetCursorScreenPos(ImVec2(top.x + 10.0f, top.y + 6.0f));
    ImGui::BeginGroup();
    {
        ImGui::PushStyleColor(ImGuiCol_Text, p.held);
        ImGui::TextUnformatted(kit::icon::kHeld);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        heading(b.title);
        if (!b.detail.empty()) {
            ImGui::SameLine();
            muted(fitLine(b.detail, std::max(40.0f, width - ImGui::GetCursorPosX() - 24.0f)));
        }
    }
    const auto action = [](const char* label, bool primary = false) {
        if (primary) {
            ImGui::PushStyleColor(ImGuiCol_Button, palette().accentMuted);
        }
        const bool pressed = ImGui::Button(label);
        if (primary) {
            ImGui::PopStyleColor();
        }
        ImGui::SameLine();
        return pressed;
    };
    if (b.stopOnly) {
        if (action("Stop")) {
            stopPaused(true);
        }
        ImGui::AlignTextToFramePadding();
        muted("A show is running: only Stop is offered, and it keeps what is on screen.");
    } else {
        for (const AccountChoice& a : b.switchTo) {
            ImGui::PushID(a.id.c_str());
            if (action(fmt::format("Switch to {} and resume", a.label).c_str(), true)) {
                switchAndResume(a.id);
            }
            ImGui::PopID();
        }
        if (b.signIn && action("Sign in again", true) && openSettings) {
            openSettings();
        }
        if (b.resume && action("Resume")) {
            resumePaused();
        }
        if (b.stopKeep && action("Stop and keep changes")) {
            stopPaused(true);
        }
        if (b.stopUndo && action("Stop and undo the iteration")) {
            stopPaused(false);
        }
        ImGui::AlignTextToFramePadding();
        if (b.switchTo.empty() && !b.switchReason.empty()) {
            muted(b.switchReason + ".");
        } else {
            ImGui::NewLine();
        }
    }
    ImGui::EndGroup();
    const ImVec2 bottom(top.x + width, ImGui::GetItemRectMax().y + 6.0f);
    split.SetCurrentChannel(dl, 0);
    dl->AddRectFilled(top, bottom, withAlpha(p.held, 0.12f), 4.0f);
    dl->AddRect(top, bottom, withAlpha(p.held, 0.6f), 4.0f);
    split.Merge(dl);
    ImGui::SetCursorScreenPos(ImVec2(top.x, bottom.y + 2.0f));
    ImGui::Dummy(ImVec2(width, 0.0f));
}

// ---- the thread --------------------------------------------------------------------------------------------------

void CreateWorkspace::drawThreadRegion() {
    if (!beginRegion(kThreadWindow, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        ImGui::End();
        return;
    }
    const ComposerFacts facts = composerFacts();
    const float composerH = ImGui::GetTextLineHeight() * 3.0f + ImGui::GetStyle().FramePadding.y * 2.0f +
                            ImGui::GetTextLineHeightWithSpacing() * 2.0f + ImGui::GetStyle().ItemSpacing.y * 4.0f +
                            (facts.waiting > 0 ? ImGui::GetTextLineHeightWithSpacing() : 0.0f) +
                            // ADR-2451: the weekly guard's two lines (the sentence, then its buttons) sit above the box
                            (!weeklyPrompt_.empty() && !facts.taskRunning
                                 ? ImGui::GetTextLineHeightWithSpacing() + ImGui::GetFrameHeightWithSpacing()
                                 : 0.0f);
    const float threadH = std::max(60.0f, ImGui::GetContentRegionAvail().y - composerH);
    const bool empty = model_.log().iterations().empty() && model_.waiting().empty();
    if (!facts.configured && empty) {
        if (ImGui::BeginChild("thread", ImVec2(0.0f, threadH), ImGuiChildFlags_None)) {
            drawNotConfigured(false);
        }
        ImGui::EndChild();
    } else if (empty) {
        if (ImGui::BeginChild("thread", ImVec2(0.0f, threadH), ImGuiChildFlags_None)) {
            kit::emptyState(kit::icon::kCreate, "Describe the world you want",
                            "Write to the orchestrator below and send it with Enter. It looks at the project "
                            "first, makes the change as one iteration, and answers here; its renders appear on the "
                            "right. Try one of these:");
            const float w = std::min(ImGui::GetContentRegionAvail().x - 32.0f, 440.0f);
            for (std::string_view e : kExamples) {
                ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetWindowWidth() - w) * 0.5f));
                ImGui::PushID(e.data());
                if (ImGui::Button(fitLine(e, w - 16.0f).c_str(), ImVec2(w, 0.0f))) {
                    std::fill(draft_.begin(), draft_.end(), '\0');
                    std::memcpy(draft_.data(), e.data(), std::min(e.size(), draft_.size() - 1));
                    focusComposer_ = true;
                }
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
    } else {
        drawThread(threadH);
    }
    drawComposer();
    ImGui::End();
}

void CreateWorkspace::drawThread(float height) {
    ThreadInputs in;
    in.log = &model_.log();
    in.waiting = &model_.waiting();
    in.notices = &notices_;
    in.accountLabel = [this](const std::string& id) { return accountLabel(id); };
    const std::vector<ThreadRow> rows = buildThread(in);

    if (!ImGui::BeginChild("thread", ImVec2(0.0f, height), ImGuiChildFlags_None)) {
        ImGui::EndChild();
        return;
    }
    const float width = ImGui::GetContentRegionAvail().x;
    const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4.0f;
    // Heights: the measured one at this width, else an estimate from the text (replaced once the row is drawn).
    std::vector<float> h(rows.size());
    const float line = ImGui::GetTextLineHeightWithSpacing();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        Height& e = heights_[rows[i].key];
        if (e.height <= 0.0f || (!e.measured && e.width != width)) { // a measured row keeps its height across a width change (rowLayoutHeight)
            const float textW = std::max(40.0f, width - kAvatar - 40.0f);
            const float text = ImGui::CalcTextSize(rows[i].text.c_str(), nullptr, false, textW).y;
            float est = 0.0f;
            switch (rows[i].kind) {
            case ThreadRowKind::Section: est = line; break;
            case ThreadRowKind::Status: est = text; break;
            case ThreadRowKind::Activity:
            case ThreadRowKind::Working: est = line; break;
            case ThreadRowKind::Error: est = text + line * 2.0f + 12.0f; break;
            case ThreadRowKind::Decision: est = text; break;
            case ThreadRowKind::Held: est = text + line * 5.0f + 40.0f; break;
            case ThreadRowKind::Delegation: est = line * 2.0f + 20.0f; break;
            default: est = text + line + 16.0f; break;
            }
            e = Height{width, est, false};
        }
        h[i] = e.height;
    }
    const float base = ImGui::GetCursorPosY();
    const RowWindow win = visibleRows(h, kRowSpacing, ImGui::GetScrollY() - base, ImGui::GetWindowHeight());
    float y = base + win.top;
    for (std::size_t i = win.first; i < win.last; ++i) {
        ImGui::SetCursorPosY(y);
        ImGui::PushID(rows[i].key.c_str());
        drawRow(rows[i], width);
        ImGui::PopID();
        const float measured = std::max(1.0f, ImGui::GetCursorPosY() - y - ImGui::GetStyle().ItemSpacing.y);
        heights_[rows[i].key] = Height{width, measured, true};
        y += h[i] + kRowSpacing; // this frame's layout keeps the heights it started with
    }
    ImGui::SetCursorPosY(base + win.total);
    ImGui::Dummy(ImVec2(width, 4.0f));
    if (rows.size() != rowsSeen_) {
        if (atBottom || rowsSeen_ == 0) {
            ImGui::SetScrollHereY(1.0f);
        }
        rowsSeen_ = rows.size();
    }
    ImGui::EndChild();
}

void CreateWorkspace::drawRow(const ThreadRow& row, float width) {
    const Palette& p = palette();
    const auto now = std::chrono::system_clock::now();
    switch (row.kind) {
    case ThreadRowKind::Section: {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##section", ImVec2(width, ImGui::GetTextLineHeight()))) {
            selectedId_ = row.iteration;
            detailsOpen_ = true;
        }
        const bool hovered = ImGui::IsItemHovered();
        ImGui::SetCursorScreenPos(at);
        groupLabel(fmt::format("Iteration {}", row.n));
        ImGui::SameLine();
        const Iteration* it = model_.log().find(row.iteration);
        const IterationStatus s = it != nullptr ? statusOf(*it) : IterationStatus::NoOutcome;
        ImGui::PushStyleColor(ImGuiCol_Text, colourFor(s));
        ImGui::TextUnformatted(glyphFor(s));
        ImGui::PopStyleColor();
        ImGui::SameLine();
        muted(row.title);
        ImGui::SameLine();
        const float x = ImGui::GetCursorScreenPos().x + 4.0f;
        const float midY = at.y + ImGui::GetTextLineHeight() * 0.5f;
        if (x < at.x + width) {
            ImGui::GetWindowDrawList()->AddLine(ImVec2(x, midY), ImVec2(at.x + width, midY),
                                                hovered ? p.borderStrong : p.border);
        }
        ImGui::NewLine();
        if (hovered) {
            ImGui::SetTooltip("Iteration %d: show its steps and what it changed", row.n);
        }
        break;
    }
    case ThreadRowKind::Person:
    case ThreadRowKind::Orchestrator:
    case ThreadRowKind::Waiting: {
        const bool you = row.kind != ThreadRowKind::Orchestrator;
        const ImU32 accent = row.kind == ThreadRowKind::Waiting ? p.waiting : you ? p.accent : p.agent;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        // The avatar: the role's colour and its initial.
        const ImVec2 centre(at.x + kAvatar * 0.5f, at.y + kAvatar * 0.5f + 4.0f);
        dl->AddCircleFilled(centre, kAvatar * 0.5f, withAlpha(accent, 0.85f));
        {
            kit::StrongScope strong;
            const char* initial = you ? "Y" : "O";
            const ImVec2 sz = ImGui::CalcTextSize(initial);
            dl->AddText(ImVec2(centre.x - sz.x * 0.5f, centre.y - sz.y * 0.5f), p.ground, initial);
        }
        const float x0 = at.x + kAvatar + 10.0f;
        const float cardW = std::max(60.0f, width - kAvatar - 10.0f);
        ImDrawListSplitter split;
        split.Split(dl, 2);
        split.SetCurrentChannel(dl, 1);
        ImGui::SetCursorScreenPos(ImVec2(x0 + 10.0f, at.y + 6.0f));
        ImGui::BeginGroup();
        {
            kit::StrongScope strong;
            ImGui::PushStyleColor(ImGuiCol_Text, accent);
            ImGui::TextUnformatted(you ? "You" : "Orchestrator");
            ImGui::PopStyleColor();
        }
        ImGui::SameLine();
        if (row.kind == ThreadRowKind::Waiting) {
            muted("waiting for the orchestrator's next turn");
        } else {
            kit::monoText(relativeTime(row.at, now), p.textMuted);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && !row.at.empty()) {
                ImGui::SetTooltip("%s", row.at.c_str());
            }
        }
        const float textW = cardW - 20.0f;
        if (row.kind == ThreadRowKind::Orchestrator) {
            richText(row.key, row.text, textW, rowText(row));
        } else {
            selectableText(row.key, row.text, textW, row.kind == ThreadRowKind::Waiting ? p.textMuted : p.text);
        }
        // The feedback sub-row: the notes sent with this message (C1). Nothing when there are none.
        if (row.kind == ThreadRowKind::Person && row.feedback > 0) {
            muted(fmt::format("Feedback on {} result{}", row.feedback, row.feedback == 1 ? "" : "s"));
        }
        ImGui::EndGroup();
        const float bottomY = ImGui::GetItemRectMax().y + 6.0f;
        split.SetCurrentChannel(dl, 0);
        dl->AddRectFilled(ImVec2(x0, at.y), ImVec2(x0 + cardW, bottomY), p.lane, 4.0f);
        dl->AddRectFilled(ImVec2(x0, at.y), ImVec2(x0 + 3.0f, bottomY), withAlpha(accent, 0.9f), 2.0f,
                          ImDrawFlags_RoundCornersLeft);
        split.Merge(dl);
        ImGui::SetCursorScreenPos(ImVec2(at.x, bottomY));
        ImGui::Dummy(ImVec2(width, 0.0f));
        break;
    }
    case ThreadRowKind::Error: {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImDrawListSplitter split;
        split.Split(dl, 2);
        split.SetCurrentChannel(dl, 1);
        ImGui::SetCursorScreenPos(ImVec2(at.x + 10.0f, at.y + 6.0f));
        ImGui::BeginGroup();
        {
            ImGui::PushStyleColor(ImGuiCol_Text, p.error);
            ImGui::TextUnformatted(kit::icon::kError);
            ImGui::PopStyleColor();
            ImGui::SameLine();
            const float full = std::max(40.0f, width - 20.0f);
            const float bodyW = std::max(40.0f, full - ImGui::CalcTextSize(kit::icon::kError).x - ImGui::GetStyle().ItemSpacing.x);
            const std::string whole = rowText(row);
            selectableText(row.key + "/m", row.text, bodyW, p.text, &whole);
            if (!row.recovery.empty()) {
                selectableText(row.key + "/r", row.recovery, full, p.textMuted, &whole);
            }
            if (!row.title.empty()) {
                kit::MonoScope mono;
                selectableText(row.key + "/c", row.title, full, p.textDisabled, &whole);
            }
        }
        ImGui::EndGroup();
        const float bottomY = ImGui::GetItemRectMax().y + 6.0f;
        split.SetCurrentChannel(dl, 0);
        dl->AddRectFilled(at, ImVec2(at.x + width, bottomY), withAlpha(p.error, 0.10f), 4.0f);
        dl->AddRect(at, ImVec2(at.x + width, bottomY), withAlpha(p.error, 0.55f), 4.0f);
        split.Merge(dl);
        ImGui::SetCursorScreenPos(ImVec2(at.x, bottomY));
        ImGui::Dummy(ImVec2(width, 0.0f));
        break;
    }
    case ThreadRowKind::Decision: {
        // A closed decision: one muted line with a glyph, in the reading column.
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + kAvatar + 10.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, p.waiting);
        ImGui::TextUnformatted(kit::icon::kCheck);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        selectableText(row.key, row.text, std::max(60.0f, width - kAvatar - 40.0f), p.textMuted);
        break;
    }
    case ThreadRowKind::Held: {
        drawHeldCard(row, width);
        break;
    }
    case ThreadRowKind::Delegation: {
        drawDelegationRow(row, width);
        break;
    }
    case ThreadRowKind::Activity: {
        // One tool call: a status glyph, what it did, what it touched. Compact, indented under the orchestrator.
        const ImU32 colour = row.failed ? p.error : row.running ? p.agent : row.undone ? p.textMuted : p.success;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + kAvatar + 10.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::TextUnformatted(row.failed ? kit::icon::kFailed : row.running ? kit::icon::kBusy : kit::icon::kCheck);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, row.undone ? p.textMuted : p.text);
        ImGui::TextUnformatted(row.title.c_str());
        ImGui::PopStyleColor();
        if (!row.text.empty()) {
            ImGui::SameLine();
            kit::monoText(fitLine(row.text, std::max(40.0f, width - kAvatar - 40.0f - ImGui::CalcTextSize(row.title.c_str()).x)),
                          p.textMuted);
        }
        if (row.undone) {
            ImGui::SameLine();
            muted("rolled back");
        }
        break;
    }
    case ThreadRowKind::Working: {
        // The orchestrator is working: a pulsing dot and its current step. Stop is in the header, enabled throughout.
        const float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.0f);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + kAvatar + 10.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, withAlpha(p.agent, pulse));
        ImGui::TextUnformatted(kit::icon::kDot);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        muted(fitLine(row.text, std::max(40.0f, width - kAvatar - 40.0f)));
        break;
    }
    case ThreadRowKind::Status: {
        const float w = ImGui::CalcTextSize(row.text.c_str()).x;
        if (w <= width - 8.0f) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (width - w - 8.0f) * 0.5f);
            selectableText(row.key, row.text, w + 8.0f, p.textMuted);
        } else {
            selectableText(row.key, row.text, width, p.textMuted);
        }
        break;
    }
    }
}

// ADR-2420 (C2 plan 5.1): one delegation, a folded row that shows live. The chip is a word (ART, ENGINE), never colour
// alone. A click on the head opens it: the agent's steps, the files it made and its own closing words. Every word is the
// row's (create_thread_logic copied it from the control plane or the journal).
void CreateWorkspace::drawDelegationRow(const ThreadRow& row, float width) {
    const Palette& p = palette();
    const DelegationCard& d = row.delegation;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float x0 = at.x + kAvatar + 10.0f;
    const float cardW = std::max(80.0f, width - kAvatar - 10.0f);
    const float x1 = x0 + cardW;
    const float pad = 12.0f;
    const float lineH = ImGui::GetTextLineHeightWithSpacing();
    const ImU32 accent = agentColour(d.agent);
    if (expandAll_) {
        expanded_.insert(row.key);
    }
    const bool open = expanded_.contains(row.key);
    const ImU32 stateColour = d.state == "working"                         ? p.agent
                              : d.state == "held"                          ? p.held
                              : d.state == "done"                          ? p.success
                              : d.state == "failed"                        ? p.error
                                                                           : p.textMuted;
    ImDrawListSplitter split;
    split.Split(dl, 2);
    split.SetCurrentChannel(dl, 1);

    // The head: a chevron, the chip, what was asked, and where it stands. A click opens or folds it.
    ImGui::SetCursorScreenPos(ImVec2(x0, at.y));
    if (ImGui::InvisibleButton("##toggle", ImVec2(cardW, lineH + 8.0f))) {
        if (open) {
            expanded_.erase(row.key);
            expandAll_ = false;
        } else {
            expanded_.insert(row.key);
        }
    }
    const bool hovered = ImGui::IsItemHovered();
    const float headY = at.y + 6.0f;
    {
        const float cx = x0 + pad + 4.0f;
        const float cy = headY + ImGui::GetTextLineHeight() * 0.5f;
        if (open) {
            dl->AddTriangleFilled(ImVec2(cx - 4.0f, cy - 2.0f), ImVec2(cx + 4.0f, cy - 2.0f), ImVec2(cx, cy + 3.0f), p.textMuted);
        } else {
            dl->AddTriangleFilled(ImVec2(cx - 2.0f, cy - 4.0f), ImVec2(cx - 2.0f, cy + 4.0f), ImVec2(cx + 3.0f, cy), p.textMuted);
        }
    }
    float x = x0 + pad + 14.0f;
    {
        kit::StrongScope strong;
        const ImVec2 sz = ImGui::CalcTextSize(d.chip.c_str());
        dl->AddRectFilled(ImVec2(x, headY - 1.0f), ImVec2(x + sz.x + 12.0f, headY + sz.y + 1.0f), withAlpha(accent, 0.20f), 3.0f);
        dl->AddText(ImVec2(x + 6.0f, headY), accent, d.chip.c_str());
        x += sz.x + 12.0f + 8.0f;
    }
    const float headlineW = ImGui::CalcTextSize(d.headline.c_str()).x;
    const float rightX = x1 - pad - headlineW;
    {
        // The state's dot, then the words, right-aligned.
        const float pulse = d.state == "working" ? 0.55f + 0.45f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.0f) : 1.0f;
        dl->AddText(ImVec2(rightX, headY), withAlpha(stateColour, pulse), d.headline.c_str());
    }
    {
        kit::StrongScope strong;
        const std::string what = fitLine(d.description, std::max(40.0f, rightX - x - 16.0f));
        dl->AddText(ImVec2(x, headY), p.text, what.c_str());
    }
    float y = headY + lineH;
    dl->AddText(ImVec2(x0 + pad + 14.0f, y), p.textMuted, d.stats.c_str());
    // Details: this agent's steps.
    ImGui::SetCursorScreenPos(ImVec2(x1 - pad - ImGui::CalcTextSize("Details").x - ImGui::GetStyle().FramePadding.x * 2.0f, y - 2.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 1.0f));
    if (ImGui::SmallButton("Details")) {
        selectedId_ = row.iteration;
        stepsFilter_ = d.agent;
        detailsOpen_ = true;
    }
    ImGui::PopStyleVar();
    y += lineH;
    if (open) {
        const float indent = x0 + pad + 14.0f;
        const float textW = std::max(60.0f, x1 - pad - indent);
        if (d.earlier > 0) {
            dl->AddText(ImVec2(indent, y), p.textMuted,
                        fmt::format("{} earlier step{}: Details > Steps", d.earlier, d.earlier == 1 ? "" : "s").c_str());
            y += lineH;
        }
        for (const DelegationStep& s : d.steps) {
            const ImU32 colour = s.failed ? p.error : s.running ? p.agent : s.undone ? p.textMuted : p.success;
            dl->AddText(ImVec2(indent, y), colour, s.failed ? kit::icon::kFailed : s.running ? kit::icon::kBusy : kit::icon::kCheck);
            const float tx = indent + 22.0f;
            dl->AddText(ImVec2(tx, y), s.undone ? p.textMuted : p.text, s.title.c_str());
            if (!s.target.empty()) {
                kit::MonoScope mono;
                const float titleW = ImGui::CalcTextSize(s.title.c_str()).x;
                dl->AddText(ImVec2(tx + titleW + 10.0f, y), p.textMuted,
                            fitLine(s.target, std::max(40.0f, x1 - pad - tx - titleW - 10.0f)).c_str());
            }
            y += lineH;
        }
        for (const std::string& f : d.produced) {
            kit::MonoScope mono;
            dl->AddText(ImVec2(indent, y), p.success, "+");
            dl->AddText(ImVec2(indent + 22.0f, y), p.text, fitLine(f, std::max(40.0f, textW - 22.0f)).c_str());
            y += lineH;
        }
        if (!d.closing.empty()) {
            ImGui::SetCursorScreenPos(ImVec2(indent, y + 2.0f));
            ImGui::BeginGroup();
            {
                kit::StrongScope strong;
                ImGui::PushStyleColor(ImGuiCol_Text, accent);
                ImGui::TextUnformatted(fmt::format("{} agent", agentLabel(d.agent)).c_str());
                ImGui::PopStyleColor();
            }
            selectableText(row.key + "/c", d.closing, textW, p.text);
            ImGui::EndGroup();
            y = ImGui::GetItemRectMax().y;
        } else if (d.steps.empty() && d.produced.empty() && d.earlier == 0) {
            dl->AddText(ImVec2(indent, y), p.textMuted, "No steps are kept for an earlier run; the summary above is what it recorded.");
            y += lineH;
        }
    }
    const float bottomY = y + 4.0f;
    split.SetCurrentChannel(dl, 0);
    dl->AddRectFilled(ImVec2(x0, at.y), ImVec2(x1, bottomY), hovered ? p.raised : p.lane, 4.0f);
    dl->AddRectFilled(ImVec2(x0, at.y), ImVec2(x0 + 3.0f, bottomY), withAlpha(accent, 0.9f), 2.0f, ImDrawFlags_RoundCornersLeft);
    split.Merge(dl);
    ImGui::SetCursorScreenPos(ImVec2(at.x, bottomY));
    ImGui::Dummy(ImVec2(width, 0.0f));
}

// U-4 (ADR-2391): the card of a Held task, in the thread. The words and options are the engine's (create_decision_logic);
// the buttons are the control plane's: answerDecision, resumeCurrentTask, stopCurrentTask. A decision has no timeout, so
// the card shows none; the default (cancel or no) is the first button, and a destructive option is drawn as such.
void CreateWorkspace::drawHeldCard(const ThreadRow& row, float width) {
    const Palette& p = palette();
    const HeldCard& c = row.card;
    const ImU32 accent = c.kind == HeldKind::Show ? p.held : p.waiting;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawListSplitter split;
    split.Split(dl, 2);
    split.SetCurrentChannel(dl, 1);
    ImGui::SetCursorScreenPos(ImVec2(at.x + 10.0f, at.y + 8.0f));
    ImGui::BeginGroup();
    const float full = std::max(60.0f, width - 20.0f);
    {
        ImGui::PushStyleColor(ImGuiCol_Text, accent);
        ImGui::TextUnformatted(kit::icon::kHeld);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        heading(c.title);
    }
    selectableText(row.key + "/p", c.prompt, full, p.text);
    if (!c.detail.empty()) {
        selectableText(row.key + "/d", c.detail, full, p.textMuted);
    }
    if (!c.note.empty()) {
        selectableText(row.key + "/n", c.note, full, p.warning);
    }
    ImGui::Spacing();
    // A button in the card's colours: destructive reads as destructive; the default is outlined as the safe choice.
    const auto button = [&](const std::string& label, bool destructive, bool safe) {
        if (destructive) {
            ImGui::PushStyleColor(ImGuiCol_Button, withAlpha(p.error, 0.35f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, withAlpha(p.error, 0.55f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, withAlpha(p.error, 0.75f));
        } else if (safe) {
            ImGui::PushStyleColor(ImGuiCol_Button, p.accentMuted);
        }
        const bool pressed = ImGui::Button(label.c_str());
        if (destructive) {
            ImGui::PopStyleColor(3);
        } else if (safe) {
            ImGui::PopStyleColor();
        }
        ImGui::SameLine();
        return pressed;
    };
    const std::string decisionId = c.decisionId;
    if (c.hasDecision()) {
        // The engine's order, with the default first so it is the one a quick Enter lands on.
        std::vector<const HeldOption*> order;
        for (const HeldOption& o : c.options) {
            if (o.isDefault) {
                order.push_back(&o);
            }
        }
        for (const HeldOption& o : c.options) {
            if (!o.isDefault) {
                order.push_back(&o);
            }
        }
        for (const HeldOption* o : order) {
            ImGui::PushID(o->id.c_str());
            // Red only where the answer throws the person's own work away (Discard); the action they asked for is primary.
            if (button(o->label, o->dataLoss, !o->dataLoss)) {
                answerDecision(decisionId, o->id);
            }
            ImGui::PopID();
        }
    } else if (c.canResume) {
        if (button(c.resumeLabel, false, true)) {
            resumeHeld();
        }
    }
    ImGui::NewLine();
    // Stop is always there, on a quieter line of its own: keep what it did, or undo it.
    ImGui::PushID("stop");
    ImGui::AlignTextToFramePadding();
    muted("Or stop:");
    ImGui::SameLine();
    if (ImGui::SmallButton(c.stopKeepLabel.c_str())) {
        stopHeld(true);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(c.stopUndoLabel.c_str())) {
        stopHeld(false);
    }
    ImGui::PopID();
    ImGui::EndGroup();
    const float bottomY = ImGui::GetItemRectMax().y + 6.0f;
    split.SetCurrentChannel(dl, 0);
    dl->AddRectFilled(at, ImVec2(at.x + width, bottomY), withAlpha(accent, 0.12f), 4.0f);
    dl->AddRect(at, ImVec2(at.x + width, bottomY), withAlpha(accent, 0.6f), 4.0f);
    split.Merge(dl);
    ImGui::SetCursorScreenPos(ImVec2(at.x, bottomY));
    ImGui::Dummy(ImVec2(width, 0.0f));
}

// ---- the composer ------------------------------------------------------------------------------------------------

void CreateWorkspace::drawNotConfigured(bool compact) {
    const std::string reason = plane == nullptr ? std::string("This build has no assistant.")
                                                : plane->unconfiguredReason();
    if (compact) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
        ImGui::TextUnformatted(kit::icon::kAgent);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextUnformatted("Sign in to a Claude account to send messages.");
        if (plane != nullptr) {
            ImGui::SameLine();
            if (ImGui::Button("Open Settings") && openSettings) {
                openSettings();
            }
        }
        if (!reason.empty()) {
            muted(reason, true);
        }
        return;
    }
    kit::emptyState(kit::icon::kAgent, "Sign in to Claude",
                    "Create sends your messages to an orchestrator that changes the project for you, one iteration "
                    "at a time. It runs Claude Code on your own Claude account: sign in under Settings > Claude; "
                    "nothing is sent until you do. You can still edit by hand in Edit and Advanced.");
    const float w = 200.0f;
    ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetWindowWidth() - w) * 0.5f));
    if (plane != nullptr) {
        if (ImGui::Button("Open Settings", ImVec2(w, 0.0f)) && openSettings) {
            openSettings();
        }
    }
    if (!reason.empty()) {
        const float rw = std::min(ImGui::CalcTextSize(reason.c_str()).x, ImGui::GetContentRegionAvail().x);
        ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetWindowWidth() - rw) * 0.5f));
        muted(reason, true);
    }
}

void CreateWorkspace::drawComposer() {
    const ComposerFacts facts = composerFacts();
    const Palette& p = palette();
    const ImGuiStyle& style = ImGui::GetStyle();
    ImGui::Separator();
    if (!facts.configured) {
        drawNotConfigured(true);
        return;
    }
    if (facts.waiting > 0) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.waiting);
        ImGui::TextUnformatted(fmt::format("{} message{} waiting for the orchestrator", facts.waiting,
                                           facts.waiting == 1 ? "" : "s")
                                   .c_str());
        ImGui::PopStyleColor();
    }
    if (facts.taskRunning) {
        weeklyPrompt_.clear(); // an iteration is running: whatever was held back no longer matters
    }
    if (!weeklyPrompt_.empty()) {
        drawWeeklyGuard();
    }
    const shell::GateContext ctx = gates ? gates() : shell::GateContext{};
    const float sendW = std::max(ImGui::CalcTextSize("Send").x, ImGui::CalcTextSize("Stop").x) + style.FramePadding.x * 2.0f;
    const float h = ImGui::GetTextLineHeight() * 3.0f + style.FramePadding.y * 2.0f;
    // Attach (notes and results) arrives with notes (C1).
    ImGui::BeginGroup();
    ImGui::Dummy(ImVec2(0.0f, h - ImGui::GetFrameHeight() - style.ItemSpacing.y));
    (void)kit::gatedButton("Attach", session::Gate{session::GateState::Disabled, "Notes arrive in a later update", {}});
    ImGui::EndGroup();
    ImGui::SameLine();
    if (focusComposer_) {
        ImGui::SetKeyboardFocusHere();
        focusComposer_ = false;
    }
    // The draft stays editable while an iteration runs (Send then keeps it for the next turn) and during a show.
    const float boxW = std::max(100.0f, ImGui::GetContentRegionAvail().x - sendW - style.ItemSpacing.x);
    // Enter sends; Shift+Enter (and Ctrl+Enter) insert a new line. Enter validates the field, which then drops its
    // focus, so it is given back to keep typing.
    const bool entered = ImGui::InputTextMultiline(
        "##message", draft_.data(), draft_.size(), ImVec2(boxW, h),
        ImGuiInputTextFlags_AllowTabInput | ImGuiInputTextFlags_EnterReturnsTrue |
            ImGuiInputTextFlags_CtrlEnterForNewLine | ImGuiInputTextFlags_WordWrap);
    const bool typing = ImGui::IsItemActive();
    if (entered && commands != nullptr) {
        (void)commands->invoke(cmd::kSend, ctx);
        focusComposer_ = true;
    }
    if (draft_[0] == '\0' && !typing) {
        const ImVec2 min = ImGui::GetItemRectMin();
        ImGui::GetWindowDrawList()->AddText(ImVec2(min.x + style.FramePadding.x, min.y + style.FramePadding.y),
                                            p.textDisabled, "Message the orchestrator. Enter sends, Shift+Enter adds a line.");
    }
    // Cmd+Enter, resolved through the registry with the text field's focus, so it is the command the palette lists.
    if (typing && commands != nullptr &&
        (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) &&
        (ImGui::GetIO().KeySuper || ImGui::GetIO().KeyCtrl)) {
        shell::FocusState focus;
        focus.textEditing = true;
        shell::KeyChord chord;
        chord.mods = shell::kModCmd;
        chord.key = "Return";
        if (const shell::Command* c = commands->resolve(chord, focus); c != nullptr) {
            (void)commands->invoke(c->id, ctx);
        }
    }
    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::Dummy(ImVec2(0.0f, h - ImGui::GetFrameHeight() - style.ItemSpacing.y));
    if (commands != nullptr) {
        // While an iteration can be stopped and the box is empty, the button is Stop (a chat app's send/stop button).
        // Typing turns it back into Send, which queues the message for the next turn; Enter always sends.
        const shell::Command* stopCmd = commands->find(cmd::kStop);
        const bool showStop = draft_[0] == '\0' && stopCmd != nullptr && commands->gateOf(*stopCmd, ctx).enabled();
        if (showStop) {
            ImGui::PushStyleColor(ImGuiCol_Button, p.accentMuted);
            if (kit::gatedButton("Stop", commands->gateOf(*stopCmd, ctx), ImVec2(sendW, 0.0f))) {
                (void)commands->invoke(cmd::kStop, ctx);
            }
            ImGui::PopStyleColor();
        } else if (const shell::Command* c = commands->find(cmd::kSend)) {
            ImGui::PushStyleColor(ImGuiCol_Button, p.accentMuted);
            if (kit::gatedButton("Send", commands->gateOf(*c, ctx), ImVec2(sendW, 0.0f))) {
                (void)commands->invoke(cmd::kSend, ctx);
            }
            ImGui::PopStyleColor();
        }
    }
    ImGui::EndGroup();
    if (!status_.empty()) {
        muted(status_);
    } else if (facts.taskRunning && currentPause()) {
        muted("The iteration is paused. What you send now waits until it resumes or stops.");
    } else if (facts.taskRunning) {
        muted("The orchestrator is working. What you send now waits for its next turn.");
    } else if (const std::string note = journalNote(model_.journalFacts()); !note.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
        ImGui::TextUnformatted(note.c_str());
        ImGui::PopStyleColor();
    } else if (const ai::ClaudeSetup setup = plane->claude(); !setup.account.empty()) {
        const std::string label = accountLabel(setup.account);
        muted(fmt::format("Runs Claude Code on {}{}{}", label.empty() ? setup.account : label,
                          setup.model.empty() ? "" : " \xc2\xb7 ", setup.model));
    }
}

// ---- the results -------------------------------------------------------------------------------------------------

void CreateWorkspace::drawResults() {
    if (!beginRegion(kResultsWindow)) {
        ImGui::End();
        return;
    }
    ImGui::AlignTextToFramePadding();
    heading("Results");
    if (store != nullptr && store->session.projectOpen()) {
        // C1: the review set. Every finished iteration renders its moments; this is the project's switch for it.
        ImGui::SameLine();
        bool on = model_.review().enabled();
        if (ImGui::Checkbox("Review frames", &on)) {
            model_.append(model_.review().setEnabled(on, app::journalTime(std::chrono::system_clock::now())));
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Render a few fixed moments after each iteration, so iterations compare like for like.");
        }
        const Iteration* newest = model_.log().newest();
        if (newest != nullptr && newest->outcome && newest->outcome->state == "completed" &&
            model_.review().reviewOf(newest->id) == nullptr && !model_.review().busy()) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Render now")) {
                model_.review().requestRender(newest->id);
            }
        }
    }
    {
        const float comboW = 150.0f;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f, ImGui::GetWindowContentRegionMax().x - comboW));
        ImGui::SetNextItemWidth(comboW);
        if (ImGui::BeginCombo("##filter", filterLabel(filter_))) {
            for (ResultFilter f : {ResultFilter::Everything, ResultFilter::Stills, ResultFilter::Clips,
                                   ResultFilter::ThisIteration}) {
                if (ImGui::Selectable(filterLabel(f), f == filter_)) {
                    filter_ = f;
                }
            }
            ImGui::EndCombo();
        }
    }
    ImGui::Separator();
    notes_.drawSection(std::max(140.0f, ImGui::GetContentRegionAvail().y * 0.45f));
    if (store == nullptr || !store->session.projectOpen()) {
        kit::emptyState(kit::icon::kRender, "No project", "Open a project to see its results.");
        ImGui::End();
        return;
    }
    if (client == nullptr) {
        kit::emptyState(kit::icon::kRender, "Results are not in this session", "This session has no engine to ask.");
        ImGui::End();
        return;
    }
    if (!outputsKnown_) {
        muted(outputsPending_ ? "Looking for this project's results..." : "");
        ImGui::End();
        return;
    }
    if (!outputsError_.empty() && outputs_.is_null()) {
        kit::errorBlock("output.list", outputsError_, "The results are listed again when an iteration finishes.");
        ImGui::End();
        return;
    }
    const std::vector<ResultGroup> everything = resultGroups(ResultFilter::Everything);
    if (everything.empty()) {
        kit::emptyState(kit::icon::kRender, "No results yet",
                        "The renders the orchestrator makes in each iteration appear here, newest first. Renders made "
                        "by hand show under Other results.");
        ImGui::End();
        return;
    }
    const std::vector<ResultGroup> groups = filter_ == ResultFilter::Everything ? everything : resultGroups(filter_);
    // C1: the result viewer over the rail (single, A|B wipe, side by side, flip), once there is a still to show.
    viewer_.images = viewerImages;
    if (!pickable(everything).empty()) {
        const float avail = ImGui::GetContentRegionAvail().y;
        const float viewerH = std::clamp(avail * 0.62f, std::min(avail, 220.0f), std::max(220.0f, avail - 150.0f));
        std::string note;
        if (const Iteration* newest = model_.log().newest()) {
            note = model_.review().whyNoReview(newest->id, ReviewDriver::factsOf(*store), model_.log());
        }
        viewer_.draw(everything, ImVec2(0.0f, viewerH), note);
        notes_.drawViewerCompose();
        if (captureMode_ && viewer_.state().mode != *captureMode_ && !viewer_.state().b.empty()) {
            setMode(viewer_.state(), *captureMode_);
            captureMode_.reset();
        }
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
    }
    if (groups.empty()) {
        muted("Nothing matches this filter.");
        ImGui::End();
        return;
    }
    if (ImGui::BeginChild("cards", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None)) {
        const float avail = ImGui::GetContentRegionAvail().x;
        const float gap = 10.0f;
        const float minW = 170.0f;
        const int columns = std::max(1, static_cast<int>((avail + gap) / (minW + gap)));
        const float cardW = std::floor((avail - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns));
        for (const ResultGroup& g : groups) {
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            groupLabel(g.title);
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
            for (std::size_t i = 0; i < g.cards.size(); ++i) {
                if (i % static_cast<std::size_t>(columns) != 0) {
                    ImGui::SameLine(0.0f, gap);
                }
                ImGui::PushID(g.cards[i].job.c_str());
                drawCard(g.cards[i], cardW);
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
    ImGui::End();
}

std::vector<ResultGroup> CreateWorkspace::resultGroups(ResultFilter filter) const {
    std::map<std::string, std::string> sources;
    for (const session::JobEntry& j : store->jobs.jobs) {
        sources[j.job.id] = j.source;
    }
    // ADR-2420: the agents' own previews, in the project's `art/preview` folder, join their iteration's group.
    std::filesystem::path folder = model_.journalFile();
    for (int up = 0; up < 3 && !folder.empty(); ++up) {
        folder = folder.parent_path();
    }
    std::error_code ec;
    return groupResults(parseOutputs(outputs_), iterationWindows(model_.log()), filter, sources,
                        model_.review().attachments(),
                        agentPreviewCards(model_.log(), folder, [&ec](const std::filesystem::path& f) {
                            return std::filesystem::is_regular_file(f, ec);
                        }));
}

void CreateWorkspace::drawCard(const ResultCard& card, float width) {
    const Palette& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float thumbH = std::floor(width * 9.0f / 16.0f);
    const float lineH = ImGui::GetTextLineHeightWithSpacing();
    const float cardH = thumbH + lineH * 2.0f + 10.0f;
    ImGui::InvisibleButton("##card", ImVec2(width, cardH));
    const bool hovered = ImGui::IsItemHovered();
    // C1: a click shows the result in the viewer as A; Shift-click or the menu compares against it as B.
    const bool isA = card.job == viewer_.state().a;
    const bool isB = !viewer_.state().b.empty() && card.job == viewer_.state().b;
    if (card.kind == ResultKind::Still && !card.image.empty() && card.present) {
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
            (ImGui::GetIO().KeyShift ? pickB : pickA)(viewer_.state(), card.job);
        }
        if (ImGui::BeginPopupContextItem("##cardmenu")) {
            if (ImGui::MenuItem("Show as A")) {
                pickA(viewer_.state(), card.job);
            }
            if (ImGui::MenuItem("Compare against this (B)")) {
                pickB(viewer_.state(), card.job);
            }
            ImGui::EndPopup();
        }
    }
    dl->AddRectFilled(at, ImVec2(at.x + width, at.y + cardH), p.raised, 4.0f);
    dl->AddRect(at, ImVec2(at.x + width, at.y + cardH),
                isA ? p.accent : isB ? p.agent : hovered ? p.borderStrong : p.border, 4.0f, 0,
                isA || isB ? 2.0f : 1.0f);
    // The thumbnail: the output's own PNG, downscaled, letterboxed; its kind's icon until it is ready.
    const ImVec2 t0(at.x + 1.0f, at.y + 1.0f);
    const ImVec2 t1(at.x + width - 1.0f, at.y + thumbH);
    dl->AddRectFilled(t0, t1, p.ground, 4.0f, ImDrawFlags_RoundCornersTop);
    bool drawn = false;
    std::string why;
    if (images != nullptr && !card.image.empty() && card.present) {
        const kit::ImageCache::Image img = images->get(card.image, card.imageHash);
        if (img.ready()) {
            const float boxW = t1.x - t0.x;
            const float boxH = t1.y - t0.y;
            const float aspect = static_cast<float>(img.width) / static_cast<float>(img.height);
            float w = boxW;
            float h = w / aspect;
            if (h > boxH) {
                h = boxH;
                w = h * aspect;
            }
            const ImVec2 i0(t0.x + (boxW - w) * 0.5f, t0.y + (boxH - h) * 0.5f);
            dl->AddImage(static_cast<ImTextureID>(img.texture), i0, ImVec2(i0.x + w, i0.y + h), ImVec2(img.u0, img.v0),
                         ImVec2(img.u1, img.v1));
            notes_.drawMarks(dl, CanvasRect{i0.x, i0.y, w, h, false}, card.job);
            drawn = true;
        } else {
            why = img.error;
        }
    }
    if (!drawn) {
        const char* icon = kit::icon::kRender;
        const ImVec2 sz = ImGui::CalcTextSize(icon);
        dl->AddText(ImVec2((t0.x + t1.x - sz.x) * 0.5f, (t0.y + t1.y - sz.y) * 0.5f), p.textDisabled, icon);
    }
    {
        // The viewer's picks, and a result made from an earlier state of the scene.
        const auto badge = [&](const char* text, ImU32 colour, ImVec2 corner, bool rightAligned) {
            const ImVec2 sz = ImGui::CalcTextSize(text);
            const float x = rightAligned ? corner.x - sz.x - 8.0f : corner.x;
            dl->AddRectFilled(ImVec2(x, corner.y), ImVec2(x + sz.x + 8.0f, corner.y + sz.y + 2.0f),
                              withAlpha(p.ground, 0.85f), 3.0f);
            dl->AddText(ImVec2(x + 4.0f, corner.y + 1.0f), colour, text);
        };
        if (isA || isB) {
            badge(isA ? "A" : "B", isA ? p.accent : p.agent, ImVec2(t1.x - 6.0f, t0.y + 6.0f), true);
        }
        if (card.older) {
            badge("older version", p.warning, ImVec2(t0.x + 6.0f, t1.y - ImGui::GetTextLineHeight() - 6.0f), false);
        }
        if (card.draft) { // 114 D2: a Draft quick-look is labelled wherever it is shown
            badge("DRAFT", p.draft, ImVec2(t0.x + 6.0f, t0.y + (card.kind == ResultKind::Clip ? 30.0f : 6.0f)), false);
        }
    }
    if (card.kind == ResultKind::Clip) {
        const char* badge = "\xe2\x96\xb6 Clip";
        const ImVec2 sz = ImGui::CalcTextSize(badge);
        dl->AddRectFilled(ImVec2(t0.x + 6.0f, t0.y + 6.0f), ImVec2(t0.x + 14.0f + sz.x, t0.y + 8.0f + sz.y),
                          withAlpha(p.ground, 0.85f), 3.0f);
        dl->AddText(ImVec2(t0.x + 10.0f, t0.y + 7.0f), p.text, badge);
    }
    {
        kit::StrongScope strong;
        dl->AddText(ImVec2(at.x + 8.0f, at.y + thumbH + 6.0f), card.present ? p.text : p.textMuted,
                    fitLine(card.title, width - 16.0f).c_str());
    }
    const std::string by = fmt::format("{} \xc2\xb7 {}", card.author.empty() ? std::string("Earlier") : card.author,
                                       relativeTime(card.at, std::chrono::system_clock::now()));
    dl->AddText(ImVec2(at.x + 8.0f, at.y + thumbH + 6.0f + lineH), p.textMuted, fitLine(by, width - 16.0f).c_str());
    if (hovered && !card.image.empty() && card.present) {
        // C1: "Note" on a result's thumbnail opens its picture for pins and boxes (the viewer will draw the same notes).
        const ImVec2 n0(t1.x - 52.0f, t0.y + 6.0f);
        const ImVec2 n1(t1.x - 6.0f, t0.y + 8.0f + ImGui::GetTextLineHeight());
        const bool overNote = ImGui::IsMouseHoveringRect(n0, n1);
        dl->AddRectFilled(n0, n1, overNote ? p.accent : withAlpha(p.ground, 0.85f), 3.0f);
        dl->AddText(ImVec2(n0.x + 8.0f, n0.y + 1.0f), overNote ? p.ground : p.text, "Note");
        if (overNote && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            notes_.openResult(card);
        }
    }
    if (hovered) {
        std::string tip = card.image.empty() ? card.video : card.image;
        if (!card.present) {
            tip += "\nThe file is no longer on disk.";
        } else if (!why.empty()) {
            tip += "\n" + why;
        }
        if (card.draft) {
            tip += "\nA Draft view quick look: heavy features were reduced. It is not a final render.";
        }
        tip += card.current ? "\nMade from the scene as it is now." : "\nMade from an earlier state of the scene.";
        tip += card.kind == ResultKind::Still && card.present
                   ? "\nClick to show it in the viewer as A; Shift-click to compare against it as B."
                   : "\nClips open in the system player, not in the viewer.";
        ImGui::SetTooltip("%s", tip.c_str());
    }
}

// ---- Details -----------------------------------------------------------------------------------------------------

void CreateWorkspace::drawDetails(ImGuiID dockspace) {
    const ImGuiDockNode* root = ImGui::DockBuilderGetNode(dockspace);
    const ImGuiDockNode* header = ImGui::DockBuilderGetNode(headerNode_);
    if (root == nullptr) {
        return;
    }
    const float top = header != nullptr ? header->Pos.y + header->Size.y : root->Pos.y;
    const float w = std::min(460.0f, root->Size.x * 0.45f);
    ImGui::SetNextWindowPos(ImVec2(root->Pos.x + root->Size.x - w, top));
    ImGui::SetNextWindowSize(ImVec2(w, root->Pos.y + root->Size.y - top));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoTitleBar;
    if (!ImGui::Begin(kDetailsWindow, nullptr, flags)) {
        ImGui::End();
        return;
    }
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    const Iteration* it = selected();
    ImGui::AlignTextToFramePadding();
    heading(it != nullptr ? fmt::format("Iteration {} details", it->n) : std::string("Details"));
    ImGui::SameLine(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowContentRegionMax().x -
                                                         ImGui::CalcTextSize("Close").x -
                                                         ImGui::GetStyle().FramePadding.x * 2.0f));
    if (ImGui::Button("Close")) {
        detailsOpen_ = false;
    }
    ImGui::Separator();
    if (it == nullptr) {
        muted("No iteration yet. Each message you send becomes one; its steps and what it changed are listed here.",
              true);
        ImGui::End();
        return;
    }
    const IterationStatus s = statusOf(*it);
    kit::chip("details-state", fmt::format("{} {}", glyphFor(s), statusLabel(s, rolledBack(*it))), 0, colourFor(s));
    const bool undone = edits != nullptr && it->task && it->task->finished() &&
                        edits->history().isUndone(it->task->outcome().editState);
    if (undone) {
        ImGui::SameLine();
        kit::chip("details-undone", "Undone", 0, palette().warning);
    }
    ImGui::SameLine();
    if (undone) {
        muted("Edit > Redo brings it back");
        ImGui::SameLine();
    }
    if (it->task) {
        muted(fmt::format("{} step(s)  \xc2\xb7  {:.1f} s", it->task->toolCallsSoFar(), it->task->elapsedSeconds()));
    } else {
        muted(fmt::format("Earlier run  \xc2\xb7  {}", relativeTime(it->at, std::chrono::system_clock::now())));
    }
    wrapped(it->request, palette().text);
    ImGui::Spacing();
    if (ImGui::BeginChild("details-body", ImVec2(0.0f, -ImGui::GetFrameHeightWithSpacing() * 1.5f))) {
        ImGui::SetNextItemOpen(true, ImGuiCond_Once);
        if (ImGui::CollapsingHeader("What changed")) {
            drawChanges(*it);
        }
        ImGui::SetNextItemOpen(true, ImGuiCond_Once);
        if (ImGui::CollapsingHeader("Steps")) {
            drawSteps(*it);
        }
        ImGui::SetNextItemOpen(true, ImGuiCond_Once);
        if (ImGui::CollapsingHeader("Usage")) {
            drawUsage(*it);
        }
    }
    ImGui::EndChild();
    const shell::GateContext ctx = gates ? gates() : shell::GateContext{};
    if (commands != nullptr) {
        if (const shell::Command* c = commands->find(cmd::kUndoIteration); c != nullptr && it == model_.log().newest()) {
            const session::Gate g = commands->gateOf(*c, ctx);
            if (kit::gatedButton((std::string(kit::icon::kUndo) + " Undo iteration").c_str(), g)) {
                (void)commands->invoke(cmd::kUndoIteration, ctx);
            }
            ImGui::SameLine();
            muted("Cmd+Z");
        }
    }
    ImGui::End();
}

std::optional<app::JournalOutcome> CreateWorkspace::outcomeOf(const Iteration& it) const {
    std::optional<app::JournalOutcome> outcome = it.outcome;
    if (!outcome && it.task && it.task->finished()) {
        outcome = outcomeFrom(it.id, statusOf(it), it.task->outcome(), {});
    }
    return outcome;
}

void CreateWorkspace::drawChanges(const Iteration& it) {
    const Palette& p = palette();
    const IterationStatus s = statusOf(it);
    const std::optional<app::JournalOutcome> outcome = outcomeOf(it);
    if (!outcome) {
        muted(s == IterationStatus::NoOutcome ? "Studio closed before this iteration finished."
                                              : "Listed when the iteration finishes.",
              true);
        return;
    }
    // ADR-2281, U-8: the transaction's whole `affected` block, grouped; an iteration recorded before the journal kept it
    // has only the flat list of parameter paths.
    const nlohmann::json* affected = outcome->affected.is_object() ? &outcome->affected : nullptr;
    if (affected != nullptr) {
        std::vector<ChangeGroup> groups = groupAffected(*affected);
        resolveNodes(groups, nodeExists);
        // ADR-2450: a chip per agent filters the rows, only when an agent other than the orchestrator named a change.
        const std::vector<AgentChip> chips = agentChips(groups);
        std::string role = changesFilter_;
        if (!role.empty() && std::none_of(chips.begin(), chips.end(), [&](const AgentChip& c) { return c.role == role; })) {
            role.clear();
        }
        const bool tagged = !chips.empty();
        float lineRight = 0.0f;
        for (const AgentChip& c : chips) {
            const std::string label = fmt::format("{} {}", c.label, c.count);
            // Wrap like text: a chip that does not fit starts the next line, so none is clipped or overlaps.
            const float w = ImGui::CalcTextSize(label.c_str()).x + 28.0f;
            if (lineRight > 0.0f && lineRight + w > ImGui::GetContentRegionAvail().x) {
                lineRight = 0.0f;
            } else if (lineRight > 0.0f) {
                ImGui::SameLine();
            }
            const bool on = c.role == role;
            const ImU32 colour = c.role.empty() ? p.text : agentColour(c.role == "avgen" ? std::string_view{} : std::string_view(c.role));
            ImGui::PushID(c.label.c_str());
            if (kit::chip("changes-filter", label, on ? withAlpha(colour, 0.25f) : 0, on ? colour : p.textMuted)) {
                changesFilter_ = c.role;
            }
            ImGui::PopID();
            lineRight += w + ImGui::GetStyle().ItemSpacing.x;
        }
        groups = filterByAgent(groups, role);
        if (groups.empty()) {
            muted("Nothing changed.", true);
        }
        for (const ChangeGroup& g : groups) {
            const std::string label = fmt::format("{}  {}###group-{}", g.name, g.summary, g.name);
            ImGui::SetNextItemOpen(true, ImGuiCond_Once);
            if (ImGui::TreeNode(label.c_str())) {
                for (const ChangeRow& r : g.rows) {
                    // C1: a Scene or Look row selects its node in Inspect (the store's one selection, ADR-2364); a row
                    // for a node that no longer exists is muted and does nothing.
                    const bool canSelect = selectable(r) && revealNode != nullptr;
                    ImGui::PushStyleColor(ImGuiCol_Text, r.gone ? p.textMuted : r.warning ? p.warning : p.text);
                    ImGui::Bullet();
                    ImGui::SameLine();
                    if (canSelect) {
                        if (ImGui::Selectable((r.label + "###row-" + g.name + "-" + r.label).c_str(), false,
                                              ImGuiSelectableFlags_None, ImVec2(ImGui::CalcTextSize(r.label.c_str()).x, 0.0f))) {
                            revealNode(r.node);
                        }
                    } else {
                        ImGui::TextUnformatted(r.label.c_str());
                    }
                    ImGui::PopStyleColor();
                    ImGui::SameLine();
                    muted(r.detail);
                    if (tagged && !r.actors.empty()) {
                        ImGui::SameLine();
                        const std::string who = actorWords(r.actors);
                        const std::string first = r.actors.front();
                        ImGui::PushStyleColor(ImGuiCol_Text, first == "unattributed" ? p.warning : agentColour(first == "avgen" ? std::string_view{} : std::string_view(first)));
                        ImGui::TextUnformatted(who.c_str());
                        ImGui::PopStyleColor();
                    }
                    // E-13: the row's editor, by the pointer table (the same answer as Problems' Go to).
                    if (openInEdit) {
                        const RowPointer rp = rowPointer(g, r, nodeIndex);
                        if (!rp.empty()) {
                            edit::EditorTarget target = edit::editorFor(rp.document, rp.pointer);
                            if (target.known && target.workspace == edit::Workspace::Edit) {
                                if (target.subject.empty() && target.subjectKind == edit::SubjectKind::Node) {
                                    target.subject = r.node;
                                }
                                ImGui::SameLine();
                                ImGui::PushID((g.name + "/" + r.label).c_str());
                                if (ImGui::SmallButton("Edit")) {
                                    openInEdit(target);
                                }
                                if (ImGui::IsItemHovered() && !target.say.empty()) {
                                    ImGui::SetTooltip("%s", target.say.c_str());
                                }
                                ImGui::PopID();
                            }
                        }
                    }
                }
                ImGui::TreePop();
            }
        }
    } else if (outcome->changedTargets.empty()) {
        muted(rolledBack(it) || s != IterationStatus::Done ? "Nothing is kept from this iteration."
                                                           : "No values changed.",
              true);
    } else {
        const std::string label = fmt::format("{} value(s)###changed", outcome->changedTargets.size());
        ImGui::SetNextItemOpen(true, ImGuiCond_Once);
        if (ImGui::TreeNode(label.c_str())) {
            kit::MonoScope mono;
            for (const std::string& target : outcome->changedTargets) {
                ImGui::BulletText("%s", target.c_str());
            }
            ImGui::TreePop();
        }
        muted("Recorded before nodes, routes and files were kept.", true);
    }
}

void CreateWorkspace::drawUsage(const Iteration& it) {
    const Palette& p = palette();
    // The numbers are the control plane's: live while the iteration runs, then the outcome's (journal or task).
    nlohmann::json by;
    WeeklyReading weekly{it.weeklyBefore, std::nullopt};
    double seconds = -1.0;
    const std::optional<app::JournalOutcome> outcome = outcomeOf(it);
    const std::string orchestratorModel = model_.plane != nullptr ? model_.plane->claude().model : std::string{};
    if (outcome) {
        by = outcome->byAgent;
        weekly = {outcome->weeklyBefore ? outcome->weeklyBefore : it.weeklyBefore,
                  outcome->weeklyAfter ? outcome->weeklyAfter : it.weeklyAfter};
        if (by.is_object() && by.contains("avgen") && by["avgen"].contains("seconds")) {
            seconds = by["avgen"]["seconds"].get<double>();
        }
    } else if (it.task && model_.plane != nullptr) {
        by = model_.plane->liveByAgent(it.task->elapsedSeconds());
        weekly.after = weeklyUtilisation(model_.plane);
        seconds = it.task->elapsedSeconds();
    }
    std::string account;
    if (!it.account.empty()) {
        account = accountLabel(it.account);
    }
    const UsageSummary u = usageSummary(it.n, by, seconds, account, weekly, orchestratorModel, agentModelsOf(model_.plane));
    muted(u.heading);
    if (!u.note.empty()) {
        muted(u.note, true);
    }
    if (!u.rows.empty() && ImGui::BeginTable("usage-rows", 4, ImGuiTableFlags_SizingStretchProp)) {
        for (const UsageRowText& r : u.rows) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const std::string role = r.agent == "Orchestrator" ? std::string{} : r.agent;
            std::string lower = role;
            for (char& ch : lower) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            ImGui::PushStyleColor(ImGuiCol_Text, agentColour(lower));
            ImGui::TextUnformatted(r.agent.c_str());
            ImGui::PopStyleColor();
            ImGui::TableNextColumn();
            muted(r.model);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.tokens.c_str());
            ImGui::TableNextColumn();
            muted(r.cache);
        }
        ImGui::EndTable();
    }
    if (!u.weekly.empty()) {
        wrapped(u.weekly, p.textMuted);
    }
}

void CreateWorkspace::drawSteps(const Iteration& it) {
    const Palette& p = palette();
    if (!it.task) {
        muted("Steps are kept only while the Studio run that made them is open.", true);
        return;
    }
    const std::vector<ai::Activity> every = visibleSteps(it.task->activities());
    // ADR-2420: with agents in the iteration, a chip per agent filters the steps; with none there is nothing to filter.
    const std::vector<StepFilterChip> chips = stepFilterChips(every);
    std::string role = stepsFilter_;
    if (!chips.empty() && !role.empty() &&
        std::none_of(chips.begin(), chips.end(), [&](const StepFilterChip& c) { return c.role == role; })) {
        role.clear(); // this iteration has no such agent
    }
    for (const StepFilterChip& c : chips) {
        const bool on = c.role == role;
        ImGui::PushID(c.label.c_str());
        const ImU32 colour = c.role.empty() ? p.text : agentColour(c.role == "avgen" ? std::string_view{} : std::string_view(c.role));
        if (kit::chip("steps-filter", fmt::format("{} {}", c.label, c.count), on ? withAlpha(colour, 0.25f) : 0,
                      on ? colour : p.textMuted)) {
            stepsFilter_ = c.role;
        }
        ImGui::PopID();
        ImGui::SameLine();
    }
    if (!chips.empty()) {
        ImGui::NewLine();
    }
    for (const ai::Activity& a : filterSteps(every, role)) {
        ImU32 colour = p.textMuted;
        if (!a.success || a.kind == ai::ActivityKind::ToolFailed) {
            colour = p.error;
        } else if (a.kind == ai::ActivityKind::Plan || a.kind == ai::ActivityKind::ModelText ||
                   a.kind == ai::ActivityKind::TaskFinished) {
            colour = p.text;
        }
        std::string line = chips.empty() || a.kind == ai::ActivityKind::DelegationStarted ||
                                   a.kind == ai::ActivityKind::DelegationFinished
                               ? std::string{}
                               : "[" + agentChip(activityAgent(a)) + "] ";
        line += a.title;
        if (!a.detail.empty()) {
            line += line.empty() ? a.detail : "  \xc2\xb7  " + a.detail;
        }
        if (a.durationMs > 0.0) {
            line += fmt::format("  ({:.0f} ms)", a.durationMs);
        }
        wrapped(line, colour);
    }
    if (it.task->finished()) {
        const ai::TaskOutcome o = it.task->outcome();
        if (o.usage.inputTokens > 0 || o.usage.outputTokens > 0) {
            muted(fmt::format("{} in / {} out tokens", o.usage.inputTokens, o.usage.outputTokens));
        }
    }
}

} // namespace avgen::ui::workspace
