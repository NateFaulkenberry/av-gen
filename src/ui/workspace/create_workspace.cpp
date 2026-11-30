#include "ui/workspace/create_workspace.hpp"

#include "ui/workspace/change_set_logic.hpp"

#include "ai/control_plane.hpp"
#include "app/edit_system.hpp"
#include "core/log.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h>

#include <fmt/format.h>

#include <algorithm>
#include <cstring>

namespace avgen::ui::workspace {

namespace {

constexpr const char* kRailWindow = "Iterations###create.rail";
constexpr const char* kResultsWindow = "Results###create.results";
constexpr const char* kCardWindow = "Iteration###create.card";
constexpr const char* kComposerWindow = "Request###create.composer";

const char* glyphFor(IterationStatus s) {
    switch (s) {
    case IterationStatus::Working: return kit::icon::kBusy;
    case IterationStatus::NeedsDecision: return kit::icon::kHeld;
    case IterationStatus::Done: return kit::icon::kSuccess;
    case IterationStatus::Failed: return kit::icon::kFailed;
    case IterationStatus::Stopped:
    case IterationStatus::Declined: return kit::icon::kClose;
    case IterationStatus::NoOutcome: return kit::icon::kWarning;
    }
    return kit::icon::kDot;
}

ImU32 colourFor(IterationStatus s) {
    const Palette& p = palette();
    switch (s) {
    case IterationStatus::Working: return p.agent;
    case IterationStatus::NeedsDecision: return p.waiting;
    case IterationStatus::Done: return p.success;
    case IterationStatus::Failed: return p.error;
    case IterationStatus::Stopped:
    case IterationStatus::Declined: return p.textMuted;
    case IterationStatus::NoOutcome: return p.warning;
    }
    return p.textMuted;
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

bool beginRegion(const char* name) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoWindowMenuButton;
    ImGui::SetNextWindowClass(&cls);
    return ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoCollapse);
}

constexpr std::string_view kExamples[] = {
    "Make the fog breathe with the bass",
    "Add a slow camera push toward the centre over the first chorus",
    "Warmer light, and let the highs sparkle on the surfaces",
};

} // namespace

// ---- commands ----------------------------------------------------------------------------------------------------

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
        c.label = "Send Request";
        c.category = "Create";
        // Text scope: Cmd+Enter while typing the request. The app's key dispatch leaves a text field alone, so the
        // composer resolves the chord through the registry itself (`drawComposer`).
        c.keys = {*shell::KeyChord::parse("Cmd+Return")};
        c.scope = shell::Scope::text();
        c.help = "send the request in the Create workspace to the assistant";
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
                                    : undoIterationGate(it, edits->history().stateId(), edits->history().canUndo());
        };
        c.run = [this] { undoIteration(); };
        add(std::move(c));
    }
    {
        shell::Command c;
        c.id = cmd::kToggleSteps;
        c.label = "Show Steps";
        c.category = "Create";
        c.liveSafe = true;
        c.help = "the selected iteration's transcript: each tool call and the assistant's text";
        c.checked = [this] { return stepsOpen_; };
        c.run = [this] { stepsOpen_ = !stepsOpen_; };
        add(std::move(c));
    }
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
    if (!sendGate(composerFacts()).enabled()) {
        return;
    }
    if (model_.submit(std::string(draft_.c_str()), std::chrono::system_clock::now())) {
        std::fill(draft_.begin(), draft_.end(), '\0');
        selectedId_.clear(); // follow the new iteration
        status_.clear();
    } else {
        status_ = "The assistant could not start: an iteration is already running";
    }
}

void CreateWorkspace::stop() {
    if (plane != nullptr && stopGate(composerFacts()).enabled()) {
        // Reaches the running tool call and Claude Code's turn; what the task changed is rolled back together.
        plane->cancelCurrentTask();
        status_ = "Stopping; what it changed so far is rolled back";
    }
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
    status_ = g.enabled() ? fmt::format("Undid iteration #{}", it->n) : "Could not undo: " + g.reason;
}

// ---- per frame ---------------------------------------------------------------------------------------------------

void CreateWorkspace::update() {
    model_.plane = plane;
    model_.store = store;
    model_.update(std::chrono::system_clock::now());
    if (model_.resets() != seenResets_) {
        seenResets_ = model_.resets();
        selectedId_.clear();
        std::fill(draft_.begin(), draft_.end(), '\0');
        status_.clear();
        stepsOpen_ = false;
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

// ---- layout ------------------------------------------------------------------------------------------------------

void CreateWorkspace::buildLayout(ImGuiID dockspace) {
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, ImGui::GetMainViewport()->WorkSize);
    ImGuiID centre = dockspace;
    ImGuiID bottom = 0;
    ImGuiID left = 0;
    ImGuiID right = 0;
    // The composer runs the full width under the three columns, as the request line does in the plan's sketch.
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, 0.18f, &bottom, &centre);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Left, 0.20f, &left, &centre);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.34f, &right, &centre);
    ImGui::DockBuilderDockWindow(kResultsWindow, centre);
    ImGui::DockBuilderDockWindow(kRailWindow, left);
    ImGui::DockBuilderDockWindow(kCardWindow, right);
    ImGui::DockBuilderDockWindow(kComposerWindow, bottom);
    ImGui::DockBuilderFinish(dockspace);
}

void CreateWorkspace::draw(ImGuiID dockspace, bool rebuildLayout) {
    const ImGuiDockNode* node = ImGui::DockBuilderGetNode(dockspace);
    if (rebuildLayout || node == nullptr || (node->IsLeafNode() && node->Windows.Size == 0)) {
        buildLayout(dockspace);
    }
    drawRail();
    drawResults();
    drawCard();
    drawComposer();
}

// ---- the regions -------------------------------------------------------------------------------------------------

void CreateWorkspace::drawRail() {
    if (!beginRegion(kRailWindow)) {
        ImGui::End();
        return;
    }
    heading("Iterations");
    const Palette& p = palette();
    const auto& its = model_.log().iterations();
    if (its.empty()) {
        ImGui::Spacing();
        muted("Each request you send becomes an iteration here, newest first.", true);
    }
    const Iteration* current = selected();
    const float rowH = ImGui::GetTextLineHeight() * 2.0f + ImGui::GetStyle().ItemSpacing.y + 6.0f;
    const float footer = ImGui::GetTextLineHeightWithSpacing() * 2.5f;
    if (ImGui::BeginChild("rows", ImVec2(0.0f, -footer), ImGuiChildFlags_None)) {
        for (auto i = its.rbegin(); i != its.rend(); ++i) {
            const Iteration& it = *i;
            ImGui::PushID(it.id.c_str());
            const IterationStatus s = statusOf(it);
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;
            if (ImGui::Selectable("##row", current == &it, ImGuiSelectableFlags_None, ImVec2(width, rowH))) {
                selectedId_ = it.id;
            }
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float line = ImGui::GetTextLineHeight();
            const std::string number = fmt::format("#{}", it.n);
            float x = at.x + 4.0f;
            {
                kit::MonoScope mono;
                dl->AddText(ImVec2(x, at.y + 3.0f), p.textMuted, number.c_str());
                x += ImGui::CalcTextSize("#000").x;
            }
            dl->AddText(ImVec2(x, at.y + 3.0f), colourFor(s), glyphFor(s));
            x += ImGui::CalcTextSize(glyphFor(s)).x + 6.0f;
            const std::string title = fitLine(it.request, std::max(10.0f, at.x + width - x - 4.0f));
            dl->AddText(ImVec2(x, at.y + 3.0f), p.text, title.c_str());
            const std::string sub = std::string(statusLabel(s, rolledBack(it))) + (it.live() ? "" : "  \xc2\xb7  earlier run");
            dl->AddText(ImVec2(x, at.y + 3.0f + line + 2.0f), p.textMuted,
                        fitLine(sub, std::max(10.0f, at.x + width - x - 4.0f)).c_str());
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    if (const std::string note = journalNote(model_.journalFacts()); !note.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(note.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    } else if (!its.empty()) {
        muted("Kept with the project, in .avgen/studio/", true);
    }
    ImGui::End();
}

void CreateWorkspace::drawResults() {
    if (!beginRegion(kResultsWindow)) {
        ImGui::End();
        return;
    }
    heading("Results");
    // Phase C1: the result viewer (single, A|B wipe, side by side, flip), the review set and notes.
    kit::emptyState(kit::icon::kRender, "The result viewer goes here",
                    "Each iteration's renders, side by side or as a wipe, with your notes drawn on them, arrive in "
                    "the next phase. Until then, an iteration's changes show in the card on the right, and the "
                    "Advanced workspace has the canvas.");
    ImGui::End();
}

void CreateWorkspace::drawNotConfigured(bool compact) {
    const std::string reason = plane == nullptr ? std::string("This build has no assistant.")
                                                : plane->unconfiguredReason();
    if (compact) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
        ImGui::TextUnformatted(kit::icon::kAgent);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextUnformatted("Sign in to a Claude account to send requests.");
        ImGui::SameLine();
        muted(reason.empty() ? std::string_view{} : std::string_view(reason));
        if (plane != nullptr) {
            ImGui::SameLine();
            if (ImGui::Button("Open Settings") && openSettings) {
                openSettings();
            }
        }
        return;
    }
    kit::emptyState(kit::icon::kAgent, "Sign in to Claude",
                    "Create sends your requests to an assistant that changes the project for you, one iteration at "
                    "a time. It runs Claude Code on your own Claude account: sign in under Settings > Claude; "
                    "nothing is sent until you do. You can still edit by hand in Edit and Advanced.");
    const float w = 200.0f;
    ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetWindowWidth() - w) * 0.5f));
    if (plane != nullptr) {
        if (ImGui::Button("Open Settings", ImVec2(w, 0.0f)) && openSettings) {
            openSettings();
        }
    }
    if (!reason.empty()) {
        ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetWindowWidth() - ImGui::CalcTextSize(reason.c_str()).x) * 0.5f));
        muted(reason);
    }
}

void CreateWorkspace::drawCard() {
    if (!beginRegion(kCardWindow)) {
        ImGui::End();
        return;
    }
    const Palette& p = palette();
    const Iteration* it = selected();
    const ComposerFacts facts = composerFacts();
    if (it == nullptr) {
        if (!facts.configured) {
            drawNotConfigured(false);
        } else {
            kit::emptyState(kit::icon::kCreate, "Describe the world you want",
                            "Type a request below and send it with Cmd+Enter. The assistant looks at the project "
                            "first, makes the change as one iteration, and reports what it changed. Try one of these:");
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
        ImGui::End();
        return;
    }

    const IterationStatus s = statusOf(*it);
    const bool back = rolledBack(*it);
    heading(fmt::format("Iteration #{}", it->n));
    ImGui::SameLine();
    kit::chip("state", fmt::format("{} {}", glyphFor(s), statusLabel(s, back)), 0, colourFor(s));
    ImGui::Spacing();
    wrapped(it->request, p.text);
    if (it->task) {
        muted(fmt::format("{} step(s)  \xc2\xb7  {:.1f} s", it->task->toolCallsSoFar(), it->task->elapsedSeconds()));
    } else {
        muted(fmt::format("Earlier run  \xc2\xb7  {}", it->at));
    }
    ImGui::Separator();

    // What the task reports, copied: the live outcome, or the journal's copy of it.
    std::optional<app::JournalOutcome> outcome = it->outcome;
    if (!outcome && it->task && it->task->finished()) {
        outcome = outcomeFrom(it->id, s, it->task->outcome(), {});
    }

    if (s == IterationStatus::NeedsDecision) {
        heading("Needs you (1)");
        wrapped("The assistant proposes a plan. Nothing changes until you approve it.", p.text);
        const bool current = plane != nullptr && it->task == plane->currentTask();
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
        muted("The plan's detail is in the Director panel (Advanced).", true);
        ImGui::Separator();
    }

    if (outcome) {
        if (!outcome->summary.empty()) {
            wrapped(outcome->summary, p.text);
        }
        if (!outcome->error.empty() && s != IterationStatus::Done) {
            kit::errorBlock(outcome->state, outcome->error,
                            back ? "Everything it changed was rolled back together." : "");
        }
        ImGui::Spacing();
        heading("What changed");
        // [NEEDS API LEVEL 3] The transaction's whole `affected` block, grouped (ADR-2281). Present once the control
        // plane keeps it in its outcome (U-8) and the journal copies it; until then the flat parameter list below.
        const nlohmann::json* affected = nullptr;
        if (outcome->raw.is_object()) {
            if (const auto t = outcome->raw.find("transaction"); t != outcome->raw.end() && t->is_object()) {
                if (const auto a = t->find("affected"); a != t->end() && a->is_object()) {
                    affected = &*a;
                }
            }
        }
        if (affected != nullptr) {
            const std::vector<ChangeGroup> groups = groupAffected(*affected);
            if (groups.empty()) {
                muted("Nothing changed.", true);
            }
            for (const ChangeGroup& g : groups) {
                const std::string label = fmt::format("{}  {}###group-{}", g.name, g.summary, g.name);
                if (ImGui::TreeNode(label.c_str())) {
                    for (const ChangeRow& r : g.rows) {
                        ImGui::PushStyleColor(ImGuiCol_Text, r.warning ? p.warning : p.text);
                        ImGui::BulletText("%s", r.label.c_str());
                        ImGui::PopStyleColor();
                        ImGui::SameLine();
                        muted(r.detail);
                    }
                    ImGui::TreePop();
                }
            }
        } else if (outcome->changedTargets.empty()) {
            muted(back || s != IterationStatus::Done ? "Nothing is kept from this iteration."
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
            // Today's control plane keeps parameter paths only.
            muted("Nodes, routes and files are listed once the engine reports them.", true);
        }
    } else if (s == IterationStatus::Working) {
        const std::vector<ai::Activity> steps = it->task ? visibleSteps(it->task->activities())
                                                         : std::vector<ai::Activity>{};
        if (!steps.empty()) {
            const ai::Activity& last = steps.back();
            muted(fmt::format("{}{}{}", last.title, last.detail.empty() ? "" : ": ", fitLine(last.detail, 600.0f)),
                  true);
        } else {
            muted("Starting...", false);
        }
    } else if (s == IterationStatus::NoOutcome) {
        muted("Studio closed before this iteration finished, so its outcome was never recorded.", true);
    }

    ImGui::Spacing();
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
        if (s == IterationStatus::Working || s == IterationStatus::NeedsDecision) {
            if (const shell::Command* c = commands->find(cmd::kStop)) {
                ImGui::SameLine();
                if (kit::gatedButton("Stop", commands->gateOf(*c, ctx))) {
                    (void)commands->invoke(cmd::kStop, ctx);
                }
            }
        }
    }
    ImGui::Spacing();
    ImGui::SetNextItemOpen(stepsOpen_, ImGuiCond_Always);
    stepsOpen_ = ImGui::CollapsingHeader("Steps");
    if (stepsOpen_) {
        drawSteps(*it);
    }
    ImGui::End();
}

void CreateWorkspace::drawSteps(const Iteration& it) {
    const Palette& p = palette();
    if (!it.task) {
        muted("Steps are kept only while the Studio run that made them is open.", true);
        return;
    }
    for (const ai::Activity& a : visibleSteps(it.task->activities())) {
        ImU32 colour = p.textMuted;
        if (!a.success || a.kind == ai::ActivityKind::ToolFailed) {
            colour = p.error;
        } else if (a.kind == ai::ActivityKind::Plan || a.kind == ai::ActivityKind::ModelText ||
                   a.kind == ai::ActivityKind::TaskFinished) {
            colour = p.text;
        }
        std::string line = a.title;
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

void CreateWorkspace::drawComposer() {
    if (!beginRegion(kComposerWindow)) {
        ImGui::End();
        return;
    }
    const ComposerFacts facts = composerFacts();
    if (!facts.configured) {
        drawNotConfigured(true);
        ImGui::End();
        return;
    }
    const shell::GateContext ctx = gates ? gates() : shell::GateContext{};
    const float buttonsW = 260.0f;
    const float h = std::max(ImGui::GetTextLineHeight() * 2.0f,
                             ImGui::GetContentRegionAvail().y - ImGui::GetTextLineHeightWithSpacing() - 4.0f);
    if (focusComposer_) {
        ImGui::SetKeyboardFocusHere();
        focusComposer_ = false;
    }
    // The draft stays editable while an iteration runs (and during a show): it is kept, never queued.
    ImGui::InputTextMultiline("##request", draft_.data(), draft_.size(),
                              ImVec2(std::max(100.0f, ImGui::GetContentRegionAvail().x - buttonsW), h),
                              ImGuiInputTextFlags_AllowTabInput);
    const bool typing = ImGui::IsItemActive();
    if (draft_[0] == '\0' && !typing) {
        const ImVec2 min = ImGui::GetItemRectMin();
        ImGui::GetWindowDrawList()->AddText(
            ImVec2(min.x + ImGui::GetStyle().FramePadding.x, min.y + ImGui::GetStyle().FramePadding.y),
            palette().textDisabled, "Describe a change...");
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
    if (commands != nullptr) {
        if (const shell::Command* c = commands->find(cmd::kSend)) {
            if (kit::gatedButton("Send  Cmd+Enter", commands->gateOf(*c, ctx), ImVec2(buttonsW - 16.0f, 0.0f))) {
                (void)commands->invoke(cmd::kSend, ctx);
            }
        }
        if (const shell::Command* c = commands->find(cmd::kStop)) {
            if (kit::gatedButton("Stop", commands->gateOf(*c, ctx), ImVec2(buttonsW - 16.0f, 0.0f))) {
                (void)commands->invoke(cmd::kStop, ctx);
            }
        }
    }
    ImGui::EndGroup();
    if (!status_.empty()) {
        muted(status_);
    } else if (facts.taskRunning) {
        muted("An iteration is running. Your next request is kept here until it finishes.");
    } else if (const ai::ClaudeSetup setup = plane->claude(); !setup.account.empty()) {
        muted(fmt::format("Runs Claude Code on {}{}{}", setup.account, setup.model.empty() ? "" : " \xc2\xb7 ",
                          setup.model));
    }
    ImGui::End();
}

} // namespace avgen::ui::workspace
