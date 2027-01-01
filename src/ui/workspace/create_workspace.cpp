#include "ui/workspace/create_workspace.hpp"

#include "ui/workspace/change_set_logic.hpp"
#include "ui/workspace/create_claude.hpp"
#include "ai/gemini_roles.hpp"
#include "app/claude_accounts.hpp"
#include "ui/workspace/create_usage_logic.hpp"
#include "ui/workspace/drawing_export.hpp"
#include "ui/studio/project_assets.hpp"
#include "ui/workspace/result_card.hpp"

#include "ai/agent_roles.hpp"
#include "ai/control_plane.hpp"
#include "app/edit_system.hpp"
#include "core/log.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/text_flow.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h>

#include <fmt/format.h>

#include <algorithm>
#include <future>
#include <cmath>
#include <cctype>
#include <cstring>

namespace avgen::ui::workspace {

namespace {

constexpr const char* kHeaderWindow = "Create###create.header";
constexpr const char* kThreadWindow = "Conversation###create.thread";
constexpr const char* kResultsWindow = "Results###create.results";
constexpr const char* kDetailsWindow = "Details###create.details";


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
    if (role == ai::kReviewerRole) {
        return p.success; // ADR-3371
    }
    return p.agent;
}

ImU32 withAlpha(ImU32 c, float a) {
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    v.w *= a;
    return ImGui::ColorConvertFloat4ToU32(v);
}


void heading(std::string_view text) {
    kit::StrongScope strong;
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

// The message box, in points: the space inside its edge, between its controls, and for the scroll bar at its right; the
// text's inset; and an attachment's pill.
constexpr float kFieldPad = 6.0f;
constexpr float kFieldGap = 6.0f;
constexpr float kFieldGutter = 14.0f;
constexpr float kTextPadX = 6.0f;
constexpr float kPillHeight = 25.0f;
constexpr float kPillLead = 9.0f;
constexpr float kPillRemove = 24.0f;
constexpr float kPillWidest = 280.0f;

float textWidth(std::string_view s) { return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x; }

// The text's inset above and below: one line is as tall as the controls beside it.
float composerTextPad() { return std::floor((kit::metrics().fieldControl - ImGui::GetTextLineHeight()) * 0.5f); }

// A button in the message box: Send (`primary`), or a quiet one. Always drawn; dim when it can do nothing.
bool fieldButton(const char* label, const session::Gate& gate, ImVec2 size, bool primary, const char* tooltip) {
    if (!gate.visible()) {
        return false;
    }
    const Palette& p = palette();
    const bool on = gate.enabled();
    const ImU32 fill = !on ? withAlpha(p.text, 0.06f) : primary ? p.primary : withAlpha(p.text, 0.14f);
    ImGui::PushStyleColor(ImGuiCol_Button, fill);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          primary ? mixColour(p.primary, p.onPrimary, 0.12f) : withAlpha(p.text, 0.22f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                          primary ? mixColour(p.primary, p.onPrimary, 0.24f) : withAlpha(p.text, 0.3f));
    ImGui::PushStyleColor(ImGuiCol_Text, !on ? p.textDisabled : primary ? p.onPrimary : p.text);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 1.0f);
    ImGui::BeginDisabled(!on);
    bool pressed = false;
    if (primary) {
        const kit::StrongScope strong;
        pressed = ImGui::Button(label, size);
    } else { // a mark, centred as every mark is
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::PushStyleColor(ImGuiCol_Text, 0);
        pressed = ImGui::Button(label, size);
        ImGui::PopStyleColor();
        kit::markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + size.x * 0.5f, at.y + size.y * 0.5f),
                    std::string(label, std::string_view(label).find("##")).c_str(), on ? p.text : p.textDisabled);
    }
    ImGui::EndDisabled();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(4);
    if (!on) {
        kit::gateTooltip(gate);
    } else if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tooltip);
    }
    return pressed && on;
}

// The message box's outline round what stands in its place while there is nobody to write to.
struct NoticeBox {
    NoticeBox() : list(ImGui::GetWindowDrawList()), at(ImGui::GetCursorScreenPos()), width(ImGui::GetContentRegionAvail().x) {
        split.Split(list, 2);
        split.SetCurrentChannel(list, 1);
        ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + inset));
        ImGui::Indent(inset);
        ImGuiWindow* w = ImGui::GetCurrentWindow();
        w->WorkRect.Max.x -= inset;
        w->ContentRegionRect.Max.x -= inset;
    }
    ~NoticeBox() {
        ImGuiWindow* w = ImGui::GetCurrentWindow();
        w->WorkRect.Max.x += inset;
        w->ContentRegionRect.Max.x += inset;
        ImGui::Unindent(inset);
        const ImVec2 bottom(at.x + width, ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y + inset);
        split.SetCurrentChannel(list, 0);
        list->AddRectFilled(at, bottom, palette().raised, kit::metrics().radiusField);
        list->AddRect(at, bottom, palette().border, kit::metrics().radiusField);
        split.Merge(list);
        ImGui::SetCursorScreenPos(ImVec2(at.x, bottom.y));
        ImGui::Dummy(ImVec2(width, 0.0f));
    }
    NoticeBox(const NoticeBox&) = delete;
    NoticeBox& operator=(const NoticeBox&) = delete;
    ImDrawList* list;
    ImDrawListSplitter split;
    ImVec2 at;
    float width;
    float inset = kit::metrics().inset;
};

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

// "Iteration 3", "Earlier results": the heading of a group, and how much is in it.
void groupLabel(std::string_view text, std::string_view count) {
    heading(text);
    if (!count.empty()) {
        ImGui::SameLine(0.0f, 8.0f);
        muted(count);
    }
}

// A row of the thread in the page's look: what is drawn while this lives is in a card (or, without its box, in the same
// place as if it were), and the cursor ends under it.
struct RowCard {
    explicit RowCard(float w, bool withBox = true) : list(ImGui::GetWindowDrawList()), at(ImGui::GetCursorScreenPos()), width(w), box(withBox) {
        split.Split(list, 2);
        split.SetCurrentChannel(list, 1);
        ImGui::SetCursorScreenPos(ImVec2(at.x + kPad, at.y + (box ? kTop : 2.0f)));
        ImGui::BeginGroup();
    }
    ~RowCard() {
        ImGui::EndGroup();
        const float bottom = ImGui::GetItemRectMax().y + (box ? kTop : 2.0f);
        split.SetCurrentChannel(list, 0);
        if (box) {
            list->AddRectFilled(at, ImVec2(at.x + width, bottom), palette().card, kit::metrics().radiusCard);
            list->AddRect(at, ImVec2(at.x + width, bottom), palette().line, kit::metrics().radiusCard);
        }
        split.Merge(list);
        ImGui::SetCursorScreenPos(ImVec2(at.x, bottom));
        ImGui::Dummy(ImVec2(width, 0.0f));
    }
    RowCard(const RowCard&) = delete;
    RowCard& operator=(const RowCard&) = delete;
    [[nodiscard]] float inside() const { return std::max(40.0f, width - kPad * 2.0f); }
    static constexpr float kPad = 14.0f;
    static constexpr float kTop = 10.0f;
    ImDrawList* list;
    ImDrawListSplitter split;
    ImVec2 at;
    float width;
    bool box;
};
constexpr float kRowHead = 36.0f; // a row that is one line: a folded delegation, a folded failure
constexpr float kMarkRoom = 24.0f; // from a mark's left edge to the words after it

// The line over a message: its mark, who says it, and when.
void rowHead(const char* mark, ImU32 colour, std::string_view who, const std::string& when, const std::string& exact, float width) {
    const Palette& p = palette();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight() + 4.0f;
    const float midY = at.y + h * 0.5f;
    ImGui::Dummy(ImVec2(width, h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    kit::markAt(dl, ImVec2(at.x + 8.0f, midY), mark, colour, 15.0f);
    {
        const kit::StrongScope strong;
        kit::textAt(dl, at.x + kMarkRoom, midY, who, p.text);
    }
    const float w = textWidth(when);
    const ImVec2 corner(at.x + width - w, at.y);
    kit::textAt(dl, corner.x, midY, when, p.textMuted);
    if (!exact.empty() && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(corner, ImVec2(at.x + width, at.y + h))) {
        ImGui::SetTooltip("%s", exact.c_str());
    }
}

// One step of an agent or a request: how it went, what it was, and what it was on.
void stepRow(const char* mark, ImU32 colour, bool running, std::string_view title, std::string_view detail, ImU32 ink, float width) {
    const Palette& p = palette();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight() + 4.0f;
    const float midY = at.y + h * 0.5f;
    ImGui::Dummy(ImVec2(width, h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (running) {
        kit::busyGlyphAt(dl, ImVec2(at.x + 1.0f, at.y + 2.0f), colour);
    } else {
        kit::markAt(dl, ImVec2(at.x + 8.0f, midY), mark, colour);
    }
    const float room = width - kMarkRoom;
    const std::string what = kit::ellipsize(title, std::max(1.0f, room), textWidth);
    kit::textAt(dl, at.x + kMarkRoom, midY, what, ink);
    const float used = textWidth(what) + 10.0f;
    std::string on;
    if (!detail.empty() && room - used > 30.0f) {
        on = kit::ellipsize(detail, room - used, textWidth);
        kit::textAt(dl, at.x + kMarkRoom + used, midY, on, p.textMuted);
    }
    if ((what.size() != title.size() || on.size() != detail.size()) && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s%s%s", std::string(title).c_str(), detail.empty() ? "" : "\n", std::string(detail).c_str());
    }
}

// Before a button of a row of them: on this line, or on the next when it would pass `right`.
void flowButton(const char* label, const kit::ButtonLook& look, float right, bool first) {
    if (!first && ImGui::GetItemRectMax().x + kit::metrics().gapGroup + kit::buttonSize(label, look).x <= right) {
        ImGui::SameLine(0.0f, kit::metrics().gapGroup);
    }
}

// A part of a region that scrolls, on the region's own ground.
bool quietChild(const char* id, ImVec2 size, ImGuiChildFlags flags = ImGuiChildFlags_None) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, 0);
    const bool open = ImGui::BeginChild(id, size, flags);
    ImGui::PopStyleColor(2);
    return open;
}

bool beginRegion(const char* name, ImGuiWindowFlags extra = 0, bool bar = false) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoWindowMenuButton;
    ImGui::SetNextWindowClass(&cls);
    const kit::Metrics& m = kit::metrics();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, bar ? ImVec2(0.0f, 0.0f) : ImVec2(m.pageMargin, 12.0f));
    const bool open = ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoCollapse | extra);
    ImGui::PopStyleVar();
    return open;
}

// Text that reads as text and selects like it (ADR-2665): drag, double-click a word, triple-click a block, Cmd+A over
// it, Cmd+C, and Copy / Select All on a right-click. `id` must be stable per piece of text. `whole` is what Copy takes
// with nothing selected when several pieces make one message.
void selectableText(const std::string& id, std::string_view text, float width, ImU32 colour,
                    const std::string* whole = nullptr) {
    if (text.empty()) {
        return;
    }
    kit::textFlow(id, std::string(text), width, colour, whole);
}

// The orchestrator's text as ONE flow: headings, lists, inline bold and `code`, and code blocks, so a drag selects
// across the whole reply (the owner, 7 Dec: "only one line of a multi-line reply can be selected at a time").
std::vector<kit::FlowBlock> flowBlocks(std::string_view text) {
    std::vector<kit::FlowBlock> out;
    for (const TextBlock& b : parseBlocks(text)) {
        kit::FlowBlock f;
        switch (b.kind) {
        case TextBlockKind::Paragraph: f.kind = kit::FlowBlockKind::Paragraph; break;
        case TextBlockKind::Heading: f.kind = kit::FlowBlockKind::Heading; break;
        case TextBlockKind::Bullet: f.kind = kit::FlowBlockKind::Bullet; break;
        case TextBlockKind::Code: f.kind = kit::FlowBlockKind::Code; break;
        }
        for (const TextSpan& sp : b.spans) {
            f.spans.push_back({sp.text, sp.code, sp.strong});
        }
        out.push_back(std::move(f));
    }
    return out;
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
    model_.host.facts = [this] {
        BriefingFacts facts;
        facts.nodeExists = [this](const std::string& node) { return !nodeExists || nodeExists(node); };
        prepareDrawings(facts); // the marked pictures, made when the drawings go
        return facts;
    };
    model_.host.notesSent = [this] { pruneDrawingUndo(nullptr); }; // a sent drawing is no longer undoable
    model_.host.typingNote = [this] { return notes_.typing(); };
    model_.host.assistant = [this] { return assistantFacts ? assistantFacts() : AssistantFacts{}; };
    model_.host.leaving = [this] { notes_.keepDrafts(); }; // while the journal is still the old project's
    // The result viewer draws the notes over its panes (ADR-2360 amendment).
    viewer_.overlay = [this](ImDrawList& dl, const ViewerPane& pane) { notes_.drawViewerPane(dl, pane); };
    viewer_.addNote = [this](const std::string& job, float x, float y) { notes_.requestPin(job, x, y); };
    viewer_.timeNote = [this] { notes_.beginTimeNote(); };
    // ADR-3271: the pencil. A drawing is a note; its undo steps are the app's own.
    viewer_.holds = [this](const std::string& job) { return notes_.holds(job); };
    viewer_.hasDrawings = [this](const std::string& job) { return notes_.hasDrawings(job); };
    viewer_.eraseDrawings = [this](const std::string& job) { notes_.eraseDrawings(job); };
    notes_.host.recordEdit = [this](const std::string& label, std::vector<std::string> owners,
                                    std::function<void(bool)> apply) {
        if (edits == nullptr) {
            return;
        }
        ui::EditCommand command(label);
        command.external = std::make_unique<ui::ExternalChange>();
        command.external->apply = std::move(apply);
        command.external->owners = std::move(owners);
        edits->history().push(std::move(command));
    };
    viewer_.reveal = [this](const std::filesystem::path& file) {
        if (reveal) {
            reveal(file);
        }
    };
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
    h.seekClip = [this](const Note& n) {
        viewer_.seekClip(cardForNote(n, resultGroups(ResultFilter::Everything)), static_cast<std::uint64_t>(std::max<std::int64_t>(0, n.outputFrame.value_or(0))));
    };
    // The clip slider's ticks: the frames the live notes on a clip are on (ADR-2730).
    viewer_.noteFrames = [this](const ResultCard& card) {
        std::vector<std::uint64_t> frames;
        for (const Note* n : model_.notes().live()) {
            if (n->outputFrame && n->status == "open" && onResult(*n, card.job)) {
                frames.push_back(static_cast<std::uint64_t>(std::max<std::int64_t>(0, *n->outputFrame)));
            }
        }
        return frames;
    };
    h.playhead = [this] { return playhead ? playhead() : 0.0; };
    h.selectedNode = [this] { return selectedNode ? selectedNode() : std::string{}; };
    h.pickViewport = [this](double u, double v) {
        if (pickViewport) {
            pickViewport(u, v);
        }
    };
    h.sceneMode = [this] { return sceneMode && sceneMode(); };
    h.sceneAt = [this](double u, double v) { return sceneAt ? sceneAt(u, v) : std::nullopt; };
    h.sceneProject = [this](const std::array<double, 3>& w) { return sceneProject ? sceneProject(w) : std::nullopt; };
    h.frameScene = [this](const std::array<double, 3>& w, const std::string& node) {
        if (frameScene) {
            frameScene(w, node);
        }
    };
    h.hideMarks = [this] { return hideMarks && hideMarks(); };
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
                 "goes to the orchestrator at once";
        c.gate = [this] { return sendGate(composerFacts()); };
        c.run = [this] { send(); };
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
                                    : undoIterationGate(it, iterationHistoryState(edits->history(), it != nullptr && it->task && it->task->finished() ? it->task->outcome().editState : 0), edits->history().canUndo());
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
    draft_.clear();
    draft_ = text;
    focusComposer_ = true;
    status_.clear();
}

void CreateWorkspace::compose(const std::string& reference) {
    std::string text = "About " + reference + ": ";
    text += draft_; // a draft already typed is kept, after the reference
    draft_ = std::move(text);
    focusComposer_ = true;
    status_.clear();
}

void CreateWorkspace::send() {
    const ComposerFacts facts = composerFacts();
    if (!sendGate(facts).enabled()) {
        return;
    }
    if (std::ranges::any_of(attached_, [](const Attached& a) { return a.relative.empty(); })) {
        status_ = "Still importing an attached file";
        return;
    }
    notes_.keepDrafts(); // every note still being written goes with the message
    std::string text = sendBody();
    if (text.empty() && facts.waiting == 0 && model_.notes().openCount() == 0) {
        draft_.clear();
        return;
    }
    if (const SendAction action = sendAction(facts); action != SendAction::Start) {
        // An iteration runs: the message goes into it, with the open notes. One that takes no message now (paused, a plan
        // waits, or it is just ending) leaves the words held; notes alone stay open.
        if (action == SendAction::Queue || !model_.deliver(text)) {
            if (text.empty()) {
                return;
            }
            model_.queue(std::move(text));
        }
        followThread_ = true;
        draft_.clear();
        attached_.clear();
        status_.clear();
        return;
    }
    if (!weeklyGuardAllows(false)) {
        return;
    }
    // The open notes go with the message, as the next iteration's briefing: one send, the same payload a revision always had.
    if (model_.sendWithWaiting(std::move(text), std::chrono::system_clock::now())) {
        followThread_ = true;
        draft_.clear();
        attached_.clear();
        selectedId_.clear();
        status_.clear();
    } else {
        status_ = "The orchestrator could not start: an iteration is already running";
    }
}

void CreateWorkspace::prepareDrawings(BriefingFacts& facts) {
    namespace fs = std::filesystem;
    const std::vector<const Note*> open = model_.notes().openDrawings();
    if (open.empty() || store == nullptr || store->session.project.folder.empty()) {
        return;
    }
    const fs::path folder = store->session.project.folder;
    const auto relative = [&folder](const fs::path& file) {
        std::error_code ec;
        const fs::path rel = fs::relative(file, folder, ec);
        return (ec || rel.empty() || rel.native().starts_with("..") ? file : rel).generic_string();
    };
    // One marked picture for each picture drawn on: the result, and for a clip the frame.
    std::map<std::string, std::vector<const Note*>> groups;
    for (const Note* n : open) {
        groups[n->outputJob + "#" + (n->outputFrame ? std::to_string(*n->outputFrame) : std::string("-"))].push_back(n);
    }
    for (const auto& [key, notes] : groups) {
        std::vector<StrokeData> strokes;
        for (const Note* n : notes) {
            StrokeData d;
            d.shape = n->shape;
            d.points = n->points;
            strokes.push_back(std::move(d));
        }
        const Note& first = *notes.front();
        const auto made = writeMarkedPicture(first.outputFile, first.outputFrame, strokes, folder / "references",
                                             drawingStem(first.id));
        if (!made) {
            log::warn("drawing: could not make the marked picture of {}: {}", first.outputFile, made.error().message);
            continue;
        }
        for (const Note* n : notes) {
            facts.drawingFiles[n->id] = DrawingFiles{relative(made->marked), relative(made->original)};
        }
        const std::string marked = relative(made->marked);
        const std::vector<std::string> ids = [&] {
            std::vector<std::string> v;
            for (const Note* n : notes) {
                v.push_back(n->id);
            }
            return v;
        }();
        for (const std::string& id : ids) {
            model_.record(model_.notes().setMarked(id, marked));
        }
    }
}

void CreateWorkspace::pruneDrawingUndo(const std::set<std::string>* presentJobs) {
    if (edits == nullptr) {
        return;
    }
    edits->history().dropExternal([&](const ui::ExternalChange& e) {
        for (const std::string& id : e.owners) {
            const Note* n = model_.notes().find(id);
            if (n == nullptr || n->status == "sent" || n->status == "resolved") {
                return true;
            }
            if (presentJobs != nullptr && n->source == "result" && !n->outputJob.empty() && !presentJobs->contains(n->outputJob)) {
                return true;
            }
        }
        return false;
    });
}

std::string CreateWorkspace::sendBody() const {
    std::vector<std::string> paths;
    for (const Attached& a : attached_) {
        paths.push_back(a.told.empty() ? a.relative : a.told);
    }
    return withAttachments(composerSendText(draft_), paths);
}

bool CreateWorkspace::canAttach() const {
    return store != nullptr && store->session.projectOpen() && !store->session.project.folder.empty();
}

std::vector<std::string> CreateWorkspace::attachments() const {
    std::vector<std::string> out;
    for (const Attached& a : attached_) {
        out.push_back(a.relative);
    }
    return out;
}

bool CreateWorkspace::attachFiles(const std::vector<std::string>& paths) {
    namespace fs = std::filesystem;
    if (!canAttach()) {
        return false;
    }
    const fs::path folder = store->session.project.folder;
    const std::uint64_t generation = store->session.generation;
    const auto relativeTo = [folder](const fs::path& file) {
        std::error_code ec;
        const fs::path rel = fs::relative(file, folder, ec);
        return (ec || rel.empty() ? file : rel).generic_string();
    };
    for (const std::string& given : paths) {
        const fs::path file(given);
        const studio::ImportKind kind = studio::importKindOf(file);
        Attached a;
        a.name = file.filename().string();
        a.id = nextAttachId_++;
        // ADR-3088: an archive is copied into references/ and unpacked beside it, off the main thread (a large one takes
        // a while); the chip reads "(unpacking)" until it is done, and Send waits for it as it waits for an import.
        if (assets::isArchiveFile(file)) {
            auto job = std::make_shared<Unpacking>();
            job->project = folder;
            job->result = std::async(std::launch::async, [file, folder, cancel = &job->cancel] {
                return unpackReference(file, folder, {}, cancel);
            });
            a.unpacking = std::move(job);
            attached_.push_back(std::move(a));
            continue;
        }
        if (isVideoAttachment(file)) { // ADR-3296: the same way, a phone's take being gigabytes
            auto job = std::make_shared<Unpacking>();
            job->project = folder;
            job->doing = " (copying)";
            job->result = std::async(std::launch::async, [file, folder] { return videoReference(file, folder); });
            a.unpacking = std::move(job);
            attached_.push_back(std::move(a));
            continue;
        }
        if ((kind == studio::ImportKind::Model || kind == studio::ImportKind::Audio) && client != nullptr) {
            const bool audio = kind == studio::ImportKind::Audio;
            attached_.push_back(a);
            const std::uint64_t id = a.id;
            session::CallSpec spec;
            spec.onDone = [this, id, generation, relativeTo, name = a.name](const api::CallResult& r) {
                if (store == nullptr || store->session.generation != generation) {
                    return;
                }
                const auto at = std::ranges::find_if(attached_, [id](const Attached& x) { return x.id == id; });
                if (at == attached_.end()) {
                    return; // the chip was removed meanwhile
                }
                if (r.success && r.result.contains("path")) {
                    at->relative = relativeTo(fs::path(r.result.at("path").get<std::string>()));
                } else {
                    attached_.erase(at);
                    status_ = "Could not attach " + name + (r.error ? ": " + r.error->message : std::string{});
                }
            };
            // An audio file joins as a stem: analysis only, so attaching never replaces the project's music.
            const nlohmann::json args = audio ? nlohmann::json{{"file", given}, {"key", studio::stemKeyFor(file)}}
                                              : nlohmann::json{{"file", given}};
            (void)client->call(audio ? session::tool::audio_import_stem : session::tool::asset_import, args,
                               std::move(spec));
            continue;
        }
        std::string error;
        const fs::path copy = copyReference(file, folder, error);
        if (copy.empty()) {
            status_ = error;
            continue;
        }
        a.copy = copy;
        a.relative = relativeTo(copy);
        attached_.push_back(std::move(a));
    }
    focusComposer_ = true;
    return true;
}

bool CreateWorkspace::pasteAttachment() {
    if (pasteboard == nullptr) {
        return false;
    }
    const platform::PasteboardContents contents = pasteboard->look();
    const PasteKind kind = pasteKind(contents);
    if (kind == PasteKind::Text) {
        return false;
    }
    if (!canAttach()) {
        status_ = "Save the project first to paste a picture.";
        return true;
    }
    status_.clear();
    if (kind == PasteKind::Files) {
        std::vector<std::string> paths;
        for (const std::filesystem::path& file : pictureFiles(contents.files)) {
            paths.push_back(file.string());
        }
        (void)attachFiles(paths);
        return true;
    }
    const Result<platform::PasteboardPicture> picture = pasteboard->picture();
    if (!picture) {
        status_ = "The picture on the clipboard could not be read.";
        return true;
    }
    Attached a;
    a.copy = writePastedPicture(*picture, store->session.project.folder, status_);
    if (a.copy.empty()) {
        return true;
    }
    a.name = a.copy.filename().string();
    a.relative = "references/" + a.name;
    a.id = nextAttachId_++;
    attached_.push_back(std::move(a));
    return true;
}

bool CreateWorkspace::pasteFromMenu() {
    if (pasteboard == nullptr) {
        return false;
    }
    if (pasteAttachment()) {
        focusComposer_ = true;
        return true;
    }
    const std::string text = pasteboard->look().text;
    if (text.empty()) {
        return false;
    }
    menuPaste_ += text;
    return true;
}

void CreateWorkspace::pollUnpacking() {
    using namespace std::chrono_literals;
    for (auto it = attached_.begin(); it != attached_.end();) {
        if (!it->unpacking || it->unpacking->result.wait_for(0s) != std::future_status::ready) {
            ++it;
            continue;
        }
        const std::filesystem::path project = it->unpacking->project;
        Result<UnpackedReference> r = it->unpacking->result.get();
        it->unpacking.reset();
        if (!r) {
            status_ = r.error().message;
            it = attached_.erase(it);
            continue;
        }
        std::error_code ec;
        const std::filesystem::path rel = std::filesystem::relative(r->archiveCopy, project, ec);
        it->copy = r->archiveCopy;
        it->unpacked = r->folder;
        it->relative = (ec || rel.empty() ? r->archiveCopy : rel).generic_string();
        it->told = r->told.empty() ? archiveAttachmentText(*r, project) : r->told;
        ++it;
    }
    // A chip removed (or a project reset) while it unpacked: what it made goes once it is done.
    std::erase_if(abandoned_, [](const std::shared_ptr<Unpacking>& job) {
        using namespace std::chrono_literals;
        if (job->result.wait_for(0s) != std::future_status::ready) {
            return false;
        }
        if (auto r = job->result.get()) {
            std::error_code ec;
            std::filesystem::remove_all(r->folder, ec);
            std::filesystem::remove(r->archiveCopy, ec);
        }
        return true;
    });
}

void CreateWorkspace::removeAttachment(std::size_t index) {
    if (index >= attached_.size()) {
        return;
    }
    if (attached_[index].unpacking) {
        attached_[index].unpacking->cancel.store(true);
        abandoned_.push_back(std::move(attached_[index].unpacking));
    }
    if (!attached_[index].copy.empty()) {
        std::error_code ec;
        std::filesystem::remove(attached_[index].copy, ec); // the references/ copy this chip made; nothing else
    }
    if (!attached_[index].unpacked.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(attached_[index].unpacked, ec); // ADR-3088: the folder this chip unpacked
    }
    attached_.erase(attached_.begin() + static_cast<std::ptrdiff_t>(index));
}

std::vector<CreateWorkspace::Pill> CreateWorkspace::attachmentPills(float width) const {
    // One pill a file, wrapping; a name too long for the row is cut short, and whole in its tooltip.
    std::vector<Pill> out;
    ImVec2 at(0.0f, 0.0f);
    for (const Attached& a : attached_) {
        Pill pill;
        const std::string whole = a.relative.empty() ? a.name + (a.unpacking ? a.unpacking->doing : " (importing)") : a.name;
        pill.text = kit::ellipsize(whole, std::max(20.0f, std::min(width, kPillWidest) - kPillLead - kPillRemove), textWidth);
        pill.width = std::min(width, kPillLead + textWidth(pill.text) + kPillRemove);
        if (at.x > 0.0f && at.x + pill.width > width) {
            at = ImVec2(0.0f, at.y + kPillHeight + kFieldGap);
        }
        pill.at = at;
        at.x += pill.width + kFieldGap;
        out.push_back(std::move(pill));
    }
    return out;
}

void CreateWorkspace::drawAttachments(ImVec2 at, const std::vector<Pill>& pills) {
    const Palette& p = palette();
    std::optional<std::size_t> removed;
    for (std::size_t i = 0; i < pills.size() && i < attached_.size(); ++i) {
        const Pill& pill = pills[i];
        const Attached& a = attached_[i];
        const ImVec2 min(at.x + pill.at.x, at.y + pill.at.y);
        const ImVec2 max(min.x + pill.width, min.y + kPillHeight);
        ImGui::PushID(static_cast<int>(a.id));
        ImGui::GetWindowDrawList()->AddRectFilled(min, max, withAlpha(p.text, 0.12f), kit::metrics().radiusFieldControl);
        ImGui::SetCursorScreenPos(min);
        ImGui::InvisibleButton("attached", ImVec2(pill.width - kPillRemove, kPillHeight));
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", a.relative.empty() ? a.name.c_str() : a.relative.c_str());
        }
        ImGui::GetWindowDrawList()->AddText(
            ImVec2(min.x + kPillLead, min.y + (kPillHeight - ImGui::GetTextLineHeight()) * 0.5f), p.text, pill.text.c_str());
        ImGui::SetCursorScreenPos(ImVec2(max.x - kPillRemove, min.y));
        if (kit::iconButton(kit::icon::kClose, kit::icon::kClose, "Remove", session::Gate::ok(), p.textMuted,
                            ImVec2(kPillRemove, kPillHeight))) {
            removed = i;
        }
        ImGui::PopID();
    }
    if (removed) {
        removeAttachment(*removed);
    }
}

void CreateWorkspace::carryComposer() {
    namespace fs = std::filesystem;
    const fs::path folder = store->session.project.folder;
    for (auto it = attached_.begin(); it != attached_.end();) {
        std::error_code ec;
        const fs::path now = it->relative.empty() ? fs::path{} : folder / it->relative;
        if (!now.empty() && !fs::exists(now, ec) && !it->copy.empty()) {
            fs::create_directories(now.parent_path(), ec);
            fs::copy_file(it->copy, now, fs::copy_options::none, ec); // the copy left this folder out
        }
        if (now.empty() || !fs::exists(now, ec)) {
            // An import still running answers for the old folder; a file that did not come over is not named.
            if (it->unpacking) {
                it->unpacking->cancel.store(true);
                abandoned_.push_back(std::move(it->unpacking));
            }
            status_ = it->name + " did not come with the copy: attach it again";
            it = attached_.erase(it);
            continue;
        }
        // Removing the chip removes what is in this project, never the original's.
        if (!it->copy.empty()) {
            it->copy = now;
        }
        if (!it->unpacked.empty()) {
            it->unpacked = folder / "references" / it->unpacked.filename();
        }
        ++it;
    }
}

std::string CreateWorkspace::accessLine() const {
    if (!access_.blocked.empty()) {
        return access_.blocked;
    }
    if (access_.outside == 0 || store == nullptr) {
        return {};
    }
    const auto it = outsideDismissed_.find(store->session.project.file);
    return it != outsideDismissed_.end() && it->second == access_.outside ? std::string{} : outsideFilesLine(access_.outside);
}

float CreateWorkspace::accessLineHeight() const {
    const std::string line = accessLine();
    if (line.empty()) {
        return 0.0f;
    }
    // One row; in a narrow column the words take their own rows and the buttons the next.
    const ImGuiStyle& style = ImGui::GetStyle();
    const float width = ImGui::GetContentRegionAvail().x;
    const float icon = ImGui::CalcTextSize(kit::icon::kWarning).x + style.ItemSpacing.x;
    const float buttons = access_.blocked.empty()
                              ? ImGui::CalcTextSize("Import into Project").x + ImGui::CalcTextSize(kit::icon::kClose).x +
                                    style.FramePadding.x * 4.0f + style.ItemSpacing.x * 2.0f
                              : ImGui::CalcTextSize("Save a Copy...").x + style.FramePadding.x * 2.0f + style.ItemSpacing.x;
    if (icon + ImGui::CalcTextSize(line.c_str()).x + buttons <= width) {
        return ImGui::GetFrameHeightWithSpacing();
    }
    return ImGui::CalcTextSize(line.c_str(), nullptr, false, width - icon).y + style.ItemSpacing.y +
           ImGui::GetFrameHeightWithSpacing();
}

void CreateWorkspace::drawAccessLine() {
    const std::string line = accessLine();
    if (line.empty()) {
        return;
    }
    const Palette& p = palette();
    const ImGuiStyle& style = ImGui::GetStyle();
    const bool oneRow = accessLineHeight() <= ImGui::GetFrameHeightWithSpacing();
    ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(kit::icon::kWarning);
    ImGui::SameLine();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(line.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    if (oneRow) {
        ImGui::SameLine();
    }
    if (!access_.blocked.empty()) {
        if (access_.offerSaveCopy && commands != nullptr) {
            const shell::Command* c = commands->find(shell::cmd::kSaveProjectAs);
            const shell::GateContext ctx = gates ? gates() : shell::GateContext{};
            if (c != nullptr && kit::button("Save a Copy...", {}, commands->gateOf(*c, ctx))) {
                (void)commands->invoke(c->id, ctx);
            }
        }
        if (!access_.offerSaveCopy || commands == nullptr) {
            ImGui::NewLine();
        }
        return;
    }
    if (access_.importable && importOutside) {
        if (kit::button("Import into Project")) {
            importOutside();
        }
        ImGui::SameLine();
    }
    if (kit::iconButton("##outside-dismiss", kit::icon::kClose, "Dismiss", session::Gate::ok(), p.textMuted)) {
        outsideDismissed_[store->session.project.file] = access_.outside;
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
    const bool anyway = kit::button("Send anyway", {.kind = kit::ButtonKind::Primary});
    ImGui::SameLine();
    const bool switchAccount = plane->assistant() == ai::AssistantKind::Claude && kit::button("Switch account");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    muted("Your message is kept in the box below.");
    if (anyway) {
        weeklyPass_ = true;
        send();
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
    int entries = 1;
    const std::uint64_t taskState = it != nullptr && it->task && it->task->finished() ? it->task->outcome().editState : 0;
    const std::uint64_t state = iterationHistoryState(edits->history(), taskState, &entries);
    if (!undoIterationGate(it, state, edits->history().canUndo()).enabled()) {
        return;
    }
    // One Cmd+Z (two when its timeline organising is an entry of its own): the registry's own Edit > Undo, so the
    // person's undo and the iteration's are the same command.
    const shell::GateContext ctx = gates ? gates() : shell::GateContext{};
    session::Gate g = commands->invoke(shell::cmd::kUndo, ctx);
    for (int i = 1; i < entries && g.enabled(); ++i) {
        g = commands->invoke(shell::cmd::kUndo, ctx);
    }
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
    if (what == "create-note-inline") { // ADR-2650: a mark on A with its field open, the words half typed
        scriptNoteInline_ = true;
        return true;
    }
    if (what.starts_with("create-send:")) {
        scriptedSends_.push_back(what.substr(12));
        return true;
    }
    return false;
}

std::string CreateWorkspace::accountLabel(const std::string& id) const {
    if (id == ai::assistantWords(ai::AssistantKind::Gemini).id) {
        return "your Google account";
    }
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
    viewer_.beginFrame(); // ADR-3379: a viewer no longer on screen stops its clip
    model_.plane = plane;
    model_.store = store;
    notes_.client = client;
    notes_.images = images;
    access_ = agentAccess ? agentAccess() : AgentAccess{};
    if (!model_.host.blocked) {
        model_.host.blocked = [this] { return access_.blocked; };
    }
    const auto now = std::chrono::system_clock::now();
    model_.update(now);
    notes_.update();
    if (model_.resets() != seenResets_) {
        seenResets_ = model_.resets();
        notes_.reset();
        selectedId_.clear();
        status_.clear();
        if (worldGeneration && seenWorld_ == worldGeneration() && canAttach()) {
            carryComposer();
        } else {
            draft_.clear();
            menuPaste_.clear();
            endEdit_ = true;
            for (Attached& a : attached_) {
                if (a.unpacking) { // ADR-3088: never wait for an unpacking here; it is cancelled and its result deleted
                    a.unpacking->cancel.store(true);
                    abandoned_.push_back(std::move(a.unpacking));
                }
            }
            attached_.clear();
        }
        detailsOpen_ = false;
        expanded_.clear();
        stepsFilter_.clear();
        notices_.clear();
        heights_.clear();
        rowHeights_.clear(); // they pointed into it
        rowHeightsFor_ = 0;
        rowsSeen_ = 0;
        outputs_ = nlohmann::json();
        ++outputsRevision_;
        outputsKnown_ = false;
        outputsError_.clear();
        viewer_.reset();
        seenFiles_.clear();
        formerFolders_.clear();
        linked_.clear();
        resultNames_ = {};
        namesFor_ = ~std::uint64_t{0};
        scrollToJob_.clear();
    }
    if (worldGeneration) {
        seenWorld_ = worldGeneration();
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
            draft_.clear();
            draft_ = text;
            scriptGuard_ = false;
            send();
        }
    }
    // ADR-3082: a model or effort change that took effect with this message, said once on its iteration.
    if (plane != nullptr) {
        auto fresh = plane->takeConfigNotices();
        pendingConfigNotices_.insert(pendingConfigNotices_.end(), fresh.begin(), fresh.end());
        if (!pendingConfigNotices_.empty()) {
            if (const Iteration* it = model_.log().newest(); it != nullptr) {
                auto& list = notices_[it->id];
                list.insert(list.end(), pendingConfigNotices_.begin(), pendingConfigNotices_.end());
                pendingConfigNotices_.clear();
            }
        }
    }
    nameIterationEdits();
    refreshResults(std::chrono::steady_clock::now());
    if (client != nullptr && store != nullptr) {
        reviewDriver_.tick(model_, *client, *store, now, renderWidth ? renderWidth() : 0); // C1: the review set's renders, for a finished iteration
    }
    if (scriptNoteViewer_ && outputsKnown_ && !notes_.composing() && !notes_.snapPending() &&
        !viewer_.state().a.empty()) {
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
    if (scriptNoteInline_ && outputsKnown_ && !notes_.composing() && !viewer_.state().a.empty()) {
        const std::vector<ResultCard> cards = parseOutputs(outputs_);
        for (const ResultCard& c : cards) {
            if (c.job == viewer_.state().a) {
                notes_.scriptOpenField(c, 0.58, 0.42, "the horizon glow is too");
                scriptNoteInline_ = false;
                break;
            }
        }
    }
}

void CreateWorkspace::projectMoved(const FolderMove& move) {
    model_.projectMoved(move);
    api::movePaths(outputs_, move);
    ++outputsRevision_;
    std::set<std::string> seen;
    for (std::string file : seenFiles_) {
        move.apply(file);
        seen.insert(std::move(file));
    }
    seenFiles_ = std::move(seen);
    formerFolders_.push_back(move.from); // the chat may name a result by where it was
    namesFor_ = ~std::uint64_t{0};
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
    if (client == nullptr || store == nullptr || !store->session.projectOpen() || outputsPending_ || outputsFed_) {
        return;
    }
    ResultsPoll::Facts facts;
    facts.generation = store->session.generation;
    for (const Iteration& it : model_.log().iterations()) {
        facts.outcomes += it.outcome ? 1 : 0;
    }
    facts.iterations = model_.log().iterations().size();
    facts.unfinishedJobs = store->jobs.unfinished;
    facts.cleanups = cleanups;
    facts.known = outputsKnown_;
    facts.visible = store->workspace.current == shell::WorkspaceId::Create;
    facts.show = store->show.active || store->show.performanceMode;
    if (!resultsPoll_.due(facts, now)) {
        return;
    }
    if (const session::Gate g = store->availability.gate(session::tool::output_list); !g.enabled()) {
        outputsKnown_ = true;
        outputsError_ = g.reason.empty() ? std::string("Results are not available") : g.reason;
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
    spec.onDone = [this, generation, folder = store->session.project.folder](const api::CallResult& r) {
        outputsPending_ = false;
        if (store == nullptr || store->session.generation != generation || store->session.project.folder != folder) {
            outputsKnown_ = false; // another project, or its folder has another name: ask again
            return;
        }
        outputsKnown_ = true;
        if (r.success) {
            outputs_ = r.result;
            ++outputsRevision_;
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
    const float headerH = kit::metrics().pageButton + kit::metrics().pageBarPad * 2.0f + 1.0f;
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
    // The header keeps to its content, as it was last drawn: the bar, and the limit's notice under it while an iteration is
    // paused.
    const LimitBanner banner = limitBannerFor(
        currentPause(), accounts ? accounts() : std::vector<AccountChoice>{}, store != nullptr && store->show.active,
        [](double at) { return resetText(at, std::chrono::system_clock::now()); });
    const float want = headerH_ > 0.0f ? headerH_ : kit::metrics().pageButton + kit::metrics().pageBarPad * 2.0f + 1.0f;
    if (ImGuiDockNode* h = ImGui::DockBuilderGetNode(headerNode_); h != nullptr && std::abs(h->Size.y - want) > 1.0f) {
        ImGui::DockBuilderSetNodeSize(headerNode_, ImVec2(h->Size.x, want));
    }
    drawHeader(banner);
    drawThreadRegion();
    drawResults();
    if (detailsOpen_) {
        drawDetails(dockspace);
    }
}

// ---- the header --------------------------------------------------------------------------------------------------

void CreateWorkspace::drawHeader(const LimitBanner& banner) {
    if (!beginRegion(kHeaderWindow, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse, true)) {
        ImGui::End();
        return;
    }
    const ComposerFacts facts = composerFacts();
    HeaderFacts hf;
    hf.hasPlane = facts.hasPlane;
    hf.configured = facts.configured;
    hf.unconfiguredReason = plane != nullptr ? plane->unconfiguredReason() : std::string{};
    hf.projectOpen = facts.projectOpen;
    hf.newest = model_.log().newest();
    hf.pause = currentPause();
    hf.accountLabel = [this](const std::string& id) { return accountLabel(id); };
    HeaderKey key{threadStamp(), hf.hasPlane, hf.configured, hf.projectOpen, hf.pause.has_value(), hf.unconfiguredReason,
                  hf.pause ? accountLabel(hf.pause->account) : std::string{}};
    if (headerBuilds_ == 0 || !(key == headerKey_)) {
        headerKey_ = std::move(key);
        header_ = headerFor(hf);
        ++headerBuilds_;
    }
    const HeaderState& h = header_;

    std::string line = h.activity;
    if (!h.agents.empty()) {
        line += (line.empty() ? "" : "   ") + h.agents;
    }
    // Reject and Approve only while a plan waits. Stop is the message box's.
    const Iteration* it = model_.log().newest();
    const bool current = h.decision && plane != nullptr && it != nullptr && it->task != nullptr && it->task == plane->currentTask();
    const session::Gate decide = !h.decision || plane == nullptr ? session::Gate{session::GateState::Hidden, {}, {}}
                                 : current                       ? session::Gate::ok()
                                                                 : session::Gate{session::GateState::Disabled, "This plan is no longer the one being decided", {}};
    const kit::PageAction actions[] = {
        {.label = "Reject", .gate = decide},
        {.label = "Approve", .kind = kit::ButtonKind::Primary, .gate = decide},
        {.label = "Details", .kind = kit::ButtonKind::Quiet, .icon = kit::icon::kDetails, .tooltip = "What changed, the steps and the usage", .on = detailsOpen_},
    };
    switch (kit::pageBar("##create-bar", h.chip, line, actions, colourFor(h.role))) {
    case 0:
        (void)plane->rejectCurrentTask();
        status_ = "Rejected; nothing was changed";
        break;
    case 1: status_ = plane->approveCurrentTask() ? "Approved and applied" : "Could not apply the plan"; break;
    case 2:
        if (commands != nullptr) {
            (void)commands->invoke(cmd::kToggleDetails, gates ? gates() : shell::GateContext{});
        } else {
            toggleDetails();
        }
        break;
    default: break;
    }
    if (banner.shown) {
        drawBanner(banner);
    }
    headerH_ = ImGui::GetCursorScreenPos().y - ImGui::GetWindowPos().y + (banner.shown ? kit::metrics().cardGap : 0.0f);
    ImGui::End();
}

void CreateWorkspace::drawBanner(const LimitBanner& b) {
    std::string text = b.title;
    if (!b.detail.empty()) {
        text += (text.ends_with('.') ? " " : ". ") + b.detail;
    }
    std::vector<std::string> switches; // the labels' words, kept while they are drawn
    std::vector<kit::PageAction> actions;
    std::vector<std::function<void()>> does;
    const auto add = [&](const char* label, std::function<void()> run, kit::ButtonKind kind = kit::ButtonKind::Normal, session::Gate gate = session::Gate::ok()) {
        actions.push_back({.label = label, .kind = kind, .gate = std::move(gate)});
        does.push_back(std::move(run));
    };
    if (b.stopOnly) {
        text += (text.ends_with('.') ? " " : ". ") + std::string("A show is running: Stop keeps what is on screen.");
        add("Stop", [this] { stopPaused(true); });
    } else {
        if (b.switchTo.empty() && !b.switchReason.empty()) {
            text += (text.ends_with('.') ? " " : ". ") + b.switchReason + ".";
        }
        for (const AccountChoice& a : b.switchTo) {
            switches.push_back(fmt::format("Switch to {} and resume###switch-{}", a.label, a.id));
        }
        for (std::size_t i = 0; i < b.switchTo.size(); ++i) {
            add(switches[i].c_str(), [this, id = b.switchTo[i].id] { switchAndResume(id); }, kit::ButtonKind::Primary);
        }
        if (b.signIn) {
            add("Sign in again", [this] { if (openSettings) { openSettings(); } }, kit::ButtonKind::Primary);
        }
        if (b.resume) {
            add("Resume", [this] { resumePaused(); }, kit::ButtonKind::Normal,
                b.resumeEnabled ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "It cannot resume yet", {}});
        }
        if (b.stopKeep) {
            add("Stop and keep changes", [this] { stopPaused(true); });
        }
        if (b.stopUndo) {
            add("Stop and undo the iteration", [this] { stopPaused(false); }, kit::ButtonKind::Normal,
                b.undoEnabled ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "There is nothing to undo", {}});
        }
    }
    if (const int hit = kit::pageNotice("##paused", kit::Tone::Warning, text, actions); hit >= 0) {
        does[static_cast<std::size_t>(hit)]();
    }
}

// ---- the thread --------------------------------------------------------------------------------------------------

void CreateWorkspace::drawThreadRegion() {
    if (!beginRegion(kThreadWindow, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        ImGui::End();
        return;
    }
    const ComposerFacts facts = composerFacts();
    stepMax_ = ImGui::GetContentRegionAvail().y * 0.7f;
    // The message box keeps to the bottom: its text's height now, and all that is round it as last drawn.
    const float composerH = composerRest_ + composerTextHeight() + ImGui::GetStyle().ItemSpacing.y * 2.0f;
    // The open notes sit above the message box: the list grows with each note up to a third of the column (at most 240 pt),
    // then scrolls, and the conversation keeps the rest.
    const float availH = ImGui::GetContentRegionAvail().y;
    const float notesH = notes_.listHeight(std::min(240.0f, std::max(90.0f, availH * 0.33f)));
    const float threadH = std::max(60.0f, availH - composerH - notesH);
    const bool empty = model_.log().iterations().empty() && model_.waiting().empty();
    if (!facts.configured && facts.step == AssistantStep::None && empty) {
        if (quietChild("thread", ImVec2(0.0f, threadH), ImGuiChildFlags_None)) {
            drawNotConfigured(false);
        }
        ImGui::EndChild();
    } else if (empty) {
        if (quietChild("thread", ImVec2(0.0f, threadH), ImGuiChildFlags_None)) {
            kit::emptyState(kit::icon::kCreate, "Describe the world you want",
                            "It looks at the project, makes the change and answers here. Its pictures appear on the right.");
            const float w = std::min(ImGui::GetContentRegionAvail().x - 32.0f, 440.0f);
            const float left = std::max(0.0f, (ImGui::GetContentRegionAvail().x - w) * 0.5f);
            const float h = 38.0f;
            ImGui::Dummy(ImVec2(0.0f, 8.0f));
            for (std::string_view e : kExamples) {
                ImGui::SetCursorPosX(left);
                const ImVec2 at = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton(std::string(e).c_str(), ImVec2(w, h), ImGuiButtonFlags_EnableNav)) {
                    draft_ = e;
                    focusComposer_ = true;
                }
                const Palette& p = palette();
                const bool hot = ImGui::IsItemHovered();
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(at, ImVec2(at.x + w, at.y + h), hot ? p.raised : p.card, kit::metrics().radiusCard);
                dl->AddRect(at, ImVec2(at.x + w, at.y + h), p.line, kit::metrics().radiusCard);
                kit::textAt(dl, at.x + 13.0f, at.y + h * 0.5f, kit::ellipsize(e, w - 48.0f, textWidth), p.text);
                kit::markAt(dl, ImVec2(at.x + w - 21.0f, at.y + h * 0.5f), kit::icon::kUse, hot ? p.text : p.textMuted);
                ImGui::Dummy(ImVec2(0.0f, 0.0f));
            }
        }
        ImGui::EndChild();
    } else {
        drawThread(threadH);
    }
    notes_.drawList(notesH);
    const float composerTop = ImGui::GetCursorPosY();
    const float textH = composerTextHeight();
    drawComposer();
    composerRest_ = ImGui::GetCursorPosY() - composerTop - textH;
    ImGui::End();
}

ThreadStamp CreateWorkspace::threadStamp() const {
    ThreadStamp stamp;
    stamp.log = model_.log().revision();
    stamp.tasks = ai::AgentTask::changes();
    stamp.notes = model_.notes().revision();
    for (const auto& [id, lines] : notices_) {
        stamp.notices += lines.size();
    }
    stamp.second = liveSecond(model_.log());
    return stamp;
}

std::vector<ThreadRow> CreateWorkspace::threadRows() const {
    ThreadInputs in;
    in.log = &model_.log();
    in.waiting = &model_.waiting();
    in.notices = &notices_;
    in.notes = &model_.notes().all();
    in.accountLabel = [this](const std::string& id) { return accountLabel(id); };
    return buildThread(in);
}

void CreateWorkspace::drawThread(float height) {
    ThreadInputs in;
    in.log = &model_.log();
    in.waiting = &model_.waiting();
    in.notices = &notices_;
    in.notes = &model_.notes().all();
    in.accountLabel = [this](const std::string& id) { return accountLabel(id); };
    const std::vector<ThreadRow>& rows = threadCache_.get(in, threadStamp());
    if (rowHeightsFor_ != threadCache_.builds()) {
        rowHeightsFor_ = threadCache_.builds();
        rowHeights_.clear();
        rowHeights_.reserve(rows.size());
        for (const ThreadRow& r : rows) {
            rowHeights_.push_back(&heights_[r.key]); // a map's entries stay where they are
        }
    }

    if (!quietChild("thread", ImVec2(0.0f, height), ImGuiChildFlags_None)) {
        ImGui::EndChild();
        return;
    }
    refreshResultNames();
    drawnLinks_.clear();
    const float width = ImGui::GetContentRegionAvail().x;
    const bool follow = threadFollows(ImGui::GetScrollY(), ImGui::GetScrollMaxY(), followThread_);
    // Heights: the measured one at this width, else an estimate from the text (replaced once the row is drawn).
    std::vector<float> h(rows.size());
    const float line = ImGui::GetTextLineHeightWithSpacing();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        Height& e = *rowHeights_[i];
        if (e.height <= 0.0f || (!e.measured && e.width != width)) { // a measured row keeps its height across a width change (rowLayoutHeight)
            const float textW = std::max(40.0f, width - RowCard::kPad * 2.0f);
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
            case ThreadRowKind::Delegation: est = kRowHead; break;
            default: est = text + line + 16.0f; break;
            }
            e = Height{width, est, false};
        }
        h[i] = e.height;
    }
    // Rhythm (polish audit R3): an iteration's header is a section gap below what came before and a group gap above its
    // own rows, so it groups with the rows it heads; rows inside an iteration are a group gap apart. Each row's gap goes
    // in front of it, so the virtual list sees one height per row.
    std::vector<float> lead(rows.size(), 0.0f);
    std::vector<float> span(rows.size(), 0.0f);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        lead[i] = i == 0 ? 0.0f : rows[i].kind == ThreadRowKind::Section ? kit::metrics().gapSection : kit::metrics().cardGap;
        span[i] = lead[i] + h[i];
    }
    const float base = ImGui::GetCursorPosY();
    const RowWindow win = visibleRows(span, 0.0f, ImGui::GetScrollY() - base, ImGui::GetWindowHeight());
    float y = base + win.top;
    for (std::size_t i = win.first; i < win.last; ++i) {
        const float rowY = y + lead[i];
        ImGui::SetCursorPosY(rowY);
        ImGui::PushID(rows[i].key.c_str());
        drawRow(rows[i], width);
        ImGui::PopID();
        const float measured = std::max(1.0f, ImGui::GetCursorPosY() - rowY - ImGui::GetStyle().ItemSpacing.y);
        *rowHeights_[i] = Height{width, measured, true};
        y += span[i]; // this frame's layout keeps the heights it started with
    }
    ImGui::SetCursorPosY(base + win.total);
    ImGui::Dummy(ImVec2(width, 4.0f));
    // Pinned every frame, not only when a row appears: a reply grows in place, and a row measured taller than its
    // estimate moves the bottom a frame after it was first laid out.
    if (follow || rowsSeen_ == 0) {
        // To the end of whatever this frame laid out (the value is cut to it at the next frame): a row drawn taller than
        // it was estimated ends below the Dummy above, so scrolling to the Dummy stopped short of the end.
        ImGui::SetScrollY(1.0e9f);
    }
    followThread_ = false;
    rowsSeen_ = rows.size();
    threadScrollY_ = ImGui::GetScrollY();
    threadScrollMax_ = ImGui::GetScrollMaxY();
    ImGui::EndChild();
}

void CreateWorkspace::drawRow(const ThreadRow& row, float width) {
    const Palette& p = palette();
    const auto now = std::chrono::system_clock::now();
    switch (row.kind) {
    case ThreadRowKind::Section: {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetTextLineHeight() + 4.0f;
        if (ImGui::InvisibleButton("##section", ImVec2(width, h))) {
            selectedId_ = row.iteration;
            detailsOpen_ = true;
        }
        const bool hovered = ImGui::IsItemHovered();
        const Iteration* it = model_.log().find(row.iteration);
        const IterationStatus s = it != nullptr ? statusOf(*it) : IterationStatus::NoOutcome;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float midY = at.y + h * 0.5f;
        float x = at.x;
        {
            const kit::StrongScope strong;
            const std::string name = fmt::format("Iteration {}", row.n);
            kit::textAt(dl, x, midY, name, p.text);
            x += textWidth(name) + 8.0f;
        }
        if (s == IterationStatus::Working) {
            kit::busyGlyphAt(dl, ImVec2(x + 1.0f, at.y + 2.0f), colourFor(s));
        } else {
            kit::markAt(dl, ImVec2(x + 8.0f, midY), s == IterationStatus::Done ? kit::icon::kCheck : glyphFor(s), colourFor(s));
        }
        x += kMarkRoom;
        // Once it is done the mark says so, and the words how much it was (kept only while the run that made it is open).
        const int steps = it != nullptr && it->task ? static_cast<int>(it->task->toolCallsSoFar()) : 0;
        const std::string said = s == IterationStatus::Done && steps > 0 ? fmt::format("{} step{}", steps, steps == 1 ? "" : "s") : row.title;
        kit::textAt(dl, x, midY, said, p.textMuted);
        x += textWidth(said) + 10.0f;
        if (x < at.x + width) {
            dl->AddLine(ImVec2(x, midY), ImVec2(at.x + width, midY), hovered ? p.borderStrong : p.line);
        }
        if (hovered) {
            ImGui::SetTooltip("Iteration %d: show its steps and what it changed", row.n);
        }
        break;
    }
    case ThreadRowKind::Person:
    case ThreadRowKind::Orchestrator:
    case ThreadRowKind::Waiting: {
        const bool you = row.kind != ThreadRowKind::Orchestrator;
        const bool waits = row.kind == ThreadRowKind::Waiting;
        const RowCard card(width, you);
        std::string when = waits ? std::string("Waiting") : relativeTime(row.at, now);
        if (!waits && !row.state.empty()) {
            when = row.state + (when.empty() ? "" : ", ") + when;
        }
        rowHead(you ? kit::icon::kPerson : kit::icon::kCreate, you ? (waits ? p.waiting : p.textMuted) : p.agent,
                you ? "You" : "Orchestrator", when, row.at, card.inside());
        const float textW = card.inside();
        if (row.kind == ThreadRowKind::Orchestrator) {
            const Iteration* it = model_.log().find(row.iteration);
            const std::string whole = rowText(row);
            assistantText(row.key, row.text, textW, true, it != nullptr && statusOf(*it) == IterationStatus::Working,
                          &whole, p.text);
        } else {
            selectableText(row.key, row.text, textW, row.kind == ThreadRowKind::Waiting ? p.textMuted : p.text);
        }
        // The feedback sub-row: the notes sent with this message (C1). Nothing when there are none.
        if (row.kind == ThreadRowKind::Person && row.feedback > 0) {
            muted(fmt::format("{} note{} sent with it", row.feedback, row.feedback == 1 ? "" : "s"));
            for (std::size_t i = 0; i < row.feedbackLines.size(); ++i) {
                selectableText(fmt::format("{}/note{}", row.key, i), row.feedbackLines[i], textW, p.textMuted);
            }
        }
        // ADR-3271: the drawings sent with it, as the pictures they were drawn on, with the marks.
        if (row.kind == ThreadRowKind::Person && row.drawings > 0) {
            muted(fmt::format("{} drawing{} sent with it", row.drawings, row.drawings == 1 ? "" : "s"));
            const std::filesystem::path folder = store != nullptr ? std::filesystem::path(store->session.project.folder) : std::filesystem::path();
            for (const std::string& rel : row.feedbackImages) {
                const float maxW = std::min(280.0f, textW);
                kit::ImageCache::Image img;
                if (images != nullptr && !folder.empty()) {
                    img = images->get(folder / rel, rel);
                }
                if (img.ready() && img.sourceWidth > 0) {
                    const float w = std::min(maxW, static_cast<float>(img.sourceWidth));
                    const float h = w * static_cast<float>(img.sourceHeight) / static_cast<float>(img.sourceWidth);
                    ImGui::Image(static_cast<ImTextureID>(img.texture), ImVec2(w, h), ImVec2(img.u0, img.v0), ImVec2(img.u1, img.v1));
                } else {
                    ImGui::Dummy(ImVec2(maxW, maxW * 0.5625f));
                }
            }
        }
        break;
    }
    case ThreadRowKind::Error: {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (row.folded) {
            // A tool's failure: one line (the tool and the first line of what it said) that opens on a click.
            const bool open = expandAll_ || expanded_.contains(row.key);
            const ImVec2 head = ImGui::GetCursorScreenPos();
            if (ImGui::InvisibleButton("##error-fold", ImVec2(width, kRowHead))) {
                if (open) {
                    expanded_.erase(row.key);
                    expandAll_ = false;
                } else {
                    expanded_.insert(row.key);
                }
            }
            const float midY = head.y + kRowHead * 0.5f;
            const ImVec2 end(head.x + width, head.y + kRowHead);
            dl->AddRectFilled(head, end, ImGui::IsItemHovered() ? p.raised : p.card, kit::metrics().radiusCard);
            dl->AddRect(head, end, p.line, kit::metrics().radiusCard);
            kit::markAt(dl, ImVec2(head.x + RowCard::kPad + 8.0f, midY), kit::icon::kError, p.error, 15.0f);
            const float tx = head.x + RowCard::kPad + kMarkRoom;
            const std::string what = kit::ellipsize(row.title, std::max(1.0f, (end.x - RowCard::kPad - tx) * 0.5f), textWidth);
            kit::textAt(dl, tx, midY, what, p.text);
            const float fx = tx + textWidth(what) + 10.0f;
            kit::textAt(dl, fx, midY, kit::ellipsize(row.text.substr(0, row.text.find('\n')), std::max(1.0f, end.x - RowCard::kPad - fx), textWidth), p.textMuted);
            if (!open) {
                break;
            }
            ImGui::Dummy(ImVec2(0.0f, 0.0f));
        }
        const RowCard card(width);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        kit::markAt(dl, ImVec2(at.x + 8.0f, at.y + ImGui::GetTextLineHeight() * 0.5f), kit::icon::kError, p.error, 15.0f);
        ImGui::Indent(kMarkRoom);
        const float textW = card.inside() - kMarkRoom;
        const std::string whole = rowText(row);
        selectableText(row.key + "/m", row.text, textW, p.text, &whole);
        if (!row.recovery.empty()) {
            selectableText(row.key + "/r", row.recovery, textW, p.textMuted, &whole);
        }
        if (!row.title.empty()) {
            kit::MonoScope mono;
            selectableText(row.key + "/c", row.title, textW, p.textMuted, &whole);
        }
        ImGui::Unindent(kMarkRoom);
        break;
    }
    case ThreadRowKind::Decision: {
        // A closed decision: one muted line with its mark.
        const ImVec2 at = ImGui::GetCursorScreenPos();
        kit::markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + RowCard::kPad + 8.0f, at.y + ImGui::GetTextLineHeight() * 0.5f), kit::icon::kCheck, p.waiting);
        ImGui::SetCursorScreenPos(ImVec2(at.x + RowCard::kPad + kMarkRoom, at.y));
        selectableText(row.key, row.text, std::max(60.0f, width - RowCard::kPad * 2.0f - kMarkRoom), p.textMuted);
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
        // One tool call: how it went, what it did, what it touched.
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + RowCard::kPad);
        stepRow(row.failed ? kit::icon::kFailed : kit::icon::kCheck,
                row.failed ? p.error : row.running ? p.agent : row.undone ? p.textMuted : p.success, row.running && !row.failed, row.title,
                row.undone ? row.text + (row.text.empty() ? "" : ", ") + "rolled back" : row.text, row.undone ? p.textMuted : p.text,
                std::max(60.0f, width - RowCard::kPad * 2.0f));
        break;
    }
    case ThreadRowKind::Working: {
        // The orchestrator is working, and on what. The X in the message box stops it.
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + RowCard::kPad);
        stepRow("", p.agent, true, row.text, {}, p.textMuted, std::max(60.0f, width - RowCard::kPad * 2.0f));
        break;
    }
    case ThreadRowKind::Status: {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + RowCard::kPad);
        selectableText(row.key, row.text, std::max(60.0f, width - RowCard::kPad * 2.0f), p.textMuted);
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
    const float x0 = at.x;
    const float x1 = at.x + width;
    const float pad = RowCard::kPad;
    const float lineH = ImGui::GetTextLineHeightWithSpacing() + 3.0f;
    const ImU32 accent = agentColour(d.agent);
    if (expandAll_) {
        expanded_.insert(row.key);
    }
    const bool open = expanded_.contains(row.key);
    ImDrawListSplitter split;
    split.Split(dl, 2);
    split.SetCurrentChannel(dl, 1);

    // The head: a chevron, the agent, what was asked, how much it was and how it stands. A click opens or folds it, up to
    // the Details button at its end, so the two never share pixels.
    const kit::ButtonLook details{.kind = kit::ButtonKind::Quiet, .icon = kit::icon::kDetails, .tooltip = "This agent's steps", .wordless = true};
    const ImVec2 detailsSize = kit::buttonSize("Details", details);
    const float detailsX = x1 - 8.0f - detailsSize.x;
    if (ImGui::InvisibleButton("##toggle", ImVec2(std::max(40.0f, detailsX - 4.0f - x0), kRowHead))) {
        if (open) {
            expanded_.erase(row.key);
            expandAll_ = false;
        } else {
            expanded_.insert(row.key);
        }
    }
    const bool hovered = ImGui::IsItemHovered();
    const float midY = at.y + kRowHead * 0.5f;
    kit::markAt(dl, ImVec2(x0 + pad + 6.0f, midY), open ? kit::icon::kChevronDown : kit::icon::kChevronRight, hovered ? p.text : p.textMuted, 14.0f);
    float x = x0 + pad + kMarkRoom;
    {
        const float w = textWidth(d.chip) + 14.0f;
        dl->AddRectFilled(ImVec2(x, midY - 9.0f), ImVec2(x + w, midY + 9.0f), withAlpha(p.hover, 0.7f), 3.0f);
        kit::textAt(dl, x + 7.0f, midY, d.chip, accent);
        x += w + 9.0f;
    }
    const float stateX = detailsX - 4.0f - 16.0f;
    if (d.state == "working") {
        kit::busyGlyphAt(dl, ImVec2(stateX + 1.0f, midY - ImGui::GetTextLineHeight() * 0.5f), p.agent);
    } else {
        const bool held = d.state == "held";
        const bool done = d.state == "done";
        const bool failed = d.state == "failed";
        kit::markAt(dl, ImVec2(stateX + 8.0f, midY),
                    held ? kit::icon::kHeld : done ? kit::icon::kSuccess : failed ? kit::icon::kFailed : d.state == "rolledback" ? kit::icon::kUndo : kit::icon::kStop,
                    held ? p.held : done ? p.success : failed ? p.error : p.textMuted, 15.0f);
    }
    const std::string summary = kit::ellipsize(d.summary, std::max(1.0f, (stateX - 9.0f - x) * 0.55f), textWidth);
    const float summaryX = stateX - 9.0f - textWidth(summary);
    kit::textAt(dl, summaryX, midY, summary, p.textMuted);
    kit::textAt(dl, x, midY, kit::ellipsize(d.description, std::max(1.0f, summaryX - x - 12.0f), textWidth), p.text);
    if (hovered && (summary.size() != d.summary.size() || textWidth(d.description) > summaryX - x - 12.0f)) {
        ImGui::SetTooltip("%s\n%s", d.description.c_str(), d.summary.c_str());
    }
    ImGui::SetCursorScreenPos(ImVec2(detailsX, midY - detailsSize.y * 0.5f));
    if (kit::button("Details", details)) {
        selectedId_ = row.iteration;
        stepsFilter_ = d.agent;
        detailsOpen_ = true;
    }
    float y = at.y + kRowHead;
    if (open) {
        const float indent = x0 + pad + kMarkRoom;
        const float textW = std::max(60.0f, x1 - pad - indent);
        if (d.earlier > 0) {
            dl->AddText(ImVec2(indent, y), p.textMuted,
                        fmt::format("{} earlier step{}", d.earlier, d.earlier == 1 ? "" : "s").c_str());
            y += lineH;
        }
        for (const DelegationStep& s : d.steps) {
            ImGui::SetCursorScreenPos(ImVec2(indent, y));
            stepRow(s.failed ? kit::icon::kFailed : kit::icon::kCheck,
                    s.failed ? p.error : s.running ? p.agent : s.undone ? p.textMuted : p.success, s.running && !s.failed, s.title, s.target,
                    s.undone ? p.textMuted : p.text, textW);
            y += lineH;
        }
        for (const std::string& f : d.produced) {
            kit::markAt(dl, ImVec2(indent + 8.0f, y + ImGui::GetTextLineHeight() * 0.5f), kit::icon::kFile, p.textMuted);
            const float nameW = std::max(40.0f, textW - kMarkRoom);
            if (resultNames_.find(f) != nullptr) { // a result: its name, linked
                std::vector<kit::FlowBlock> blocks{{kit::FlowBlockKind::Paragraph, {{f, false, false}}}};
                linkResults(blocks, resultNames_);
                ImGui::SetCursorScreenPos(ImVec2(indent + kMarkRoom, y));
                const std::string job = kit::textFlow(row.key + "/+" + f, blocks, nameW, p.text, nullptr, &drawnLinks_);
                if (!job.empty()) {
                    showResult(job, ImGui::GetIO().KeyShift);
                }
                y = std::max(y + lineH, ImGui::GetItemRectMax().y);
                continue;
            }
            dl->AddText(ImVec2(indent + kMarkRoom, y), p.text, fitLine(f, nameW).c_str());
            y += lineH;
        }
        if (!d.closing.empty()) {
            ImGui::SetCursorScreenPos(ImVec2(indent, y + 2.0f));
            ImGui::BeginGroup();
            {
                kit::StrongScope strong;
                ImGui::PushStyleColor(ImGuiCol_Text, accent);
                ImGui::TextUnformatted(agentAuthor(d.agent).c_str());
                ImGui::PopStyleColor();
            }
            assistantText(row.key + "/c", d.closing, textW, false, d.state == "working", nullptr, p.text);
            ImGui::EndGroup();
            y = ImGui::GetItemRectMax().y;
        } else if (d.steps.empty() && d.produced.empty() && d.earlier == 0) {
            dl->AddText(ImVec2(indent, y), p.textMuted, "The steps of an earlier run are not kept.");
            y += lineH;
        }
    }
    const float bottomY = y + (open ? 8.0f : 0.0f);
    split.SetCurrentChannel(dl, 0);
    dl->AddRectFilled(ImVec2(x0, at.y), ImVec2(x1, bottomY), p.card, kit::metrics().radiusCard);
    if (hovered) {
        dl->AddRectFilled(ImVec2(x0, at.y), ImVec2(x1, at.y + kRowHead), p.raised, kit::metrics().radiusCard);
    }
    dl->AddRect(ImVec2(x0, at.y), ImVec2(x1, bottomY), p.line, kit::metrics().radiusCard);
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
    const RowCard card(width);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    kit::markAt(card.list, ImVec2(at.x + 8.0f, at.y + ImGui::GetTextLineHeight() * 0.5f), c.hasDecision() ? kit::icon::kAsk : kit::icon::kHeld,
                c.kind == HeldKind::Show ? p.held : p.waiting, 16.0f);
    ImGui::Indent(kMarkRoom);
    const float full = std::max(60.0f, card.inside() - kMarkRoom);
    heading(c.title);
    assistantText(row.key + "/p", c.prompt, full, false, false, nullptr, p.text);
    if (!c.detail.empty()) {
        assistantText(row.key + "/d", c.detail, full, false, false, nullptr, p.textMuted);
    }
    if (!c.note.empty()) {
        selectableText(row.key + "/n", c.note, full, p.warning);
    }
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    const float right = ImGui::GetCursorScreenPos().x + full;
    bool first = true;
    const auto button = [&](const std::string& label, kit::ButtonKind kind) {
        const kit::ButtonLook look{.kind = kind, .size = kit::ButtonSize::Page};
        flowButton(label.c_str(), look, right, first);
        first = false;
        return kit::button(label.c_str(), look);
    };
    const std::string decisionId = c.decisionId;
    if (c.hasDecision()) {
        // The one that goes on comes first and is the main one. Red only where the answer throws the person's own work away.
        // The engine's default, which changes nothing, is a plain button after them.
        std::vector<const HeldOption*> order;
        for (const bool safe : {false, true}) {
            for (const HeldOption& o : c.options) {
                if (o.isDefault == safe) {
                    order.push_back(&o);
                }
            }
        }
        bool main = false;
        for (const HeldOption* o : order) {
            const bool goesOn = !main && !o->dataLoss && !o->isDefault;
            main = main || goesOn;
            ImGui::PushID(o->id.c_str());
            if (button(o->label, o->dataLoss ? kit::ButtonKind::Danger : goesOn ? kit::ButtonKind::Primary : kit::ButtonKind::Normal)) {
                answerDecision(decisionId, o->id);
            }
            ImGui::PopID();
        }
    } else if (c.canResume && button(c.resumeLabel, kit::ButtonKind::Primary)) {
        resumeHeld();
    }
    // Stopping is always there, quieter.
    ImGui::PushID("stop");
    if (button(c.stopKeepLabel, kit::ButtonKind::Quiet)) {
        stopHeld(true);
    }
    if (button(c.stopUndoLabel, kit::ButtonKind::Quiet)) {
        stopHeld(false);
    }
    ImGui::PopID();
    ImGui::Unindent(kMarkRoom);
}

// ---- the composer ------------------------------------------------------------------------------------------------

void CreateWorkspace::drawNotConfigured(bool compact) {
    const std::string reason = plane == nullptr ? std::string("This build has no assistant.")
                                                : plane->unconfiguredReason();
    if (compact) {
        ImGui::AlignTextToFramePadding(); // R1: the text sits on the Open Settings button's baseline
        ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
        ImGui::TextUnformatted(kit::icon::kAgent);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextUnformatted("Sign in to a Claude account to send messages.");
        if (plane != nullptr) {
            ImGui::SameLine();
            if (kit::button("Open Settings", {.kind = kit::ButtonKind::Primary, .size = kit::ButtonSize::Page}) && openSettings) {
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
                    "at a time. It runs Claude Code on your own Claude account: sign in under Settings > Assistant; "
                    "nothing is sent until you do. You can still edit by hand in Inspect and Advanced.");
    const float w = 200.0f;
    ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetWindowWidth() - w) * 0.5f));
    if (plane != nullptr) {
        if (kit::button("Open Settings", {.kind = kit::ButtonKind::Primary, .size = kit::ButtonSize::Page, .width = w}) && openSettings) {
            openSettings();
        }
    }
    if (!reason.empty()) {
        const float rw = std::min(ImGui::CalcTextSize(reason.c_str()).x, ImGui::GetContentRegionAvail().x);
        ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetWindowWidth() - rw) * 0.5f));
        muted(reason, true);
    }
}

void CreateWorkspace::drawAssistantStep(const ComposerFacts& facts) {
    const auto choose = [this](ai::AssistantKind kind) { status_ = chooseAssistant ? chooseAssistant(kind) : std::string{}; };
    const auto title = [](const char* text) {
        ImGui::PushTextWrapPos(0.0f);
        kit::strong(text);
        ImGui::PopTextWrapPos();
    };
    const float h = stepH_ > 0.0f ? std::min(stepH_, stepMax_) : ImGui::GetTextLineHeight() * 8.0f;
    if (quietChild("assistant-step", ImVec2(0.0f, h), ImGuiChildFlags_None)) {
        switch (facts.step) {
        case AssistantStep::Choose:
            title("Which assistant do you want to use?");
            ImGui::TextWrapped("Claude runs on your Claude account, Gemini on your Google account. You can change this in Settings.");
            if (kit::button("Use Claude", {.size = kit::ButtonSize::Page})) {
                choose(ai::AssistantKind::Claude);
            }
            ImGui::SameLine();
            if (kit::button("Use Gemini", {.size = kit::ButtonSize::Page})) {
                choose(ai::AssistantKind::Gemini);
            }
            break;
        case AssistantStep::SetUp:
            title("Gemini is not ready");
            ImGui::TextWrapped("%s", facts.about.problem.c_str());
            if (kit::button("Sign in", {.kind = kit::ButtonKind::Primary, .size = kit::ButtonSize::Page},
                            facts.about.canSignIn ? session::Gate::ok() : session::Gate{session::GateState::Disabled, facts.about.problem, {}}) &&
                signInGemini) {
                signInGemini();
            }
            ImGui::SameLine();
            if (kit::button("Open Settings", {.size = kit::ButtonSize::Page}) && openSettings) {
                openSettings();
            }
            break;
        case AssistantStep::None: break;
        }
        if (facts.step == AssistantStep::SetUp && facts.about.claudeToo) {
            ImGui::SameLine();
            if (kit::button("Use Claude instead", {.size = kit::ButtonSize::Page})) {
                choose(ai::AssistantKind::Claude);
            }
        }
        if (!status_.empty()) {
            muted(status_, true);
        }
        stepH_ = ImGui::GetCursorPosY() + ImGui::GetStyle().ItemSpacing.y;
    }
    ImGui::EndChild();
}

float CreateWorkspace::composerTextHeight(bool most) const {
    const float words = most ? 1.0e6f : draft_.empty() ? 0.0f : draftTextH_;
    return composerBoxHeight(words, ImGui::GetTextLineHeight(), composerTextPad(), ImGui::GetWindowHeight());
}

void CreateWorkspace::drawComposer() {
    const ComposerFacts facts = composerFacts();
    const Palette& p = palette();
    ImGui::Dummy(ImVec2(0.0f, kit::metrics().itemSpacingY));
    if (facts.step != AssistantStep::None || !facts.configured) {
        const NoticeBox box;
        if (facts.step != AssistantStep::None) {
            drawAssistantStep(facts);
        } else {
            drawNotConfigured(true);
        }
        return;
    }
    const kit::Metrics& m = kit::metrics();
    if (facts.taskRunning) {
        weeklyPrompt_.clear(); // an iteration is running: whatever was held back no longer matters
    }
    {
        if (facts.waiting > 0) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.waiting);
            ImGui::TextUnformatted(fmt::format("{} message{} waiting for the orchestrator", facts.waiting,
                                               facts.waiting == 1 ? "" : "s")
                                       .c_str());
            ImGui::PopStyleColor();
        }
        if (!weeklyPrompt_.empty()) {
            drawWeeklyGuard();
        }
        drawAccessLine();
    }
    pollUnpacking();
    const shell::GateContext ctx = gates ? gates() : shell::GateContext{};
    // One field with everything in it. The controls keep to its bottom row, in fixed places: Attach at the left; at the right
    // the X that stops the whole request, Send, and the scroll bar's gutter, reserved whether or not there is a bar. Send is
    // enabled when there is something to send, the X while any agent of the request works; sending then delivers the words
    // into it.
    const float control = m.fieldControl;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float textH = composerTextHeight();
    const std::vector<Pill> pills = attachmentPills(width - kFieldPad * 2.0f - kFieldGap);
    const float pillsH = pills.empty() ? 0.0f : pills.back().at.y + kPillHeight + kFieldGap;
    const ImRect field(at, ImVec2(at.x + width, at.y + kFieldPad * 2.0f + pillsH + textH));
    const ImVec2 row(at.x + kFieldPad, field.Max.y - kFieldPad - control); // the bottom row's left and top
    float sendW = 0.0f;
    {
        const kit::StrongScope strong;
        sendW = ImGui::CalcTextSize("Send").x + 28.0f;
    }
    const float sendX = field.Max.x - kFieldGutter - sendW;
    const float stopX = sendX - kFieldGap - control;
    const float textX = row.x + control;
    const ImRect text(ImVec2(textX, at.y + kFieldPad + pillsH),
                      ImVec2(std::max(textX + 40.0f, stopX - kFieldGap), field.Max.y - kFieldPad));
    const ImGuiID textId = ImGui::GetID("##message");
    ImGui::GetWindowDrawList()->AddRectFilled(field.Min, field.Max, p.raised, m.radiusField);
    drawAttachments(ImVec2(at.x + kFieldPad, at.y + kFieldPad), pills);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, m.radiusFieldControl);
    // Attach files: a model or sound joins the project; the rest is kept in its references/ (notes and results: later).
    const session::Gate attachGate = canAttach() ? session::Gate::ok()
                                                 : session::Gate{session::GateState::Disabled, "Save the project first", {}};
    ImGui::SetCursorScreenPos(row);
    if (kit::iconButton("Attach", kit::icon::kAttach, "Attach files", attachGate, p.textMuted, ImVec2(control, control)) &&
        pickFiles) {
        pickFiles([this](std::vector<std::string> chosen) { (void)attachFiles(chosen); });
    }
    // A note entered with Enter hands the keyboard to the message box, so the next Enter sends. Only once that Enter is up:
    // a held key repeats, and one press does one thing.
    if (const int at = notes_.enteredAt(); at != noteEnterSeen_) {
        noteEnterSeen_ = at;
        noteFocus_ = at >= ImGui::GetFrameCount() - 1;
    }
    if (notes_.composing()) {
        noteFocus_ = false; // the next note's field is open: the keyboard is its
    } else if (noteFocus_ && !ImGui::IsKeyDown(ImGuiKey_Enter) && !ImGui::IsKeyDown(ImGuiKey_KeypadEnter)) {
        noteFocus_ = false;
        focusComposer_ = true;
        cursorToEnd_ = true;
    }
    // A field being typed in keeps its own copy of the words, and would write it back over a change made here: it is told
    // to read them again.
    if (endEdit_ || !menuPaste_.empty()) {
        if (!menuPaste_.empty()) {
            draft_ += menuPaste_;
            menuPaste_.clear();
            focusComposer_ = true;
            cursorToEnd_ = true;
        }
        if (ImGuiInputTextState* typing = ImGui::GetInputTextState(textId)) {
            typing->ReloadUserBufAndMoveToEnd();
        }
        endEdit_ = false;
    }
    // Enter sends; Shift+Enter (and Ctrl+Enter) insert a new line. Enter validates the field, which then drops its
    // focus, so it is given back to keep typing.
    struct Box {
        std::string* text;
        bool* toEnd;
    } box{&draft_, &cursorToEnd_};
    // ADR-3423: Cmd+V with a picture on the clipboard. Looked at before the field reads the key: when the picture is taken,
    // the key is locked away from the field, which would otherwise paste the address a browser puts beside it.
    if (pictureKeyHeld_ && !ImGui::IsKeyDown(ImGuiKey_V)) {
        pictureKeyHeld_ = false;
    }
    if (!pictureKeyHeld_ && ImGui::GetActiveID() == textId &&
        ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V)) { // Ctrl is Cmd here (ConfigMacOSXBehaviors)
        pictureKeyHeld_ = pasteAttachment();
    }
    if (pictureKeyHeld_) {
        ImGui::SetKeyOwner(ImGuiKey_V, ImGui::GetID("##message-paste"), ImGuiInputFlags_LockThisFrame);
    }
    // The words' own scroll bar has no width. This one stands in for it at the field's edge under the same id, so the field
    // takes a drag on it as its own and keeps the keyboard.
    ImGuiWindow* words = ImGui::FindWindowByName(
        fmt::format("{}/##message_{:08X}", ImGui::GetCurrentWindow()->Name, textId).c_str());
    bool scrolling = false;
    if (words != nullptr && words->ScrollMax.y > 0.0f) {
        const ImGuiID barId = ImGui::GetWindowScrollbarID(words, ImGuiAxis_Y);
        const auto visible = static_cast<ImS64>(words->SizeFull.y);
        auto scroll = static_cast<ImS64>(words->Scroll.y);
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, withAlpha(p.text, 0.06f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, withAlpha(p.text, 0.35f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, withAlpha(p.text, 0.45f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, withAlpha(p.text, 0.55f));
        const ImRect bar(ImVec2(field.Max.x - kFieldGutter + 2.0f, field.Min.y + kFieldPad),
                         ImVec2(field.Max.x - 2.0f, field.Max.y - kFieldPad));
        if (ImGui::ScrollbarEx(bar, barId, ImGuiAxis_Y, &scroll, visible, visible + static_cast<ImS64>(words->ScrollMax.y),
                               ImDrawFlags_RoundCornersAll)) {
            words->Scroll.y = static_cast<float>(scroll);
        }
        ImGui::PopStyleColor(4);
        scrolling = ImGui::GetActiveID() == barId;
        // The wheel over the rest of the field moves the words too; over the words they do it themselves.
        const float wheel = ImGui::GetIO().MouseWheel;
        if (wheel != 0.0f && ImGui::IsWindowHovered() && field.Contains(ImGui::GetIO().MousePos)) {
            words->Scroll.y = std::clamp(words->Scroll.y - wheel * ImGui::GetTextLineHeight() * 5.0f, 0.0f, words->ScrollMax.y);
        }
    }
    // The draft stays editable while an iteration runs (Send then delivers it) and during a show. In the frame a key is read
    // the words may take another line, and the field grows in the next: for that frame they get all the room there can be,
    // cut off at the field, so that nothing scrolls.
    const ImGuiIO& io = ImGui::GetIO();
    const bool mayGrow = ImGui::GetActiveID() == textId &&
                         (io.InputQueueCharacters.Size > 0 || io.KeySuper || io.KeyCtrl ||
                          ImGui::IsKeyDown(ImGuiKey_Enter) || ImGui::IsKeyDown(ImGuiKey_KeypadEnter));
    const float roomH = mayGrow ? composerTextHeight(true) : textH;
    ImGui::SetCursorScreenPos(text.Min);
    if (focusComposer_) {
        ImGui::SetKeyboardFocusHere();
        focusComposer_ = false;
    }
    ImGui::PushClipRect(text.Min, text.Max, true);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kTextPadX, composerTextPad()));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, withAlpha(p.raised, 0.0f));
    const bool entered = ImGui::InputTextMultiline(
        "##message", draft_.data(), draft_.capacity() + 1, ImVec2(text.GetWidth(), roomH),
        ImGuiInputTextFlags_AllowTabInput | ImGuiInputTextFlags_EnterReturnsTrue |
            ImGuiInputTextFlags_CtrlEnterForNewLine | ImGuiInputTextFlags_WordWrap | ImGuiInputTextFlags_CallbackResize |
            ImGuiInputTextFlags_CallbackAlways,
        [](ImGuiInputTextCallbackData* data) {
            if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) { // the draft grows with what is typed or pasted
                auto* text = static_cast<Box*>(data->UserData)->text;
                text->resize(static_cast<std::size_t>(data->BufTextLen));
                data->Buf = text->data();
            } else if (bool* toEnd = static_cast<Box*>(data->UserData)->toEnd; *toEnd) {
                data->CursorPos = data->SelectionStart = data->SelectionEnd = data->BufTextLen;
                *toEnd = false;
            }
            return 0;
        },
        &box);
    const bool typing = ImGui::IsItemActive();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
    ImGui::PopClipRect();
    if (words != nullptr && words->Active) {
        draftTextH_ = words->DC.CursorMaxPos.y - words->DC.CursorStartPos.y - composerTextPad() * 2.0f; // as it was laid out
    }
    if (entered && commands != nullptr) {
        (void)commands->invoke(cmd::kSend, ctx);
        focusComposer_ = true;
    }
    if (draft_.empty() && !typing) {
        ImGui::GetWindowDrawList()->AddText(ImVec2(text.Min.x + kTextPadX, text.Min.y + composerTextPad()), p.textMuted,
                                            "Message the orchestrator");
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
    if (commands != nullptr) {
        if (const shell::Command* c = commands->find(cmd::kStop)) {
            ImGui::SetCursorScreenPos(ImVec2(stopX, row.y));
            if (fieldButton(fmt::format("{}##composer-stop", kit::icon::kClose).c_str(), commands->gateOf(*c, ctx),
                            ImVec2(control, control), false, "Stop the current request")) {
                (void)commands->invoke(cmd::kStop, ctx);
            }
        }
        if (const shell::Command* c = commands->find(cmd::kSend)) {
            ImGui::SetCursorScreenPos(ImVec2(sendX, row.y));
            if (fieldButton("Send", commands->gateOf(*c, ctx), ImVec2(sendW, control), true,
                            "Enter sends, Shift+Enter adds a line")) {
                (void)commands->invoke(cmd::kSend, ctx);
            }
        }
    }
    ImGui::PopStyleVar();
    ImGui::GetWindowDrawList()->AddRect(field.Min, field.Max, typing || scrolling ? p.focus : p.border, m.radiusField);
    // Anywhere in the field that is not a control is the text's.
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsWindowHovered() && !ImGui::IsAnyItemHovered() &&
        field.Contains(io.MousePos)) {
        focusComposer_ = true;
    }
    ImGui::SetCursorScreenPos(ImVec2(at.x + kFieldPad + 3.0f, field.Max.y + m.itemSpacingY));
    drawComposerLine(facts);
}

// The line under the field: what just happened or why it waits, else whose assistant this is.
void CreateWorkspace::drawComposerLine(const ComposerFacts& facts) {
    const Palette& p = palette();
    std::string line;
    std::string whole;
    ImU32 colour = p.textMuted;
    if (!status_.empty()) {
        line = status_;
    } else if (facts.taskRunning && currentPause()) {
        line = "The iteration is paused. What you send now waits until it resumes or stops.";
    } else if (const std::string note = journalNote(model_.journalFacts()); !note.empty()) {
        line = note;
        colour = p.warning;
    } else if (plane->assistant() == ai::AssistantKind::Gemini) {
        const std::string model = ai::geminiModelName(plane->gemini().model);
        line = fmt::format("Google account \xc2\xb7 {}", model);
        whole = fmt::format("Antigravity CLI on your Google account, {}", model);
    } else if (const ai::ClaudeSetup setup = plane->claude(); !setup.account.empty()) {
        const std::string label = accountLabel(setup.account);
        const std::string& account = label.empty() ? setup.account : label;
        const std::string model = app::claude::agentModelName(setup.model);
        line = model.empty() ? account : fmt::format("{} \xc2\xb7 {}", account, model);
        whole = fmt::format("Claude Code on {}{}{}", account, model.empty() ? "" : ", ", model);
    }
    const std::string shown = kit::ellipsize(line, ImGui::GetContentRegionAvail().x, textWidth);
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::TextUnformatted(shown.c_str());
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered() && (!whole.empty() || shown != line)) {
        ImGui::SetTooltip("%s", whole.empty() ? line.c_str() : whole.c_str());
    }
}

// ---- the results -------------------------------------------------------------------------------------------------

namespace {
const kit::ButtonLook kResultsMore{.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::Page, .icon = kit::icon::kMore, .tooltip = "Review frames, notes and what the list shows", .wordless = true};
} // namespace

void CreateWorkspace::drawResultsMenu(const std::string& whyNoReview) {
    // ADR-2671: what is set once in a while, out of the way of the picture: the project's review frames, the notes'
    // view options and Time note. The panel's row keeps only what is used while looking.
    if (kit::button("More", kResultsMore)) {
        ImGui::OpenPopup("##results-menu");
    }
    if (!ImGui::BeginPopup("##results-menu")) {
        return;
    }
    const bool project = store != nullptr && store->session.projectOpen();
    bool on = model_.review().enabled();
    if (ImGui::MenuItem("Review frames", nullptr, &on, project)) {
        model_.append(model_.review().setEnabled(on, app::journalTime(std::chrono::system_clock::now())));
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Render a few fixed moments after each iteration, so iterations compare like for like.");
    }
    const Iteration* newest = model_.log().newestWork();
    const bool canRender = project && newest != nullptr && newest->outcome && newest->outcome->state == "completed" &&
                           model_.review().reviewOf(newest->id) == nullptr && !model_.review().busy();
    if (ImGui::MenuItem("Render review frames now", nullptr, false, canRender)) {
        model_.review().requestRender(newest->id);
    }
    if (!whyNoReview.empty()) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 280.0f);
        kit::caption(whyNoReview, true);
        ImGui::PopTextWrapPos();
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Time note", nullptr, false, project)) {
        notes_.beginTimeNote();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("A note on a moment of the timeline, at the playhead: type, then Enter.");
    }
    {
        // ADR-3271: the drawings on the picture shown (as the viewer's menu has it).
        const std::string& job = viewer_.shownJob();
        if (ImGui::MenuItem("Erase drawings", nullptr, false, !job.empty() && notes_.hasDrawings(job))) {
            notes_.eraseDrawings(job);
        }
    }
    ImGui::Separator();
    kit::caption("The list shows");
    for (ResultFilter f : {ResultFilter::Everything, ResultFilter::Stills, ResultFilter::Clips, ResultFilter::ThisIteration}) {
        if (ImGui::MenuItem(filterLabel(f), nullptr, f == filter_)) {
            filter_ = f;
        }
    }
    ImGui::EndPopup();
}

void CreateWorkspace::drawResults() {
    if (!beginRegion(kResultsWindow)) {
        ImGui::End();
        return;
    }
    // ADR-2671: ONE row above the picture: the title, the viewer's controls (mode, A and B while comparing, zoom) and
    // a menu for the rest. No instruction text: the picture teaches how to note, the controls carry tooltips.
    const bool project = store != nullptr && store->session.projectOpen();
    static const std::vector<ResultGroup> noGroups;
    const std::vector<ResultGroup>& everything =
        project && (client != nullptr || outputsFed_) && outputsKnown_ && !(!outputsError_.empty() && outputs_.is_null())
            ? resultGroups(ResultFilter::Everything)
            : noGroups;
    if (viewingFor_ != groupBuilds_ || everything.empty()) {
        viewingFor_ = everything.empty() ? ~std::uint64_t{0} : groupBuilds_;
        viewing_ = !pickable(everything).empty();
        if (project && outputsKnown_ && !everything.empty()) {
            // ADR-3271: undo steps for drawings on a result that is gone are no undo steps.
            std::set<std::string> jobs;
            for (const ResultGroup& g : everything) {
                for (const ResultCard& c : g.cards) {
                    if (c.present) {
                        jobs.insert(c.job);
                    }
                }
            }
            pruneDrawingUndo(&jobs);
        }
    }
    const bool viewing = viewing_;
    std::string why;
    if (const Iteration* newest = project ? model_.log().newestWork() : nullptr) {
        why = model_.review().whyNoReview(newest->id, ReviewDriver::factsOf(*store), model_.log());
    }
    // A region dragged narrow keeps the title and the menu on the first line and puts the viewer's controls under them.
    const bool oneLine = ImGui::GetContentRegionAvail().x >= 460.0f;
    const ImVec2 top = ImGui::GetCursorScreenPos();
    const float right = top.x + ImGui::GetContentRegionAvail().x;
    const ImVec2 moreSize = kit::buttonSize("More", kResultsMore);
    const float h = std::max(moreSize.y, kit::metrics().pageButton);
    ImGui::SetCursorScreenPos(ImVec2(right - moreSize.x, top.y + (h - moreSize.y) * 0.5f));
    drawResultsMenu(why);
    float titleW = 0.0f;
    {
        const kit::StrongScope strong;
        kit::textAt(ImGui::GetWindowDrawList(), top.x, top.y + h * 0.5f, "Results", palette().text);
        titleW = textWidth("Results");
    }
    ImGui::SetCursorScreenPos(viewing && oneLine ? ImVec2(top.x + titleW + 16.0f, top.y) : ImVec2(top.x, top.y + h + 8.0f));
    if (viewing) {
        viewer_.reserveRight = oneLine ? moreSize.x + 8.0f : 0.0f;
        viewer_.drawControls(everything);
        ImGui::SetCursorScreenPos(ImVec2(top.x, ImGui::GetCursorScreenPos().y + 4.0f));
    }

    if (!project) {
        kit::emptyState(kit::icon::kRender, "No project", "Open a project to see its results.");
        ImGui::End();
        return;
    }
    if (client == nullptr && !outputsFed_) {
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
    if (everything.empty()) {
        kit::emptyState(kit::icon::kRender, "No results yet",
                        "The pictures and clips of each iteration appear here, newest first.");
        ImGui::End();
        return;
    }
    const std::vector<ResultGroup>& groups = filter_ == ResultFilter::Everything ? everything : resultGroups(filter_);
    // C1: the result viewer over the rail (single, A|B wipe, side by side, flip), once there is a still to show. The
    // picture takes most of the region; the notes sit under it, then the rail.
    viewer_.images = viewerImages;
    viewer_.clipSink = clipSink;
    if (viewing) {
        const float avail = ImGui::GetContentRegionAvail().y;
        const float viewerH = std::clamp(avail * 0.66f, std::min(avail, 220.0f), std::max(220.0f, avail - 120.0f));
        viewer_.draw(everything, ImVec2(0.0f, viewerH));
        notes_.drawViewerField(viewer_);
        if (captureMode_ && viewer_.state().mode != *captureMode_ && !viewer_.state().b.empty()) {
            setMode(viewer_.state(), *captureMode_);
            captureMode_.reset();
        }
    }
    if (groups.empty()) {
        kit::gap(kit::Gap::Group);
        muted(fmt::format("There are no {} yet.", filter_ == ResultFilter::ThisIteration ? "results of this iteration" : filter_ == ResultFilter::Clips ? "clips" : "stills"));
        ImGui::SameLine(0.0f, kit::metrics().gapGroup);
        if (kit::button("Show everything")) {
            filter_ = ResultFilter::Everything;
        }
        ImGui::End();
        return;
    }
    kit::gap(kit::Gap::Group);
    thumbsNow_.clear();
    // The line round a chosen picture is outside it: the list has that much room on every side.
    const float ring = 4.0f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() - ring);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ring, ring));
    const bool cards = quietChild("cards", ImVec2(ImGui::GetContentRegionAvail().x + ring, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    if (cards) {
        if (resultsScrollReset_) {
            resultsScrollReset_ = false;
            ImGui::SetScrollY(0.0f);
        }
        resultsScrollY_ = ImGui::GetScrollY();
        const float avail = ImGui::GetContentRegionAvail().x;
        const float gap = kit::metrics().cardGap;
        const float minW = 170.0f;
        const int columns = std::max(1, static_cast<int>((avail + gap) / (minW + gap)));
        const float cardW = std::floor((avail - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns));
        bool first = true;
        for (const ResultGroup& g : groups) {
            if (!first) {
                ImGui::Dummy(ImVec2(0.0f, 10.0f));
            }
            std::string count = fmt::format("{} result{}", g.cards.size(), g.cards.size() == 1 ? "" : "s");
            if (first && filter_ != ResultFilter::Everything) {
                count += fmt::format(", {} only", filterLabel(filter_)); // a narrowed list says so where it is narrowed
            }
            groupLabel(g.title, count);
            first = false;
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            for (std::size_t i = 0; i < g.cards.size(); ++i) {
                if (i % static_cast<std::size_t>(columns) != 0) {
                    ImGui::SameLine(0.0f, gap);
                }
                ImGui::PushID(g.cards[i].job.c_str());
                drawCard(g.cards[i], cardW);
                if (!scrollToJob_.empty() && g.cards[i].job == scrollToJob_) {
                    const ImVec2 lo = ImGui::GetItemRectMin();
                    const ImVec2 hi = ImGui::GetItemRectMax();
                    if (lo.y < ImGui::GetWindowPos().y || hi.y > ImGui::GetWindowPos().y + ImGui::GetWindowHeight()) {
                        ImGui::SetScrollHereY(0.5f);
                    }
                    scrollToJob_.clear();
                }
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
    thumbsDrawn_ = thumbsNow_;
    ImGui::End();
}

void CreateWorkspace::refreshResultNames() {
    const bool listed = store != nullptr && store->session.projectOpen() && outputsKnown_ &&
                        (client != nullptr || outputsFed_) && !(!outputsError_.empty() && outputs_.is_null());
    if (!listed) {
        return; // not knowing what there is, nothing is called gone
    }
    const std::vector<ResultGroup>& groups = resultGroups(ResultFilter::Everything);
    if (namesFor_ == groupBuilds_) {
        return;
    }
    namesFor_ = groupBuilds_;
    for (const ResultGroup& g : groups) {
        for (const ResultCard& c : g.cards) {
            for (const std::string* file : {&c.image, &c.video}) {
                if (!file->empty()) {
                    seenFiles_.insert(*file);
                }
            }
            seenFiles_.insert(c.originals.begin(), c.originals.end());
        }
    }
    // What else is known to have been a result: a picture a note was made on, and the previews agents made.
    std::vector<std::string> known(seenFiles_.begin(), seenFiles_.end());
    for (const Note& n : model_.notes().all()) {
        if (!n.outputFile.empty()) {
            known.push_back(n.outputFile);
        }
    }
    for (const Iteration& it : model_.log().iterations()) {
        for (const DelegationView& d : delegationViews(it, model_.log().messages())) {
            for (const app::JournalProduced& p : d.produced) {
                const std::filesystem::path rel(p.path);
                if ((rel.extension() == ".png" || rel.extension() == ".mp4") && rel.parent_path().filename() == "preview") {
                    known.push_back(p.path);
                }
            }
        }
    }
    resultNames_ = ResultNames::build(groups, std::filesystem::path(store->session.project.folder), known, formerFolders_);
}

void CreateWorkspace::assistantText(const std::string& key, const std::string& text, float width, bool rich,
                                    bool partial, const std::string* whole, ImU32 colour) {
    if (text.empty()) {
        return;
    }
    LinkedText& l = linked_[key];
    const std::size_t h = std::hash<std::string>{}(text);
    if (l.text != h || l.names != resultNames_.revision() || l.partial != partial) {
        l.text = h;
        l.names = resultNames_.revision();
        l.partial = partial;
        const std::string marked = markResultLinks(text, resultNames_);
        l.blocks = rich ? flowBlocks(marked)
                        : std::vector<kit::FlowBlock>{{kit::FlowBlockKind::Paragraph, {{marked, false, false}}}};
        l.any = linkResults(l.blocks, resultNames_, partial);
    }
    // With a result named, Copy takes the text as it is shown.
    const std::string job =
        kit::textFlow(key, l.blocks, width, colour, l.any ? nullptr : whole, &drawnLinks_);
    if (!job.empty()) {
        showResult(job, ImGui::GetIO().KeyShift);
    }
}

void CreateWorkspace::showResult(const std::string& job, bool compare) {
    const std::vector<ResultGroup>& everything = resultGroups(ResultFilter::Everything);
    const ResultCard* card = findCard(everything, job);
    if (card == nullptr || !card->present) {
        return;
    }
    const auto viewable = pickable(everything);
    if (std::any_of(viewable.begin(), viewable.end(), [&](const ResultCard* c) { return c->job == job; })) {
        (compare ? pickB : pickA)(viewer_.state(), job);
    }
    if (filter_ != ResultFilter::Everything && findCard(resultGroups(filter_), job) == nullptr) {
        filter_ = ResultFilter::Everything;
    }
    scrollToJob_ = job;
}

const std::vector<ResultGroup>& CreateWorkspace::resultGroups(ResultFilter filter) const {
    const auto at = static_cast<std::size_t>(filter);
    watch_.poll(std::chrono::steady_clock::now());
    ResultsStamp stamp;
    stamp.log = model_.log().revision();
    stamp.tasks = ai::AgentTask::changes();
    stamp.outputs = outputsRevision_;
    stamp.journal = model_.journalWrites();
    stamp.disk = watch_.revision();
    for (const session::JobEntry& j : store->jobs.jobs) {
        stamp.jobs = stamp.jobs * 1099511628211ULL +
                     (std::hash<std::string>{}(j.job.id) ^ (std::hash<std::string>{}(j.source) << 1U));
    }
    stamp.minute = std::chrono::duration_cast<std::chrono::minutes>(std::chrono::system_clock::now().time_since_epoch()).count();
    if (groupsNow_[at] != nullptr && stamp == groupStamps_[at]) {
        return *groupsNow_[at];
    }
    std::map<std::string, std::string> sources;
    for (const session::JobEntry& j : store->jobs.jobs) {
        sources[j.job.id] = j.source;
    }
    // ADR-2420: the agents' own previews, in the project's `art/preview` folder, join their iteration's group.
    std::filesystem::path folder = model_.journalFile();
    for (int up = 0; up < 3 && !folder.empty(); ++up) {
        folder = folder.parent_path();
    }
    const std::vector<IterationWindow> windows = iterationWindows(model_.log());
    // The project's reference pictures (fetched images, boards) are cards too. Asked for first: for another project than
    // the last, this is where the watch lets go of the files it had.
    const std::vector<ResultCard> references = watch_.references(folder, windows);
    std::vector<ResultCard> agentCards = agentPreviewCards(
        model_.log(), folder, [this](const std::filesystem::path& f) { return watch_.exists(f); });
    agentCards.insert(agentCards.end(), references.begin(), references.end());
    const std::map<std::string, ResultAttachment> attached = model_.review().attachments();
    ResultGroupCache::Inputs in;
    in.outputsRevision = outputsRevision_;
    in.filter = filter;
    in.windows = &windows;
    in.sources = &sources;
    in.attached = &attached;
    in.agentCards = &agentCards;
    in.now = std::chrono::system_clock::now();
    groupsNow_[at] = &groupCaches_[at].get(in, [this] { return parseOutputs(outputs_); });
    groupStamps_[at] = stamp;
    ++groupBuilds_;
    return *groupsNow_[at];
}

void CreateWorkspace::drawCard(const ResultCard& card, float width) {
    drawResultCard(card, width, ResultCardEnv{images, &viewer_.state(), &notes_, &thumbsNow_, viewer_.reveal});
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
    const Palette& p = palette();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::GetStyleColorVec4(ImGuiCol_WindowBg)); // the page's ground
    const bool shown = ImGui::Begin(kDetailsWindow, nullptr, flags);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    if (!shown) {
        ImGui::End();
        return;
    }
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    const ImVec2 corner = ImGui::GetWindowPos();
    ImGui::GetWindowDrawList()->AddLine(corner, ImVec2(corner.x, corner.y + ImGui::GetWindowHeight()), p.borderStrong);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 10.0f));
    const bool open = quietChild("details-body", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    const Iteration* it = selected();
    if (open) {
        drawDetailsHead(it);
        if (it == nullptr) {
            muted("No iteration yet. Each message you send becomes one; its steps and what it changed are listed here.", true);
        } else {
            drawDetailsBody(*it);
        }
    }
    ImGui::EndChild();
    ImGui::End();
}

// Which iteration, how it went, and the X that closes the panel.
void CreateWorkspace::drawDetailsHead(const Iteration* it) {
    const Palette& p = palette();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float h = kit::metrics().pageButton;
    const float right = at.x + ImGui::GetContentRegionAvail().x;
    const float midY = at.y + h * 0.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float side = kit::metrics().valueAction;
    ImGui::SetCursorScreenPos(ImVec2(right - side, midY - side * 0.5f));
    if (kit::iconButton("Close", kit::icon::kClose, "Close", session::Gate::ok(), p.textMuted, ImVec2(side, side))) {
        detailsOpen_ = false;
    }
    float x = at.x;
    {
        const kit::StrongScope strong;
        const std::string title = it != nullptr ? fmt::format("Iteration {}", it->n) : std::string("Details");
        kit::textAt(dl, x, midY, title, p.text);
        x += textWidth(title) + 16.0f;
    }
    if (it != nullptr) {
        const IterationStatus s = statusOf(*it);
        std::string said(statusLabel(s, rolledBack(*it)));
        if (it->task) {
            const auto steps = it->task->toolCallsSoFar();
            said += fmt::format(", {} step{}, {}", steps, steps == 1 ? "" : "s", durationText(it->task->elapsedSeconds()));
        } else {
            said += ", " + relativeTime(it->at, std::chrono::system_clock::now());
        }
        const float end = right - side - 10.0f;
        said = kit::ellipsize(said, std::max(1.0f, end - x - kMarkRoom), textWidth);
        const float sx = end - textWidth(said);
        kit::textAt(dl, sx, midY, said, p.textMuted);
        if (s == IterationStatus::Working) {
            detailsBusyFrame_ = ImGui::GetFrameCount();
            kit::busyGlyphAt(dl, ImVec2(sx - kMarkRoom + 2.0f, midY - ImGui::GetTextLineHeight() * 0.5f), colourFor(s));
        } else {
            kit::markAt(dl, ImVec2(sx - kMarkRoom + 9.0f, midY), glyphFor(s), colourFor(s), 15.0f);
        }
    }
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy(ImVec2(1.0f, h));
}

void CreateWorkspace::drawDetailsBody(const Iteration& it) {
    selectableText("details/" + it.id, it.request, ImGui::GetContentRegionAvail().x, palette().text);
    if (edits != nullptr && it.task && it.task->finished() && edits->history().isUndone(it.task->outcome().editState)) {
        kit::cardNote(kit::Tone::Warning, "Undone. Edit > Redo brings it back.");
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    const std::optional<app::JournalOutcome> outcome = outcomeOf(it);
    std::string changes;
    if (outcome) {
        std::size_t n = outcome->changedTargets.size();
        if (outcome->affected.is_object()) {
            n = 0;
            for (const ChangeGroup& g : groupAffected(outcome->affected)) {
                n += g.rows.size();
            }
        }
        changes = std::to_string(n);
    }
    if (kit::beginCard({.id = "What changed", .title = "What changed", .state = {.text = changes}})) {
        drawChanges(it);
    }
    kit::endCard();
    if (kit::beginCard({.id = "Steps", .title = "Steps", .state = {.text = it.task ? std::to_string(it.task->toolCallsSoFar()) : std::string()}})) {
        drawSteps(it);
    }
    kit::endCard();
    const UsageSummary usage = usageOf(it);
    if (kit::beginCard({.id = "Usage", .title = "Usage", .state = {.text = usage.total}})) {
        drawUsage(usage);
    }
    kit::endCard();
    const shell::GateContext ctx = gates ? gates() : shell::GateContext{};
    if (commands != nullptr && &it == model_.log().newest()) {
        if (const shell::Command* c = commands->find(cmd::kUndoIteration); c != nullptr) {
            if (kit::button("Undo this iteration", {.size = kit::ButtonSize::Page, .icon = kit::icon::kUndo, .tooltip = "Cmd+Z"}, commands->gateOf(*c, ctx))) {
                (void)commands->invoke(cmd::kUndoIteration, ctx);
            }
        }
    }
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
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        for (std::size_t i = 0; i < chips.size(); ++i) {
            const AgentChip& c = chips[i];
            const std::string label = fmt::format("{}###changes-{}", c.label, c.role);
            const std::string count = std::to_string(c.count);
            const kit::ButtonLook look{.after = count.c_str(), .on = c.role == role};
            flowButton(label.c_str(), look, right, i == 0);
            if (kit::button(label.c_str(), look)) {
                changesFilter_ = c.role;
            }
        }
        groups = filterByAgent(groups, role);
        if (groups.empty()) {
            muted("Nothing changed.", true);
        }
        for (const ChangeGroup& g : groups) {
            if (!kit::cardPart(g.name.c_str(), g.name, {.text = g.summary}, g.rows.size() <= 8)) {
                continue;
            }
            ImGui::PushID(g.name.c_str());
            for (std::size_t i = 0; i < g.rows.size(); ++i) {
                const ChangeRow& r = g.rows[i];
                // The row's editor, by the pointer table (the same answer as Problems' Go to).
                edit::EditorTarget target;
                bool opens = false;
                if (openInInspect) {
                    if (const RowPointer rp = rowPointer(g, r, nodeIndex); !rp.empty()) {
                        target = edit::editorFor(rp.document, rp.pointer);
                        opens = target.known && target.workspace == edit::Workspace::Inspect && target.section != edit::Section::Assets;
                        if (opens && target.subject.empty() && target.subjectKind == edit::SubjectKind::Node) {
                            target.subject = r.node;
                        }
                    }
                }
                std::string detail = r.detail;
                if (tagged && !r.actors.empty()) {
                    detail += (detail.empty() ? "" : ", ") + actorWords(r.actors);
                }
                const kit::RowMark marks[] = {{.id = "Open", .glyph = kit::icon::kInspect, .tooltip = target.say.empty() ? "Open in Inspect" : target.say.c_str(),
                                               .gate = opens ? session::Gate::ok() : session::Gate{session::GateState::Hidden, {}, {}}}};
                // A row for an object selects it in Inspect; one for an object that is gone is muted and does nothing.
                const bool canSelect = selectable(r) && revealNode != nullptr;
                const std::string tip = detail.empty() ? r.label : r.label + "\n" + detail;
                ImGui::PushID(static_cast<int>(i));
                std::string name = r.label;
                if (const std::size_t arrow = name.find(" -> "); arrow != std::string::npos) {
                    name.replace(arrow, 4, " to ");
                }
                const int hit = kit::listRow(r.label.c_str(), {.name = name, .detail = detail, .first = i == 0, .tooltip = tip.c_str(),
                                                              .tone = r.gone ? kit::Tone::Muted : r.warning ? kit::Tone::Warning : kit::Tone::Plain}, marks);
                ImGui::PopID();
                if (hit == kit::kRowPressed && canSelect) {
                    revealNode(r.node);
                } else if (hit == 0) {
                    openInInspect(target);
                }
            }
            ImGui::PopID();
        }
    } else if (outcome->changedTargets.empty()) {
        muted(rolledBack(it) || s != IterationStatus::Done ? "Nothing is kept from this iteration."
                                                           : "No values changed.",
              true);
    } else {
        for (std::size_t i = 0; i < outcome->changedTargets.size(); ++i) {
            const std::string& target = outcome->changedTargets[i];
            ImGui::PushID(static_cast<int>(i));
            (void)kit::listRow("value", {.name = target, .first = i == 0, .tooltip = target.c_str()});
            ImGui::PopID();
        }
    }
}

UsageSummary CreateWorkspace::usageOf(const Iteration& it) const {
    // The numbers are the control plane's: live while the iteration runs, then the outcome's (journal or task).
    nlohmann::json by;
    WeeklyReading weekly{it.weeklyBefore, std::nullopt};
    double seconds = -1.0;
    const std::optional<app::JournalOutcome> outcome = outcomeOf(it);
    const bool gemini = it.assistant == ai::AssistantKind::Gemini;
    const bool inUse = model_.plane != nullptr && model_.plane->assistant() == it.assistant;
    const std::string orchestratorModel = !inUse ? std::string{} : gemini ? model_.plane->gemini().model : model_.plane->claude().model;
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
    return usageSummary(by, seconds, account, weekly, orchestratorModel,
                        inUse ? agentModelsOf(model_.plane) : std::map<std::string, std::string>{},
                        gemini ? "Antigravity CLI" : "Claude Code");
}

void CreateWorkspace::drawUsage(const UsageSummary& u) {
    const Palette& p = palette();
    if (!u.heading.empty()) {
        muted(u.heading, true);
    }
    if (!u.note.empty()) {
        muted(u.note, true);
    }
    if (!u.rows.empty() && ImGui::BeginTable("usage-rows", 4, ImGuiTableFlags_SizingStretchProp)) {
        for (const UsageRowText& r : u.rows) {
            ImGui::TableNextRow(ImGuiTableRowFlags_None, kit::metrics().fieldHeight);
            ImGui::TableNextColumn();
            std::string role = r.agent == "Orchestrator" ? std::string{} : r.agent;
            for (char& ch : role) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            ImGui::PushStyleColor(ImGuiCol_Text, agentColour(role));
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
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    for (std::size_t i = 0; i < chips.size(); ++i) {
        const StepFilterChip& c = chips[i];
        const std::string label = fmt::format("{}###steps-{}", c.label, c.role);
        const std::string count = std::to_string(c.count);
        const kit::ButtonLook look{.after = count.c_str(), .on = c.role == role};
        flowButton(label.c_str(), look, right, i == 0);
        if (kit::button(label.c_str(), look)) {
            stepsFilter_ = c.role;
            allSteps_ = false;
        }
    }
    const std::vector<ai::Activity> steps = filterSteps(every, role);
    constexpr std::size_t kFew = 8; // the newest, until all are asked for
    const std::size_t from = allSteps_ || steps.size() <= kFew ? 0 : steps.size() - kFew;
    const float width = ImGui::GetContentRegionAvail().x;
    for (std::size_t i = from; i < steps.size(); ++i) {
        const ai::Activity& a = steps[i];
        const bool failed = !a.success || a.kind == ai::ActivityKind::ToolFailed;
        const bool said = a.kind == ai::ActivityKind::Plan || a.kind == ai::ActivityKind::ModelText || a.kind == ai::ActivityKind::TaskFinished;
        const bool named = a.kind == ai::ActivityKind::DelegationStarted || a.kind == ai::ActivityKind::DelegationFinished;
        std::string title = a.title.empty() ? a.detail : a.title;
        std::string detail = a.title.empty() ? std::string() : a.detail;
        if (!chips.empty() && !named && role.empty()) {
            title = agentLabel(activityAgent(a)) + ": " + title;
        }
        if (a.durationMs > 0.0) {
            detail += (detail.empty() ? "" : ", ") + fmt::format("{:.0f} ms", a.durationMs);
        }
        if (title.find('\n') != std::string::npos || detail.find('\n') != std::string::npos || textWidth(title) > width - kMarkRoom) {
            // Words of several lines are not cut to one.
            const ImVec2 at = ImGui::GetCursorScreenPos();
            kit::markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + 8.0f, at.y + ImGui::GetTextLineHeight() * 0.5f),
                        failed ? kit::icon::kFailed : said ? kit::icon::kCreate : kit::icon::kCheck, failed ? p.error : said ? p.agent : p.success);
            ImGui::Indent(kMarkRoom);
            selectableText(fmt::format("step/{}/{}", it.id, i), detail.empty() ? title : title + "\n" + detail, width - kMarkRoom, failed ? p.error : p.text);
            ImGui::Unindent(kMarkRoom);
        } else {
            stepRow(failed ? kit::icon::kFailed : said ? kit::icon::kCreate : kit::icon::kCheck, failed ? p.error : said ? p.agent : p.success, false, title, detail, failed ? p.error : p.text, width);
        }
    }
    if (steps.size() > kFew && kit::button(allSteps_ ? "Show fewer###all-steps" : fmt::format("Show all {}###all-steps", steps.size()).c_str())) {
        allSteps_ = !allSteps_;
    }
    if (it.task->finished()) {
        const ai::TaskOutcome o = it.task->outcome();
        if (const std::uint64_t in = o.usage.inputTokens + o.usage.cacheWriteTokens; in > 0 || o.usage.outputTokens > 0) {
            muted(fmt::format("{} in / {} out tokens", in, o.usage.outputTokens));
        }
    }
}

} // namespace avgen::ui::workspace
