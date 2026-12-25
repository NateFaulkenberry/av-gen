#include "app/edit_system.hpp"

#include "app/engine.hpp"
#include "core/log.hpp"

#include <algorithm>

namespace avgen::app {

const std::vector<EditAction>& editActions() {
    static const std::vector<EditAction> all = {
        EditAction::Undo,      EditAction::Redo,   EditAction::Cut,
        EditAction::Copy,      EditAction::Paste,  EditAction::Duplicate,
        EditAction::Delete,    EditAction::SelectAll, EditAction::SelectNone,
    };
    return all;
}

const char* editActionName(EditAction action) {
    switch (action) {
    case EditAction::Undo:       return "Undo";
    case EditAction::Redo:       return "Redo";
    case EditAction::Cut:        return "Cut";
    case EditAction::Copy:       return "Copy";
    case EditAction::Paste:      return "Paste";
    case EditAction::Duplicate:  return "Duplicate";
    case EditAction::Delete:     return "Delete";
    case EditAction::SelectAll:  return "Select All";
    case EditAction::SelectNone: return "Select None";
    }
    return "Edit";
}

const char* editActionShortcut(EditAction action) {
    // Written the way Dear ImGui renders a menu shortcut, and the only place these strings live:
    // the dispatcher answers to the same set, so the menu cannot advertise a key nothing handles.
    switch (action) {
    case EditAction::Undo:       return "Cmd+Z";
    case EditAction::Redo:       return "Shift+Cmd+Z";
    case EditAction::Cut:        return "Cmd+X";
    case EditAction::Copy:       return "Cmd+C";
    case EditAction::Paste:      return "Cmd+V";
    case EditAction::Duplicate:  return "Cmd+D";
    case EditAction::Delete:     return "Del";
    case EditAction::SelectAll:  return "Cmd+A";
    case EditAction::SelectNone: return "Shift+Cmd+A";
    }
    return "";
}

// ---- clipboard ----------------------------------------------------------------------------------

void Clipboard::set(ClipboardPayload payload) { payload_ = std::move(payload); }

void Clipboard::clear() { payload_ = ClipboardPayload{}; }

bool Clipboard::holds(std::string_view type) const {
    return !payload_.empty() && payload_.type == type;
}

// ---- the system ---------------------------------------------------------------------------------

void EditSystem::addContext(EditContext& context) {
    if (std::find(contexts_.begin(), contexts_.end(), &context) == contexts_.end()) {
        contexts_.push_back(&context);
    }
}

void EditSystem::removeContext(const EditContext& context) {
    std::erase(contexts_, &context);
    if (focus_ == &context) {
        focus_ = nullptr;
    }
}

void EditSystem::setFocus(EditContext* context) { focus_ = context; }

EditContext* EditSystem::contextFor(EditAction action) const {
    // The focused editor first, because the user's attention is the best available statement of
    // which document an ambiguous action means. Then registration order, so an action still lands
    // when nothing is focused -- a menu click does not move the focus, and an action that did
    // nothing because a panel was not clicked first would read as a bug.
    if (focus_ != nullptr && focus_->canEdit(action)) {
        return focus_;
    }
    for (EditContext* context : contexts_) {
        if (context != nullptr && context->canEdit(action)) {
            return context;
        }
    }
    return nullptr;
}

void EditSystem::report(const ui::EditApply& applied, const char* what) {
    // An undo that could only restore four of five nodes has to say so -- and one that restored
    // nothing at all especially. This was being discarded, so an undo against a session with no
    // composition reported success and changed nothing, which is the worst available outcome: the
    // user believes the edit is back.
    if (applied.ok()) {
        return;
    }
    for (const std::string& problem : applied.problems) {
        log::warn("{}: {}", what, problem);
    }
}

void EditSystem::announceSelection(const std::vector<std::string>& names) {
    // Every context, not just the focused one: the command may have come from an editor the user
    // has since left, and an undo must put back what that edit had selected. A context that does
    // not recognise the names ignores them.
    for (EditContext* context : contexts_) {
        if (context != nullptr) {
            context->editSelectionRestored(names);
        }
    }
}

bool EditSystem::writesProject(EditAction action) {
    switch (action) {
    case EditAction::Undo:
    case EditAction::Redo:
    case EditAction::Cut:
    case EditAction::Paste:
    case EditAction::Duplicate:
    case EditAction::Delete: return true;
    case EditAction::Copy:
    case EditAction::SelectAll:
    case EditAction::SelectNone: return false;
    }
    return true;
}

bool EditSystem::canExecute(EditAction action) const {
    // Not asked of the write gate: "could this do something" is about the history and the editors. The menu reads the
    // gate itself (to say why), and the keyboard reaches `execute`, which refuses and counts it.
    switch (action) {
    case EditAction::Undo:
        return history_.canUndo();
    case EditAction::Redo:
        return history_.canRedo();
    default:
        break;
    }
    return contextFor(action) != nullptr;
}

bool EditSystem::writesProjectNow(EditAction action) const {
    // ADR-3271: undoing or redoing a pencil drawing writes nothing in the project, so the writer's guard does not hold it.
    if (action == EditAction::Undo && history_.undoIsExternalOnly()) {
        return false;
    }
    if (action == EditAction::Redo && history_.redoIsExternalOnly()) {
        return false;
    }
    return writesProject(action);
}

bool EditSystem::execute(EditAction action, Engine& engine) {
    if (writesProjectNow(action)) {
        if (const std::string why = writeRefusal(); !why.empty()) {
            ++refusedWrites_;
            log::info("edit refused ({}): {}", editActionName(action), why);
            return false;
        }
    }
    // Undo and redo are the system's own: they act on the history rather than on a document, and no
    // editor is entitled to a private answer about them. This is what makes history global -- an
    // undo takes back the last edit whoever made it, which is the one thing a user is certain of.
    if (action == EditAction::Undo) {
        if (!history_.canUndo()) {
            return false;
        }
        std::vector<std::string> selection;
        const std::string label = history_.undoLabel();
        report(history_.undo(engine, &selection), "undo");
        lastReplayNote_ = "undo: " + label;
        log::info("{}", lastReplayNote_);
        announceSelection(selection);
        return true;
    }
    if (action == EditAction::Redo) {
        if (!history_.canRedo()) {
            return false;
        }
        std::vector<std::string> selection;
        const std::string label = history_.redoLabel();
        report(history_.redo(engine, &selection), "redo");
        lastReplayNote_ = "redo: " + label;
        log::info("{}", lastReplayNote_);
        announceSelection(selection);
        return true;
    }

    EditContext* context = contextFor(action);
    if (context == nullptr) {
        return false;
    }
    return context->doEdit(action, engine, *this);
}

std::size_t EditSystem::jumpTo(std::size_t depth, Engine& engine) {
    const std::size_t reachable = history_.undoSize() + history_.redoSize();
    depth = std::min(depth, reachable);
    std::size_t steps = 0;
    // Bounded by the number of commands that exist, so a target that cannot be reached -- an undo
    // that refuses, a command whose apply fails -- stops rather than spinning.
    while (history_.undoSize() > depth && history_.canUndo()) {
        if (!execute(EditAction::Undo, engine)) {
            break;
        }
        ++steps;
    }
    while (history_.undoSize() < depth && history_.canRedo()) {
        if (!execute(EditAction::Redo, engine)) {
            break;
        }
        ++steps;
    }
    return steps;
}

std::string EditSystem::menuLabel(EditAction action) const {
    const std::string name = editActionName(action);
    // Undo and redo name the command they would act on, so the menu says what will happen rather
    // than inviting the user to find out. Everything else is already its own description.
    // A long label (an assistant iteration carries the person's whole request) is cut at a character boundary.
    const auto brief = [](const std::string& label) {
        constexpr std::size_t kMax = 48;
        if (label.size() <= kMax) {
            return label;
        }
        std::size_t cut = kMax;
        while (cut > 0 && (static_cast<unsigned char>(label[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        return label.substr(0, cut) + "...";
    };
    if (action == EditAction::Undo && history_.canUndo()) {
        return name + " " + brief(history_.undoLabel());
    }
    if (action == EditAction::Redo && history_.canRedo()) {
        return name + " " + brief(history_.redoLabel());
    }
    return name;
}

// ---- project revisions (ADR-2154) --------------------------------------------------------------

EditSystem::EditSystem() {
    history_.setObserver([this](ui::EditHistory::Change change, const ui::EditCommand* command, bool applied) {
        historyChanged(change, command, applied);
    });
}

void EditSystem::attach(Engine* engine) {
    engine_ = engine;
    stateRevisions_.clear();
    if (engine_ != nullptr) {
        epoch_ = engine_->unrecordedEpoch();
        stateRevisions_[history_.stateId()] = engine_->revisions().project;
    }
}

void EditSystem::clearHistory() { history_.clear(); }

std::optional<std::uint64_t> EditSystem::savedState() const {
    if (engine_ == nullptr) {
        return std::nullopt;
    }
    const std::uint64_t saved = engine_->revisions().savedAt;
    for (const auto& [state, revision] : stateRevisions_) {
        if (revision == saved) {
            return state;
        }
    }
    return std::nullopt;
}

namespace {

// A command that changes the composition's structure rather than only parameter values.
bool touchesScene(const ui::EditCommand& c) {
    return !c.parents.empty() || !c.heroes.empty() || !c.added.empty() || !c.removed.empty() || c.lights != nullptr ||
           c.effects != nullptr || c.cameras != nullptr || c.staging != nullptr || c.materialTextures != nullptr ||
           c.contacts != nullptr;
}

} // namespace

void EditSystem::historyChanged(ui::EditHistory::Change change, const ui::EditCommand* command, bool applied) {
    if (engine_ == nullptr) {
        return;
    }
    if (engine_->unrecordedEpoch() != epoch_) {
        // Something changed the project outside this history (or a new document arrived): what the
        // states remember is about a project that no longer exists.
        stateRevisions_.clear();
        epoch_ = engine_->unrecordedEpoch();
    }
    const std::uint64_t state = history_.stateId();
    if (change == ui::EditHistory::Change::Clear) {
        // A project boundary; the load reset the revisions, and the new base state is that document.
        stateRevisions_.clear();
        stateRevisions_[state] = engine_->revisions().project;
        return;
    }
    if (command != nullptr && command->externalOnly()) {
        // A drawing (ADR-3271): the document is as it was, so the revision stays and the new state is that revision.
        if (change == ui::EditHistory::Change::Push) {
            stateRevisions_[state] = engine_->revisions().project;
        }
        return;
    }
    const RevisionScope scope =
        command != nullptr && touchesScene(*command) ? RevisionScope::Scene : RevisionScope::Project;
    const bool replay = change == ui::EditHistory::Change::Undo || change == ui::EditHistory::Change::Redo;
    if (replay && applied) {
        if (const auto known = stateRevisions_.find(state); known != stateRevisions_.end()) {
            engine_->setProjectRevision(known->second, scope == RevisionScope::Scene);
            return;
        }
    }
    // A new state, or one this history cannot vouch for (an undo that could not fully apply).
    const std::uint64_t revision = engine_->bumpProjectRevisionFromHistory(scope);
    if (applied) {
        stateRevisions_[state] = revision;
    } else {
        stateRevisions_.erase(state);
    }
}

} // namespace avgen::app
