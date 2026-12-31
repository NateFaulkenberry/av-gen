#include "ui/studio/store.hpp"

#include <algorithm>
#include <utility>

#include <unistd.h>

namespace avgen::ui::studio {

std::size_t NotificationsSlice::unread() const {
    return static_cast<std::size_t>(std::count_if(history.begin(), history.end(), [](const Notification& n) {
        return !n.read;
    }));
}

std::vector<const Notification*> NotificationsSlice::toasts(Clock::time_point now) const {
    std::vector<const Notification*> out;
    for (auto it = history.rbegin(); it != history.rend() && out.size() < kMaxToasts; ++it) {
        if (it->toast && now < it->toastUntil) {
            out.push_back(&*it);
        }
    }
    std::reverse(out.begin(), out.end());
    return out;
}

const AgentTask* AgentsSlice::active() const {
    for (const AgentTask& t : tasks) {
        if (!t.finished) {
            return &t;
        }
    }
    return nullptr;
}

const AgentTask* AgentsSlice::writer() const {
    for (const AgentTask& t : tasks) {
        if (t.holdsWriter()) {
            return &t;
        }
    }
    return nullptr;
}

int AgentsSlice::needsYou() const {
    int n = 0;
    for (const AgentTask& t : tasks) {
        n += t.needsYou;
    }
    return n;
}

void StudioStore::resetProjectState() {
    // Field by field rather than `= ProjectWorkspaceState{}`: the selection is cleared in place, because the world
    // editor holds a reference to it (ADR-2364).
    ProjectWorkspaceState& p = workspace.project;
    p.selection.clear();
    p.subject = {};
    p.view = ViewChoice::Full;
    seenSelection_ = p.selection.version();
    workspace.generation = session.generation;
    ++p.selectionVersion;
}

bool StudioStore::applyInfo(const session::SessionInfoView& info) {
    if (movedLast_ && info.project.file != session.project.file) { // read before the move
        session::SessionInfoView now = info;
        if (std::exchange(movedLast_, std::nullopt)->apply(now.project.file) && now.project.file == session.project.file) {
            now.project.folder = session.project.folder;
            now.project.writable = session.project.writable;
            return applyInfo(now);
        }
    }
    movedLast_.reset();
    const bool otherProject = !session.known || session.project.file != info.project.file ||
                              session.project.state != info.project.state;
    session.known = true;
    session.project = info.project;
    session.revisions = info.revisions;
    session.transaction = info.transaction;
    session.timePolicy = info.timePolicy.effective;
    session.renderTime = info.timePolicy.renderTime;
    session.apiLevel = info.apiLevel;
    show.active = info.show.active;
    show.reasons = info.show.reasons;
    show.remainingSeconds = info.show.remainingSeconds;
    show.gpuLock = info.show.gpuLock;
    if (otherProject) {
        ++session.generation;
        resetProjectState();
        // Leaving a project goes Home; arriving is the landing rule's (the shell asks LandingRules).
        if (!session.project.open() && !(workspace.scratch && workspace.current == shell::WorkspaceId::Advanced)) {
            workspace.current = shell::WorkspaceId::Home;
            workspace.leftForPerform.reset();
        }
    }
    (void)availability.refresh(info, session.generation);
    bump();
    return otherProject;
}

void StudioStore::projectMoved(const FolderMove& move) {
    const std::string was = session.project.file;
    if (!move.apply(session.project.file)) {
        return;
    }
    move.apply(session.project.folder);
    session.project.writable = ::access(move.to.c_str(), W_OK) == 0;
    movedLast_ = move;
    if (auto memory = prefs.lastWorkspaceByProject.extract(was); !memory.empty()) {
        memory.key() = session.project.file;
        prefs.lastWorkspaceByProject.erase(session.project.file);
        prefs.lastWorkspaceByProject.insert(std::move(memory));
    }
    bump();
}

bool StudioStore::noteEngineGeneration(std::uint64_t engineGeneration) {
    if (engineGeneration_ && *engineGeneration_ == engineGeneration) {
        return false;
    }
    const bool first = !engineGeneration_;
    engineGeneration_ = engineGeneration;
    if (first) {
        return false; // the generation the store started with, not a switch
    }
    ++session.generation;
    resetProjectState();
    bump();
    return true;
}

void StudioStore::applyJobs(const session::JobFeed& feed) {
    jobs.jobs = feed.jobs();
    jobs.unfinished = feed.unfinished();
    if (const session::JobEntry* h = feed.headline()) {
        jobs.headline = *h;
    } else {
        jobs.headline.reset();
    }
    bump();
}

std::uint64_t StudioStore::notify(Notification n, Clock::time_point now) {
    n.id = notifications.nextId++;
    n.raised = now;
    n.toastUntil = now + NotificationsSlice::kToastFor;
    n.read = false;
    notifications.history.push_back(std::move(n));
    while (notifications.history.size() > NotificationsSlice::kHistory) {
        notifications.history.pop_front();
    }
    bump();
    return notifications.history.back().id;
}

void StudioStore::dismissToast(std::uint64_t id) {
    for (Notification& n : notifications.history) {
        if (n.id == id) {
            n.toast = false;
            bump();
            return;
        }
    }
}

void StudioStore::markAllRead() {
    for (Notification& n : notifications.history) {
        n.read = true;
    }
    bump();
}

void StudioStore::clearNotifications() {
    notifications.history.clear();
    bump();
}

void StudioStore::setScratch(bool on) {
    workspace.scratch = on;
    if (!on && !session.project.open()) {
        workspace.current = shell::WorkspaceId::Home;
    }
    bump();
}

bool StudioStore::setWorkspace(shell::WorkspaceId id) {
    const bool open = session.project.open();
    if (id == shell::WorkspaceId::Home) {
        if (open) {
            return false;
        }
    } else if (!open && !(workspace.scratch && id == shell::WorkspaceId::Advanced)) {
        return false;
    }
    if (id == workspace.current) {
        return true;
    }
    // F-3 (ADR-2416): while performance mode is on, Perform is left only by turning it off (Leave Perform): no
    // shortcut, palette entry or landing rule can drop the performer out of a show.
    if (workspace.current == shell::WorkspaceId::Perform && show.performanceMode) {
        return false;
    }
    if (id == shell::WorkspaceId::Perform) {
        workspace.leftForPerform = workspace.current;
    } else if (workspace.current == shell::WorkspaceId::Perform) {
        workspace.leftForPerform.reset();
    }
    workspace.current = id;
    if (open && shell::workspace(id).kind == shell::WorkspaceKind::Workspace && !session.project.file.empty()) {
        prefs.lastWorkspaceByProject[session.project.file] = id;
        if (onWorkspaceChanged) {
            onWorkspaceChanged(session.project.file, id);
        }
    }
    bump();
    return true;
}

void StudioStore::selectionChanged() {
    ProjectWorkspaceState& p = workspace.project;
    seenSelection_ = p.selection.version();
    if (p.selection.empty()) {
        // An emptied scene selection takes a scene subject with it; an element of the flattened scene too, because
        // that is the legacy World panel's scene selection (a click on the sky cleared it). An asset, a stem or a
        // result stays: they were opened, not selected.
        if (p.subject.kind == InspectedSubject::Kind::Scene || p.subject.kind == InspectedSubject::Kind::Element) {
            p.subject = {};
        }
    } else {
        p.subject = InspectedSubject{InspectedSubject::Kind::Scene, p.selection.primaryRef(), {}};
    }
    ++p.selectionVersion;
    bump();
}

void StudioStore::select(std::vector<SelectionRef> refs) {
    workspace.project.selection.set(std::move(refs));
    selectionChanged();
}

void StudioStore::addToSelection(SelectionRef ref) {
    workspace.project.selection.add(std::move(ref));
    selectionChanged();
}

void StudioStore::toggleSelected(SelectionRef ref) {
    workspace.project.selection.toggle(std::move(ref));
    selectionChanged();
}

void StudioStore::clearSelection() {
    workspace.project.selection.clear();
    selectionChanged();
}

bool StudioStore::syncSelection() {
    if (workspace.project.selection.version() == seenSelection_) {
        return false;
    }
    selectionChanged();
    return true;
}

void StudioStore::inspect(InspectedSubject subject) {
    // A direct write to the selection not yet caught up would otherwise replace this subject at the next sync.
    (void)syncSelection();
    workspace.project.subject = std::move(subject);
    ++workspace.project.selectionVersion;
    bump();
}

} // namespace avgen::ui::studio
