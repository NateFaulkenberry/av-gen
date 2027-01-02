#include "ui/studio/go_live_gate.hpp"

#include "ui/session/tool_ids.gen.hpp"

#include <fmt/format.h>

#include <algorithm>

namespace avgen::ui::studio {

namespace {
bool isRender(const session::JobEntry& e) {
    return !e.job.finished() && e.job.tool.starts_with("render.");
}

std::string quoted(const std::string& s) {
    return s.empty() ? std::string() : fmt::format("\"{}\"", s);
}
} // namespace

const char* goLiveActionName(GoLiveAction action) {
    switch (action) {
    case GoLiveAction::SaveAndGoLive: return "Save and go live";
    case GoLiveAction::GoLiveUnsaved: return "Go live unsaved";
    case GoLiveAction::Wait: return "Wait";
    case GoLiveAction::StopKeep: return "Stop and keep changes";
    case GoLiveAction::StopUndo: return "Stop and undo";
    case GoLiveAction::Confirm: return "Go live";
    case GoLiveAction::Cancel: return "Cancel";
    case GoLiveAction::ReactSong: return "The song";
    case GoLiveAction::ReactInput: return "My live input";
    }
    return "";
}

const char* goLiveStateName(GoLiveState state) {
    switch (state) {
    case GoLiveState::Idle: return "idle";
    case GoLiveState::Prompting: return "prompting";
    case GoLiveState::Saving: return "saving";
    case GoLiveState::StoppingTask: return "stopping-task";
    case GoLiveState::SwitchingView: return "switching-view";
    case GoLiveState::Entering: return "entering";
    case GoLiveState::Done: return "done";
    case GoLiveState::Refused: return "refused";
    case GoLiveState::Cancelled: return "cancelled";
    }
    return "";
}

GoLiveFacts GoLiveFacts::from(const StudioStore& store) {
    GoLiveFacts f;
    f.projectOpen = store.session.projectOpen();
    f.projectName = store.session.project.file;
    if (const auto slash = f.projectName.find_last_of('/'); slash != std::string::npos) {
        f.projectName.erase(0, slash + 1);
    }
    if (const auto dot = f.projectName.rfind(".json"); dot != std::string::npos && dot + 5 == f.projectName.size()) {
        f.projectName.erase(dot);
    }
    f.dirty = store.session.dirty();
    f.hasFile = !store.session.project.file.empty();
    f.writable = store.session.project.writable;
    if (const AgentTask* w = store.agents.writer()) {
        f.agentHoldsWriter = true;
        f.agentLabel = w->label;
        f.agentName = w->assistant;
    } else if (const AgentTask* a = store.agents.active(); a != nullptr && a->phase == AgentTask::Phase::Deciding) {
        f.agentDeciding = true;
        f.agentLabel = a->label;
        f.agentName = a->assistant;
    }
    if (store.session.transaction && store.session.transaction->state == "open") {
        f.gestureOpen = true;
        f.gestureLabel = store.session.transaction->label;
    }
    f.rendersRunning = static_cast<std::size_t>(std::count_if(store.jobs.jobs.begin(), store.jobs.jobs.end(), isRender));
    f.viewFull = store.workspace.project.view == ViewChoice::Full;
    f.showActive = store.show.active;
    f.performanceMode = store.show.performanceMode;
    f.showReasons = store.show.reasons;
    return f;
}

// ---- the sheet ----------------------------------------------------------------------------------------------------

std::vector<GoLiveRow> GoLiveGate::rows() const {
    if (state_ == GoLiveState::Idle || finished()) {
        return {};
    }
    const GoLiveFacts& f = facts_;
    std::vector<GoLiveRow> out;

    {
        GoLiveRow r{GoLiveRowId::Saved, GoLiveRowState::Ok, "Everything is saved", {}, {}};
        const bool unsaved = f.dirty || !f.hasFile;
        if (unsaved && !unsavedOk_) {
            r.state = GoLiveRowState::Blocker;
            r.text = f.hasFile ? "Unsaved changes" : "Not saved yet";
            if (!saveError_.empty()) {
                r.under = "Not saved: " + saveError_;
            }
            if (!(f.hasFile && !f.writable)) {
                r.actions.push_back(GoLiveAction::SaveAndGoLive);
            }
            r.actions.push_back(GoLiveAction::GoLiveUnsaved);
        } else if (unsaved && !savedHere_) {
            r.state = GoLiveRowState::Warning;
            r.text = "Going live without saving";
        }
        out.push_back(std::move(r));
    }
    {
        GoLiveRow r{GoLiveRowId::Agent, GoLiveRowState::Ok, "No agent is working", {}, {}};
        if (state_ == GoLiveState::StoppingTask || (stopping_ && f.agentHoldsWriter)) {
            r.state = GoLiveRowState::Blocker;
            r.text = "Stopping " + f.agentName;
        } else if (f.agentHoldsWriter) {
            r.state = GoLiveRowState::Blocker;
            r.text = waiting_ ? "Waiting for " + f.agentName + " to finish" : f.agentName + " is working";
            r.under = quoted(f.agentLabel);
            if (!stopError_.empty()) {
                r.under = "Not stopped: " + stopError_;
            }
            if (!waiting_) {
                r.actions = {GoLiveAction::Wait, GoLiveAction::StopKeep, GoLiveAction::StopUndo};
            }
        } else if (f.agentDeciding) {
            r.state = GoLiveRowState::Info;
            r.text = "A plan from " + f.agentName + " is waiting";
            r.under = "It stays unanswered during the show";
        }
        out.push_back(std::move(r));
    }
    {
        GoLiveRow r{GoLiveRowId::Gesture, GoLiveRowState::Ok, "No edit in progress", {}, {}};
        if (f.gestureOpen) {
            r.state = GoLiveRowState::Blocker;
            r.text = "An edit is in progress";
            r.under = f.gestureLabel.empty() ? std::string("Finish it first") : quoted(f.gestureLabel) + ". Finish it first";
        }
        out.push_back(std::move(r));
    }
    if (f.songAnswer) {
        out.push_back({GoLiveRowId::React, GoLiveRowState::Ok, "This project has a song. React to",
                       {GoLiveAction::ReactSong, GoLiveAction::ReactInput}, {}});
    }
    if (f.rendersRunning > 0) {
        out.push_back({GoLiveRowId::Renders, GoLiveRowState::Info,
                       fmt::format("{} render{} will pause", f.rendersRunning, f.rendersRunning == 1 ? "" : "s"), {},
                       f.rendersRunning == 1 ? "It carries on after the show" : "They carry on after the show"});
    }
    if (!f.viewFull) {
        out.push_back({GoLiveRowId::View, GoLiveRowState::Info, "The view changes to Full", {}, {}});
    }
    if (f.showActive) {
        std::string why;
        for (const std::string& s : f.showReasons) {
            why += (why.empty() ? "" : ", ") + std::string(s == "output"      ? "An output is open"
                                                          : s == "share"     ? "The picture is shared"
                                                          : s == "liveInput" ? "Live input is on"
                                                          : s == "transport" ? "The song is playing"
                                                                             : s);
        }
        if (undoMayStallAudience() && f.agentHoldsWriter) {
            why = "Stop and undo may stall what the audience sees";
        }
        out.push_back({GoLiveRowId::Show, GoLiveRowState::Warning, "A show is already running", {}, why});
    }
    return out;
}

std::optional<bool> GoLiveGate::reactsToInput() const {
    if (!facts_.songAnswer) {
        return std::nullopt;
    }
    return pickedInput_.value_or(*facts_.songAnswer);
}

bool GoLiveGate::hasBlocker() const {
    const auto r = rows();
    return std::any_of(r.begin(), r.end(), [](const GoLiveRow& row) { return row.state == GoLiveRowState::Blocker; });
}

bool GoLiveGate::canConfirm() const { return state_ == GoLiveState::Prompting && !hasBlocker(); }

bool GoLiveGate::undoMayStallAudience() const {
    return std::any_of(facts_.showReasons.begin(), facts_.showReasons.end(),
                       [](const std::string& s) { return s == "output" || s == "share"; });
}

bool GoLiveGate::busy() const {
    return state_ == GoLiveState::Saving || state_ == GoLiveState::StoppingTask || state_ == GoLiveState::SwitchingView ||
           state_ == GoLiveState::Entering;
}

bool GoLiveGate::finished() const {
    return state_ == GoLiveState::Done || state_ == GoLiveState::Refused || state_ == GoLiveState::Cancelled;
}

// ---- events -------------------------------------------------------------------------------------------------------

void GoLiveGate::refuse(std::string why) {
    state_ = GoLiveState::Refused;
    refusal_ = std::move(why);
    waiting_ = false;
}

void GoLiveGate::begin(const GoLiveFacts& facts) {
    *this = GoLiveGate{};
    facts_ = facts;
    if (!facts.projectOpen) {
        refuse("Open a project first: Perform shows the open project");
        return;
    }
    if (facts.performanceMode) {
        alreadyLive_ = true;
        state_ = GoLiveState::Done;
        return;
    }
    state_ = GoLiveState::Prompting;
}

GoLiveStep GoLiveGate::proceed() {
    // The view first, because it can fail and entry is then refused; performance mode is the last thing that happens.
    state_ = GoLiveState::SwitchingView;
    waiting_ = false;
    GoLiveStep s;
    s.kind = GoLiveStep::Kind::SetViewFull;
    s.tool = session::tool::view_set_mode;
    s.arguments = nlohmann::json{{"mode", "full"}};
    return s;
}

GoLiveStep GoLiveGate::update(const GoLiveFacts& facts) {
    if (state_ == GoLiveState::Idle || finished()) {
        return {};
    }
    facts_ = facts;
    if (!facts_.agentHoldsWriter) {
        stopping_ = false;
    }
    if (state_ == GoLiveState::Prompting) {
        if (facts_.performanceMode) { // someone else got there first
            alreadyLive_ = true;
            state_ = GoLiveState::Done;
            return {};
        }
        if (!facts_.projectOpen) {
            refuse("The project was closed");
            return {};
        }
        if (waiting_ && !hasBlocker()) {
            return proceed();
        }
    }
    return {};
}

GoLiveStep GoLiveGate::choose(GoLiveAction action) {
    if (state_ != GoLiveState::Prompting) {
        return {};
    }
    const auto offered = [&](GoLiveAction a) {
        for (const GoLiveRow& r : rows()) {
            if (std::find(r.actions.begin(), r.actions.end(), a) != r.actions.end()) {
                return true;
            }
        }
        return false;
    };
    switch (action) {
    case GoLiveAction::Cancel:
        state_ = GoLiveState::Cancelled;
        waiting_ = false;
        return {};
    case GoLiveAction::GoLiveUnsaved:
        if (offered(action)) {
            unsavedOk_ = true;
            saveError_.clear();
        }
        return {};
    case GoLiveAction::SaveAndGoLive: {
        if (!offered(action)) {
            return {};
        }
        state_ = GoLiveState::Saving;
        saveError_.clear();
        GoLiveStep s;
        s.kind = GoLiveStep::Kind::Save;
        s.tool = session::tool::project_save;
        return s;
    }
    case GoLiveAction::Wait:
        if (offered(action)) {
            waiting_ = true;
        }
        return {};
    case GoLiveAction::StopKeep:
    case GoLiveAction::StopUndo: {
        if (!offered(action)) {
            return {};
        }
        state_ = GoLiveState::StoppingTask;
        stopError_.clear();
        GoLiveStep s;
        s.kind = GoLiveStep::Kind::StopTask;
        s.keepChanges = action == GoLiveAction::StopKeep;
        return s;
    }
    case GoLiveAction::ReactSong:
    case GoLiveAction::ReactInput:
        if (offered(action)) {
            pickedInput_ = action == GoLiveAction::ReactInput;
        }
        return {};
    case GoLiveAction::Confirm:
        if (!canConfirm()) {
            return {};
        }
        return proceed();
    }
    return {};
}

GoLiveStep GoLiveGate::saveFinished(bool ok, const std::string& error) {
    if (state_ != GoLiveState::Saving) {
        return {};
    }
    state_ = GoLiveState::Prompting;
    if (ok) {
        unsavedOk_ = true; // the project is saved; the facts catch up on the next poll
        savedHere_ = true;
    } else {
        saveError_ = error.empty() ? "no reason given" : error;
    }
    return {};
}

GoLiveStep GoLiveGate::taskStopped(bool ok, const std::string& error) {
    if (state_ != GoLiveState::StoppingTask) {
        return {};
    }
    state_ = GoLiveState::Prompting;
    if (ok) {
        stopping_ = true; // accepted, not done: the sheet says so until the facts show no writer
    } else {
        stopError_ = error.empty() ? "no reason given" : error;
    }
    // On success the next `update` carries the control plane's new projection: no writer, no blocker.
    return {};
}

GoLiveStep GoLiveGate::viewSet(bool ok, const std::string& error) {
    if (state_ != GoLiveState::SwitchingView) {
        return {};
    }
    if (!ok) {
        refuse(fmt::format("The view could not be switched to Full ({}): not going live",
                           error.empty() ? "no reason given" : error));
        return {};
    }
    // An edit or a task may have begun while the view switched: the sheet comes back rather than entering over it.
    state_ = GoLiveState::Prompting;
    if (hasBlocker()) {
        return {};
    }
    state_ = GoLiveState::Entering;
    GoLiveStep s;
    s.kind = GoLiveStep::Kind::EnterPerformance;
    return s;
}

void GoLiveGate::entered() {
    if (state_ == GoLiveState::Entering) {
        state_ = GoLiveState::Done;
    }
}

} // namespace avgen::ui::studio
