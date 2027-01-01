#include "ui/director_panel.hpp"

#include "app/project_package.hpp"
#include "ai/control_plane.hpp"
#include "ai/director_tools.hpp"
#include "app/directing_apply.hpp"
#include "app/directing_context.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "directing/plan.hpp"
#include "ui/director_panel_logic.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"

#include <imgui.h>
#include <fmt/format.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

namespace avgen::ui {
namespace {

using avgen::ai::ActivityKind;
using avgen::ai::AgentTask;
using avgen::ai::TaskState;

kit::Tone toneOf(ItemMark mark) {
    return mark == ItemMark::Ok ? kit::Tone::Good : mark == ItemMark::Warning ? kit::Tone::Warning : kit::Tone::Bad;
}

std::string capital(std::string s) {
    if (!s.empty()) {
        s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    }
    return s;
}

std::string counted(std::size_t n, const char* one, const char* more) { return std::to_string(n) + " " + (n == 1 ? one : more); }

session::Gate gateOf(const Button& b) { return b.enabled ? session::Gate::ok() : session::Gate{session::GateState::Disabled, b.why, {}}; }

// The newest task that proposed a plan, or the newest task at all: the conversation the panel is about.
std::shared_ptr<AgentTask> directorTask(const avgen::ai::ControlPlane& plane) {
    // A task still working (a Modify or Regenerate that has not proposed yet) is the conversation now,
    // not the proposal it superseded.
    if (auto current = plane.currentTask(); current != nullptr && !current->finished()) {
        return current;
    }
    const auto& history = plane.history();
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
        if ((*it)->proposal()) {
            return *it;
        }
    }
    return history.empty() ? nullptr : history.back();
}

} // namespace

void DirectorPanel::refresh(app::Engine& engine, const std::shared_ptr<AgentTask>& task) {
    const std::uint64_t state = edits != nullptr ? edits->history().stateId() : 0;
    const std::string id = task ? task->id() : std::string();
    const auto proposalNow = task ? task->proposal() : std::nullopt;
    const std::string diffNow = proposalNow ? proposalNow->diff : std::string();
    if (id == cachedTask_ && state == cachedState_ && diffNow == cachedDiff_) {
        return;
    }
    // While its own preview is installed, the proposal is shown as it was proposed. Re-compiling it
    // against the project would compile it against itself: "revision 2", every line a replacement.
    if (!previewTask_.empty() && id == previewTask_ && id == cachedTask_ && compiled_ && diffNow == cachedDiff_) {
        return;
    }
    cachedDiff_ = diffNow;
    cachedTask_ = id;
    cachedState_ = state;
    compiled_.reset();
    compileError_.clear();
    const auto proposal = task ? task->proposal() : std::nullopt;
    if (!proposal) {
        return;
    }
    directing::PlanParse parsed = directing::parsePlan(proposal->plan);
    if (!parsed.plan) {
        compileError_ = "the proposed plan does not parse";
        return;
    }
    // The same dry run the approval re-checks: against the project as it is now.
    compiled_ = directing::compilePlan(*parsed.plan, app::sceneFactsFor(engine));
}

std::uint64_t DirectorPanel::baseState() const {
    if (edits == nullptr) {
        return 0;
    }
    const bool newestIsPreview =
        !previewTask_.empty() && edits->history().canUndo() && edits->history().stateId() == previewState_;
    return newestIsPreview ? previewBase_ : edits->history().stateId();
}

bool DirectorPanel::endPreview(app::Engine& engine) {
    if (previewTask_.empty() || edits == nullptr) {
        return false;
    }
    const bool newest = edits->history().canUndo() && edits->history().stateId() == previewState_;
    previewTask_.clear();
    if (!newest) {
        status_ = "the preview edit is still in the history: later edits were made after it";
        return false;
    }
    return edits->execute(app::EditAction::Undo, engine);
}

void DirectorPanel::drawProjectPlans(app::Engine& engine) {
    const auto& plans = engine.directingPlans();
    if (plans.empty()) {
        return;
    }
    if (kit::beginCard({.id = "Plans", .title = "Plans in this project", .state = {.text = std::to_string(plans.size())}, .startsOpen = false})) {
        for (std::size_t i = 0; i < plans.size(); ++i) {
            const directing::Plan& p = plans[i];
            ImGui::PushID(p.id.c_str());
            const std::string about = fmt::format("Version {}, {}", p.revision, counted(p.produced.size(), "thing made", "things made"));
            kit::listRow("plan", {.name = p.title.empty() ? p.id : p.title, .detail = about, .first = i == 0});
            // ADR-924: the routes the plan made are ordinary routes in the Modulation panel's Routes tab,
            // marked "[plan: <key>]", where they are edited; this is why each one is there.
            if (!p.routes.empty() && kit::cardPart("reactivity", "Reactions", {.text = std::to_string(p.routes.size()), .tooltip = reactivityHeading(p)})) {
                std::string level;
                for (const ReactivityRow& row : reactivityRows(p, engine.modulator().routes())) {
                    const bool first = row.level != level;
                    if (first) {
                        level = row.level;
                        kit::caption(capital(level));
                    }
                    const bool asMade = row.state == "as made";
                    const std::string tip = row.what + (row.reason.empty() ? "" : "\n" + row.reason);
                    kit::listRow(row.key.c_str(), {.name = row.what, .detail = asMade ? std::string() : capital(row.state), .first = first,
                                                   .tooltip = tip.c_str(), .tone = asMade ? kit::Tone::Plain : kit::Tone::Warning});
                }
            }
            ImGui::PopID();
        }
    }
    kit::endCard();
}

void DirectorPanel::drawSetPieces(app::Engine& engine) {
    const auto& plans = engine.directingPlans();
    const bool any = std::any_of(plans.begin(), plans.end(), [](const directing::Plan& p) { return !p.setPieces.empty(); });
    if (!any) {
        setPieceRows_.clear();
        return;
    }
    const std::uint64_t state = edits != nullptr ? edits->history().stateId() : 0;
    if (state != setPieceState_ || plans.size() != setPiecePlans_) {
        setPieceRows_.clear();
        const directing::SceneFacts facts = app::sceneFactsFor(engine);
        for (const directing::Plan& p : plans) {
            for (SetPieceRow& row : setPieceRows(p, facts)) {
                setPieceRows_.push_back(std::move(row));
            }
        }
        setPieceState_ = state;
        setPiecePlans_ = plans.size();
    }
    std::optional<std::pair<std::size_t, SetPieceEdit>> pending;
    const bool shown = kit::beginCard({.id = "Set pieces", .title = "UFO set pieces", .state = {.text = std::to_string(setPieceRows_.size())}});
    for (std::size_t i = 0; shown && i < setPieceRows_.size(); ++i) {
        SetPieceRow& row = setPieceRows_[i];
        ImGui::PushID(static_cast<int>(i));
        const bool errors = !row.lines.empty() && !row.seconds;
        const bool asMade = row.state == "as made";
        const std::string tip = row.what + "\n" + row.where + "\n" + row.how + "\n" + row.planTitle;
        const kit::Tone tone = errors && asMade ? kit::Tone::Bad : !asMade || !row.lines.empty() ? kit::Tone::Warning : kit::Tone::Muted;
        if (kit::cardPart("setpiece", row.key, {.text = row.when, .tone = tone, .tooltip = tip})) {
            kit::muted(row.what + ", " + row.where + ". " + row.how, true);
            if (!asMade) {
                kit::cardNote(kit::Tone::Warning, capital(row.state) + ": " + row.whyNot);
            }
            for (const std::string& line : row.lines) {
                kit::cardNote(kit::Tone::Warning, line);
            }
            ImGui::BeginDisabled(!row.editable || edits == nullptr);
            SetPieceEdit edit;
            bool changed = false;
            // What kind of event: the template.
            static constexpr const char* kTemplates[] = {"abduction", "survey", "flyby"};
            (void)kit::fieldRow("Event");
            if (kit::beginCombo("##event", capital(row.templateName))) {
                for (const char* t : kTemplates) {
                    if (ImGui::Selectable(capital(t).c_str(), row.templateName == t) && row.templateName != t) {
                        edit.templateName = t;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            // When: the moment the time places, and the time.
            (void)kit::fieldRow("Moment");
            if (kit::beginCombo("##moment", row.moment)) {
                for (const std::string& m : row.moments) {
                    if (ImGui::Selectable(m.c_str(), row.moment == m) && row.moment != m) {
                        edit.moment = m;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            (void)kit::fieldRow("At", 120.0f);
            double seconds = row.seconds.value_or(0.0);
            if (ImGui::InputDouble("##at", &seconds, 0.0, 0.0, "%.3f s")) {
                row.seconds = seconds;
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                edit.seconds = row.seconds.value_or(0.0);
                changed = true;
            }
            const std::string written = "The plan says " + row.timeText;
            kit::rowTip(written.c_str());
            // Where.
            if (row.point) {
                (void)kit::fieldRow("Over");
                float xz[2] = {row.x, row.z};
                if (kit::numbers("##over", xz, 2, -1.0e6f, 1.0e6f, "%.1f m", 0.5f)) {
                    row.x = xz[0];
                    row.z = xz[1];
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    edit.point = std::make_pair(row.x, row.z);
                    changed = true;
                }
                kit::rowTip("East and south of the world's middle");
            } else {
                kit::textRow("Where", row.where + ", from the plan");
            }
            // Variation.
            const bool flyby = row.templateName == "flyby";
            if (row.templateName == "abduction") {
                if (row.namedAnimals) {
                    kit::textRow("Lifts", counted(static_cast<std::size_t>(row.animals), "animal", "animals") + ", named in the plan");
                } else {
                    (void)kit::fieldRow("Lifts");
                    static constexpr kit::Segment kCounts[] = {{.label = "1"}, {.label = "2"}, {.label = "3"}};
                    if (const int to = kit::segmented("##animals", kCounts, 3, row.animals - 1); to >= 0 && to + 1 != row.animals) {
                        row.animals = to + 1;
                        edit.slots.emplace_back("animals", static_cast<float>(row.animals));
                        changed = true;
                    }
                }
            }
            kit::sliderRow(flyby ? "Flies toward" : "Comes from", &row.bearing, 0.0f, 360.0f, "%.0f deg", "0 is north");
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                edit.slots.emplace_back(flyby ? "pathBearing" : "approachBearing", row.bearing);
                changed = true;
            }
            kit::sliderRow("Height", &row.height, flyby ? 5.0f : 4.0f, flyby ? 1000.0f : 120.0f, "%.1f m", "Above the ground");
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                edit.slots.emplace_back(flyby ? "altitude" : "hoverHeight", row.height);
                changed = true;
            }
            if (!flyby) {
                bool coloured = row.beamColor.has_value();
                if (kit::checkRow("Own beam", &coloured, "A colour of its own for the beam")) {
                    edit.beamColor = coloured ? std::optional<std::array<float, 3>>(std::array<float, 3>{1.0f, 0.3f, 0.2f})
                                              : std::optional<std::array<float, 3>>();
                    changed = true;
                }
                if (row.beamColor) {
                    ImGui::SameLine();
                    float rgb[3] = {(*row.beamColor)[0], (*row.beamColor)[1], (*row.beamColor)[2]};
                    if (ImGui::ColorEdit3("##beam-colour", rgb, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR)) {
                        row.beamColor = std::array<float, 3>{rgb[0], rgb[1], rgb[2]};
                    }
                    if (ImGui::IsItemDeactivatedAfterEdit()) {
                        edit.beamColor = row.beamColor;
                        changed = true;
                    }
                }
            }
            float framing = row.framingMetres.value_or(0.0f);
            if (kit::sliderRow("Seen from", &framing, 0.0f, 1000.0f, "%.0f m", "How far away it is meant to be seen from. 0: not said.")) {
                row.framingMetres = framing > 0.0f ? std::optional<float>(framing) : std::nullopt;
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                edit.framingMetres = framing;
                changed = true;
            }
            ImGui::EndDisabled();
            if (changed) {
                pending = std::make_pair(i, std::move(edit));
            }
        }
        ImGui::PopID();
    }
    if (shown && !setPieceStatus_.empty()) {
        kit::cardNote(kit::Tone::Muted, setPieceStatus_);
    }
    kit::endCard();
    // Applied after the loop: an apply moves the history, which rebuilds the rows being drawn.
    if (pending && edits != nullptr) {
        const SetPieceRow& row = setPieceRows_[pending->first];
        const auto plan = std::find_if(plans.begin(), plans.end(), [&](const directing::Plan& p) { return p.id == row.plan; });
        if (plan == plans.end()) {
            setPieceStatus_ = "Its plan is no longer in the project.";
        } else if (auto compiled = compileSetPieceEdit(*plan, row.key, pending->second, app::sceneFactsFor(engine));
                   !compiled) {
            setPieceStatus_ = fmt::format("{}: {}", setPieceEditLabel(row.key, pending->second), compiled.error().message);
        } else {
            const std::string label = setPieceEditLabel(row.key, pending->second);
            setPieceStatus_ = app::applyCompilation(engine, edits->history(), *compiled, label)
                                  ? label + ", version " + std::to_string(compiled->plan.revision)
                                  : label + ": it could not be used";
        }
        setPieceState_ = ~std::uint64_t{0};
    }
}

void DirectorPanel::draw(app::Engine& engine) {
    if (plane == nullptr) {
        kit::cardNote(kit::Tone::Muted, "The Director needs the assistant, which is off.");
        drawProjectPlans(engine);
        drawSetPieces(engine);
        return;
    }
    const std::shared_ptr<AgentTask> task = directorTask(*plane);
    refresh(engine, task);
    const auto proposal = task ? task->proposal() : std::nullopt;
    const TaskState state = task ? task->state() : TaskState::Completed;
    const bool awaiting = task && state == TaskState::AwaitingApproval && task == plane->currentTask();

    // All of it scrolls but the decision, which stays in sight under it: a long plan must not push the buttons out of the
    // window, where neither a person nor the UI script can reach them.
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    ImGui::BeginChild("##director-body", ImVec2(0.0f, -std::max(1.0f, decisionHeight_)));
    ImGui::PopStyleColor();

    // ---- the request, and its context ---------------------------------------------------------
    if (kit::beginCard({.id = "Request", .title = "Request", .state = {.text = task ? capital(avgen::ai::taskStateName(state)) : std::string("Nothing asked yet")}})) {
        if (task) {
            ImGui::TextWrapped("%s", task->prompt().c_str());
            for (const auto& a : task->activities()) {
                if (a.kind == ActivityKind::ModelText && !a.detail.empty()) {
                    kit::muted(a.detail, true);
                }
            }
        } else {
            kit::muted("Describe a shot in Create.", true);
        }
        const directing::Plan* resolved = compiled_ ? &compiled_->plan : nullptr;
        const ContextView ctx = contextView(resolved != nullptr ? *resolved : directing::Plan{},
                                            app::musicalContextFor(engine), engine.positionSeconds());
        kit::textRow("Playhead", ctx.time + (ctx.section.empty() ? "" : ", " + ctx.section));
        kit::textRow("Project", engine.projectPath().empty() ? std::string("Not saved") : app::package::shownItem(engine.projectPath()).filename().string());
        for (std::size_t i = 0; i < ctx.subjects.size(); ++i) {
            kit::textRow(i == 0 ? "About" : "", ctx.subjects[i]);
        }
    }
    kit::endCard();
    drawPlan(engine, task, proposal.has_value());
    // ---- what the project already carries --------------------------------------------------------
    drawProjectPlans(engine);
    drawSetPieces(engine);
    ImGui::EndChild();
    const float decisionTop = ImGui::GetCursorPosY();

    // ---- the decision ----------------------------------------------------------------------------
    if (!previewTask_.empty() && task && previewTask_ != task->id()) {
        (void)endPreview(engine); // the proposal it previewed is gone
    }
    // A finished recording becomes the proposal, approved like any other (ADR-765).
    if (auto done = recording_.take()) {
        if (!*done && cancelledRecording_) {
            status_ = "recording cancelled; the proposal is as it was";
        } else if (!*done) {
            status_ = "recording failed: " + done->error().message;
        } else if (!task || task->id() != recordingTask_ || !awaiting) {
            status_ = "the recording finished, but the proposal it was for is no longer waiting";
        } else if (auto revised = ai::proposalFor(engine, (*done)->plan); !revised) {
            status_ = "the recording cannot be proposed: " + revised.error().message;
        } else {
            const std::string note = fmt::format(
                "Recorded: {}. Played back {:.4f} m from the recording; a scrub landed {:.4f} m from the play.",
                (*done)->notes.empty() ? std::string("the live performances") : (*done)->notes.front(),
                (*done)->replayWorstMetres, (*done)->scrubWorstMetres);
            status_ = plane->reviseCurrentProposal(std::move(*revised), note) ? "recorded: the proposal is now the recording"
                                                                              : "the proposal could not be revised";
        }
    }
    const bool liveToRecord =
        compiled_ && std::any_of(compiled_->plan.performances.begin(), compiled_->plan.performances.end(),
                                 [&](const directing::PlanPerformance& p) {
                                     return p.mode != directing::PerformanceMode::Scripted && !p.recording &&
                                            !compiled_->validation.isBlocked(p.key);
                                 });
    PanelState ps;
    ps.followUp = !followUp.empty();
    ps.proposal = proposal.has_value() && compiled_.has_value();
    ps.liveToRecord = liveToRecord;
    ps.recording = recording_.running();
    ps.awaiting = awaiting;
    ps.changesAnything = compiled_ && compiled_->changesAnything();
    ps.previewing = !previewTask_.empty();
    ps.previewIsNewest = ps.previewing && edits != nullptr && edits->history().canUndo() &&
                         edits->history().stateId() == previewState_;
    const PanelActions actions = panelActions(ps);
    const auto button = [](const char* label, const Button& b, Rect& where, kit::ButtonKind kind = kit::ButtonKind::Normal) {
        const bool pressed = kit::button(label, {.kind = kind, .tooltip = b.enabled && !b.why.empty() ? b.why.c_str() : nullptr}, gateOf(b));
        const ImVec2 lo = ImGui::GetItemRectMin();
        const ImVec2 hi = ImGui::GetItemRectMax();
        // In view means WHOLLY inside the window: a button half past a narrow dock's edge is drawn
        // (ImGui calls it visible) but its middle, where a click lands, is not there.
        const ImVec2 wlo = ImGui::GetWindowPos();
        const ImVec2 whi(wlo.x + ImGui::GetWindowSize().x, wlo.y + ImGui::GetWindowSize().y);
        const bool inside = lo.x >= wlo.x && lo.y >= wlo.y && hi.x <= whi.x && hi.y <= whi.y;
        where = Rect{lo.x, lo.y, hi.x - lo.x, hi.y - lo.y, ImGui::IsItemVisible() && inside};
        return pressed;
    };
    if (recording_.running()) {
        kit::busyGlyph();
        ImGui::SameLine();
        kit::muted(capital(recording_.phase()));
    }
    if (!stills.note.empty() && task && stills.task == task->id()) {
        kit::muted(capital(stills.note), true);
    }
    if (!status_.empty()) {
        kit::muted(capital(status_), true);
    } else if (awaiting) {
        kit::muted("Nothing changes until you accept.");
    }
    if (ps.previewing) {
        if (button("End preview", actions.endPreview, buttons_.preview)) {
            status_ = endPreview(engine) ? "preview ended; nothing is changed" : status_;
        }
    } else if (button("Preview", actions.preview, buttons_.preview) && edits != nullptr && compiled_) {
        const std::uint64_t before = edits->history().stateId();
        if (app::applyCompilation(engine, edits->history(), *compiled_)) {
            previewBase_ = before;
            previewTask_ = task->id();
            previewState_ = edits->history().stateId();
            if (onRequestStills && stills.task != task->id()) {
                onRequestStills(task->id(), *compiled_); // a preview made is a moment to see the shots
            }
            status_ = "previewing: play the timeline to watch it; End preview, Accept or Reject ends it";
        } else {
            status_ = "the preview could not be installed";
        }
    }
    const float accept = kit::buttonSize("Accept", {.kind = kit::ButtonKind::Primary}).x;
    kit::sameLineRight(kit::buttonSize("Reject").x + ImGui::GetStyle().ItemSpacing.x + accept);
    if (button("Reject", actions.reject, buttons_.reject)) {
        if (actions.revertPreviewFirst) {
            (void)endPreview(engine);
        }
        (void)plane->rejectCurrentTask();
        status_ = "rejected; nothing was changed";
    }
    ImGui::SameLine();
    if (button("Accept", actions.accept, buttons_.accept, kit::ButtonKind::Primary)) {
        if (actions.revertPreviewFirst) {
            (void)endPreview(engine);
        }
        status_ = plane->approveCurrentTask() ? "done; Undo takes it back" : "it could not be done";
    }
    // ADR-770: a follow-up, and what to do with it -- revise this plan, or ask again from the top.
    {
        std::string buffer = followUp;
        buffer.resize(std::max<std::size_t>(buffer.size() + 256, 512), '\0');
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::InputTextWithHint("##director-followup", "What to change",
                                     buffer.data(), buffer.size())) {
            followUp = std::string(buffer.c_str());
        }
    }
    if (button("Modify", actions.modify, buttons_.modify)) {
        if (actions.revertPreviewFirst) {
            (void)endPreview(engine);
        }
        if (plane->modifyCurrentTask(followUp) != nullptr) {
            status_ = "modifying: the revision will wait for your approval";
            followUp.clear();
        } else {
            status_ = "could not modify the proposal";
        }
    }
    ImGui::SameLine();
    if (button("Regenerate", actions.regenerate, buttons_.regenerate)) {
        if (actions.revertPreviewFirst) {
            (void)endPreview(engine);
        }
        status_ = plane->regenerateCurrentTask() != nullptr ? "asking again from the original request"
                                                            : "could not regenerate";
    }
    // The next row: what makes or shows something from the proposal, rather than decides it. Its
    // own row, so a narrow docked panel does not push a button past the window's edge.
    if (button("Record", actions.record, buttons_.record) && compiled_) {
        if (actions.revertPreviewFirst) {
            (void)endPreview(engine); // record the proposal against the project, not against its preview
        }
        if (auto started = recording_.start(engine, *compiled_, app::RecordOptions{}); started) {
            recordingTask_ = task->id();
            cancelledRecording_ = false;
            status_ = "recording...";
        } else {
            status_ = "cannot record: " + started.error().message;
        }
    }
    if (recording_.running()) {
        ImGui::SameLine();
        if (button("Cancel recording", actions.cancelRecording, buttons_.cancelRecording)) {
            recording_.cancel();
            cancelledRecording_ = true;
            status_ = "cancelling the recording...";
        }
    }
    ImGui::SameLine();
    Button stillsButton;
    stillsButton.enabled = compiled_.has_value() && compiled_->changesAnything() && static_cast<bool>(onRequestStills);
    stillsButton.why = "Makes one small picture of each shot, without changing the project";
    if (button("Stills", stillsButton, buttons_.stills) && compiled_) {
        onRequestStills(task->id(), *compiled_);
    }
    decisionHeight_ = ImGui::GetCursorPosY() - decisionTop + ImGui::GetStyle().ItemSpacing.y;
}

// The plan the request proposed: each part with what the check said about it, and what it would change.
void DirectorPanel::drawPlan(app::Engine& engine, const std::shared_ptr<AgentTask>& task, bool proposed) {
    (void)engine;
    if (!compileError_.empty()) {
        kit::cardNote(kit::Tone::Bad, compileError_);
    }
    if (!compiled_) {
        if (task && !proposed) {
            kit::muted("This request proposed no plan.");
        }
        return;
    }
    const directing::Compilation& c = *compiled_;
    const std::vector<PlanItemRow> rows = planItemRows(c.plan, c.validation);
    const std::string name = c.plan.title.empty() ? c.plan.id : c.plan.title;
    const std::string state = counted(rows.size(), "part", "parts") + (c.plan.revision > 1 ? fmt::format(", version {}", c.plan.revision) : "");
    if (kit::beginCard({.id = "Plan", .title = name, .state = {.text = state}})) {
        bool first = true;
        for (const PlanItemRow& row : rows) {
            ImGui::PushID(row.key.c_str());
            kit::listRow("item", {.name = row.label.empty() ? row.key : row.label, .detail = capital(row.kind), .first = first,
                                  .tooltip = row.key.c_str(), .tone = row.mark == ItemMark::Ok ? kit::Tone::Plain : toneOf(row.mark)});
            first = false;
            if (stills.texture != 0 && task && stills.task == task->id()) {
                if (const auto s = stills.byItem.find(row.key); s != stills.byItem.end()) {
                    ImGui::Image(static_cast<ImTextureID>(stills.texture), ImVec2(stills.width, stills.height),
                                 ImVec2(s->second.u0, s->second.v0), ImVec2(s->second.u1, s->second.v1));
                    ImGui::SameLine();
                    kit::monoText(clockText(s->second.seconds), palette().textMuted);
                    if (!s->second.framing.empty()) {
                        kit::cardNote(kit::Tone::Warning, s->second.framing);
                    }
                }
            }
            for (const std::string& line : row.lines) {
                kit::cardNote(toneOf(row.mark), line);
            }
            ImGui::PopID();
        }
    }
    kit::endCard();

    const std::vector<ChangeGroup> groups = changeGroups(c.diff);
    std::size_t count = 0;
    for (const ChangeGroup& g : groups) {
        count += g.lines.size();
    }
    if (kit::beginCard({.id = "Changes", .title = "What it changes", .state = {.text = count == 0 ? std::string("Nothing") : std::to_string(count)}, .startsOpen = false})) {
        for (const ChangeGroup& g : groups) {
            for (const directing::DiffLine& l : g.lines) {
                ImGui::PushStyleColor(ImGuiCol_Text, l.sign == '+' ? palette().success : l.sign == '-' ? palette().error : palette().warning);
                kit::monoText(std::string(1, l.sign));
                ImGui::PopStyleColor();
                ImGui::SameLine();
                ImGui::TextWrapped("%s", l.text.c_str());
            }
        }
    }
    kit::endCard();
}

} // namespace avgen::ui
