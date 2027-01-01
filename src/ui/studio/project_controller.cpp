#include "ui/studio/project_controller.hpp"

#include "app/project_package.hpp"
#include "ai/tool_api.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/session/views.hpp"

#include <cctype>
#include <system_error>
#include <utility>

namespace avgen::ui::studio {

using nlohmann::json;
namespace fs = std::filesystem;
namespace tool = session::tool;

namespace {

CallOutcome outcomeOf(const api::CallResult& r) {
    if (r.success) {
        return CallOutcome::success(r.result.is_null() ? json::object() : r.result);
    }
    if (!r.error) {
        return CallOutcome::failure("INTERNAL", r.summary.empty() ? std::string("the call failed") : r.summary);
    }
    return CallOutcome::failure(ai::toolErrorCodeName(r.error->code), r.error->message, r.error->recovery,
                                r.error->details);
}

Severity severityOf(const FlowFailure& f) {
    return f.kind == FailureKind::InvalidRequest ? Severity::Warning : Severity::Error;
}

std::string nameOf(const fs::path& p) { return app::package::shownName(p); }

} // namespace

// The flows' port: the operator session's client and the controller's question slot.
class ProjectController::Port final : public ProjectPort {
public:
    explicit Port(ProjectController& owner) : owner_(&owner) {}

    void call(const ToolCall& c, std::function<void(CallOutcome)> done) override {
        if (c.tool == tool::project_save || c.tool == tool::project_save_as) {
            if (owner_->hooks_.beforeWrite) {
                owner_->hooks_.beforeWrite();
            }
        }
        if (c.tool == tool::project_close) {
            owner_->closingOurselves_ = true;
        }
        if (c.tool == tool::project_open || c.tool == tool::project_create) {
            const std::string path = c.arguments.value("path", std::string{});
            owner_->openingName_ = nameOf(path);
            // ADR-3072: an open is prepared first; the Opening surface shows meanwhile and Studio keeps drawing.
            if (c.tool == tool::project_open && owner_->hooks_.prepareOpen) {
                std::weak_ptr<bool> alive = owner_->alive_;
                owner_->hooks_.prepareOpen(path, [this, alive, held = c, done = std::move(done)](bool changed) mutable {
                    if (!alive.lock()) {
                        return;
                    }
                    if (changed && held.arguments.value("ifDirty", std::string{}) == "discard") {
                        held.arguments["ifDirty"] = "refuse";
                    }
                    issue(held, std::move(done));
                });
                return;
            }
        }
        issue(c, std::move(done));
    }

    void issue(const ToolCall& c, std::function<void(CallOutcome)> done) {
        std::weak_ptr<bool> alive = owner_->alive_;
        session::CallSpec spec;
        spec.onDone = [this, alive, done = std::move(done), tool = c.tool](const api::CallResult& r) {
            if (!alive.lock()) {
                return;
            }
            CallOutcome outcome = outcomeOf(r);
            ProjectHooks& hooks = owner_->hooks_;
            if (tool == tool::project_save && r.success && r.result.is_object() && r.result.value("pending", false) &&
                hooks.saveInFlight) {
                if (auto ticket = hooks.saveInFlight()) {
                    owner_->writing_.ticket = std::move(ticket);
                    owner_->writing_.done = done;
                    owner_->writing_.outcome = std::move(outcome);
                    return;
                }
            }
            done(std::move(outcome));
        };
        if (c.tool == tool::project_save && owner_->hooks_.saveOffFrame) {
            owner_->hooks_.saveOffFrame();
        }
        (void)owner_->client_->call(c.tool, c.arguments, std::move(spec));
    }

    void ask(const Ask& a, std::function<void(Answer)> done) override {
        owner_->ask_ = a;
        owner_->answerTo_ = std::move(done);
    }

    void finished(const FlowStep& last) override { owner_->finished(last); }

private:
    ProjectController* owner_;
};

ProjectController::ProjectController(session::SessionClient& client, StudioStore& store, app::RecentFiles& recent,
                                     std::vector<fs::path> exampleFiles, ProjectSettings settings,
                                     ProjectHooks hooks)
    : client_(&client)
    , store_(&store)
    , recent_(&recent)
    , settings_(std::move(settings))
    , hooks_(std::move(hooks))
    , alive_(std::make_shared<bool>(true))
    , port_(std::make_unique<Port>(*this))
    , runner_(*port_) {
    for (const fs::path& file : exampleFiles) {
        exampleFiles_.push_back(file.lexically_normal());
    }
    if (!hooks_.exists) {
        hooks_.exists = [](const fs::path& p) {
            std::error_code ec;
            return fs::exists(p, ec);
        };
    }
    if (!hooks_.now) {
        hooks_.now = [] { return std::int64_t{0}; };
    }
    store_->prefs.manualOnly = settings_.manualOnly;
    std::weak_ptr<bool> alive = alive_;
    store_->onWorkspaceChanged = [this, alive](const std::string& file, shell::WorkspaceId id) {
        if (alive.lock()) {
            workspaceChanged(file, id);
        }
    };
}

ProjectController::~ProjectController() {
    alive_.reset();
    store_->onWorkspaceChanged = nullptr;
}

bool ProjectController::isExample(const fs::path& file) const {
    const fs::path n = file.lexically_normal();
    for (const fs::path& e : exampleFiles_) {
        if (e == n) {
            return true;
        }
    }
    return false;
}

void ProjectController::setManualOnly(bool on) {
    settings_.manualOnly = on;
    store_->prefs.manualOnly = on;
}

bool ProjectController::keepForAfterSave(std::function<void()> request) {
    if (!saving()) {
        return false;
    }
    writing_.then = std::move(request); // the newest request is the one the person means
    return true;
}

void ProjectController::serviceWriting() {
    if (!saving() || !writing_.ticket->finished) {
        return;
    }
    Writing w = std::exchange(writing_, {});
    const bool saved = w.ticket->error.empty();
    w.done(saved ? std::move(w.outcome) : CallOutcome::failure("UNAVAILABLE", w.ticket->error));
    if (saved && w.then) {
        w.then();
    }
}

SessionFacts ProjectController::sessionFacts() const {
    SessionFacts f;
    f.projectOpen = store_->session.projectOpen();
    f.dirty = hooks_.dirtyNow ? f.projectOpen && hooks_.dirtyNow() : store_->session.dirty();
    f.projectName = nameOf(store_->session.project.file);
    f.hasAudio = projectState_.is_object() && projectState_.value("hasAudio", false);
    return f;
}

bool ProjectController::start(std::unique_ptr<ProjectFlow> flow, const char* what) {
    if (runner_.busy()) {
        return false;
    }
    failure_.reset();
    running_ = what;
    return runner_.run(std::move(flow));
}

bool ProjectController::allow(const fs::path& folder, const char* what) {
    if (folder.empty() || !hooks_.allowFolder) {
        return true; // the flow says "Choose where to keep the project" itself
    }
    const std::string refused = hooks_.allowFolder(folder);
    if (refused.empty()) {
        return true;
    }
    FlowFailure f;
    f.kind = FailureKind::CreateFailed;
    f.title = std::string("Couldn't ") + what + " there";
    f.error = ToolError{"PERMISSION_DENIED", refused, "Choose another folder", json{{"path", folder.string()}}};
    f.path = folder;
    failure_ = f;
    return false;
}

bool ProjectController::newProject(NewProjectRequest request) {
    if (keepForAfterSave([this, request] { (void)newProject(request); })) {
        return true;
    }
    if (runner_.busy() || !allow(request.location, "create the project")) {
        return false;
    }
    return start(makeNewProjectFlow(std::move(request), sessionFacts(), hooks_.exists), "new");
}

fs::path ProjectController::suggestedLocation() const {
    for (const app::RecentEntry& e : recent_->entries()) {
        if (isExample(e.path)) {
            continue;
        }
        // <location>/<Name>.avgen/<Name>.json: the location is the package's parent.
        const fs::path location = e.path.parent_path().parent_path();
        std::error_code ec;
        if (!location.empty() && fs::is_directory(location, ec)) {
            return location;
        }
    }
    return {};
}

bool ProjectController::open(const fs::path& given, bool example) {
    if (keepForAfterSave([this, given, example] { (void)open(given, example); })) {
        return true;
    }
    const std::optional<fs::path> found = projectAt(given); // ADR-3411: a package is opened by its project file
    if (!found) {
        return false;
    }
    const fs::path& file = *found;
    const bool isEx = example || isExample(file);
    // ADR-2666: a project the person opens (Open..., Recent, a file handed to Studio) may live anywhere, now that there
    // is no projects folder to read from (ADR-2660). Its folder is granted to the person's session, as New Project's
    // chosen location is (ADR-2662); examples are already readable and are not granted.
    if (!isEx && !runner_.busy() && !allowOpen(file)) {
        return false;
    }
    const fs::path copy = hooks_.recoveryFor ? hooks_.recoveryFor(file) : fs::path();
    if (!copy.empty() && !runner_.busy() && !allowOpen(copy)) {
        return false;
    }
    const std::string savedBy = !isEx && !runner_.busy() && hooks_.newerVersionOf ? hooks_.newerVersionOf(file) : std::string();
    return start(makeOpenFlow(OpenRequest{file, isEx, copy, savedBy}, sessionFacts()), "open");
}

// The project file of what the person chose, a package or a folder. None: the Open-failed sheet says why.
std::optional<fs::path> ProjectController::projectAt(const fs::path& given) {
    auto found = app::package::projectFileOf(given);
    if (found) {
        return *found;
    }
    if (!runner_.busy()) {
        FlowFailure f;
        f.kind = FailureKind::OpenFailed;
        f.title = "Couldn't open " + nameOf(given);
        f.error = ToolError{"NOT_FOUND", found.error().message, {}, json{{"path", given.string()}}};
        f.path = given;
        failure_ = std::move(f);
    }
    return std::nullopt;
}

bool ProjectController::offerNeverSaved(const fs::path& copy) {
    if (runner_.busy() || !allowOpen(copy)) {
        return false;
    }
    return start(makeOpenFlow(OpenRequest{copy, false, copy, {}}, sessionFacts()), "open");
}

bool ProjectController::allowOpen(const fs::path& file) {
    const fs::path folder = file.parent_path();
    std::error_code ec;
    if (folder.empty() || !hooks_.allowFolder || !fs::is_directory(folder, ec)) {
        return true; // a missing folder is the open flow's own NOT_FOUND
    }
    const std::string refused = hooks_.allowFolder(folder);
    if (refused.empty()) {
        return true;
    }
    FlowFailure f;
    f.kind = FailureKind::OpenFailed;
    f.title = "Couldn't open " + nameOf(file);
    f.error = ToolError{"PERMISSION_DENIED", refused, "Open another project", json{{"path", file.string()}}};
    f.path = file;
    failure_ = f;
    return false;
}

ProjectController::Handed ProjectController::openHanded(const fs::path& given, const std::string& refused) {
    const std::optional<fs::path> file = projectAt(given);
    if (!file) {
        return Handed::Refused; // the Open-failed sheet says why
    }
    const SessionSlice& s = store_->session;
    std::error_code ec;
    if (s.projectOpen() && (fs::path(s.project.file).lexically_normal() == file->lexically_normal() ||
                            fs::equivalent(s.project.file, *file, ec))) {
        return Handed::AlreadyOpen; // a second double click shows the project, and never reads it again over the work in it
    }
    if (!mayOpen(given, refused)) {
        return Handed::Refused;
    }
    if (open(*file)) {
        return Handed::Opening;
    }
    if (!failure_) {
        (void)mayOpen(given, "Finish what is open first");
    }
    return Handed::Refused;
}

bool ProjectController::mayOpen(const fs::path& given, const std::string& refused) {
    const std::string why = refused.empty() ? appState().open.reason : refused;
    if (why.empty()) {
        return true;
    }
    store_->notify({.severity = Severity::Warning, .title = "Couldn't open " + nameOf(given) + ": " + why + ".",
                    .source = "Project", .toast = true},
                   Clock::now());
    return false;
}

bool ProjectController::openRecent(const fs::path& file) {
    if (app::RecentFiles::presence(app::RecentEntry{file, {}}) == app::RecentPresence::Missing) {
        FlowFailure f;
        f.kind = FailureKind::OpenFailed;
        f.title = "Couldn't find " + nameOf(file);
        f.error = ToolError{"NOT_FOUND", "The project is not where it was: the drive or folder may have moved",
                            "Locate it, or remove it from Recent", json{{"path", file.string()}}};
        f.path = file;
        failure_ = f;
        return false;
    }
    return open(file);
}

bool ProjectController::close() {
    if (keepForAfterSave([this] { (void)close(); })) {
        return true;
    }
    lookForProject();
    return start(makeCloseFlow(sessionFacts()), "close");
}

void ProjectController::sayOnce(std::string text) {
    store_->notify({.severity = Severity::Warning,
                    .title = std::move(text),
                    .source = "Project",
                    .toast = true,
                    .overShow = true},
                   Clock::now());
}

void ProjectController::sayNotSaved() {
    if (std::string text = notSavedText(appState(), running_); !text.empty()) {
        sayOnce(std::move(text));
    }
}

bool ProjectController::refuseSave() {
    const AppState s = appState();
    if (!s.showActive && !s.perform && !runner_.busy()) {
        return false;
    }
    sayNotSaved();
    return true;
}

bool ProjectController::save() {
    if (keepForAfterSave([this] { (void)save(); })) {
        return true;
    }
    lookForProject();
    if (refuseSave()) {
        return false;
    }
    if (!followsWhen_.empty()) {
        sayNotSaved();
        return false;
    }
    SaveRequest r;
    r.example = isExample(store_->session.project.file);
    r.readOnly = store_->session.projectOpen() && !store_->session.project.writable;
    r.gone = toldGone_;
    return start(makeSaveFlow(r, hooks_.exists), "save");
}

ProjectController::Autosave ProjectController::autosave() {
    const SessionSlice& s = store_->session;
    if (!s.known || !s.projectOpen() || s.project.file.empty()) {
        return Autosave::Never;
    }
    lookForProject();
    if (!followsWhen_.empty()) {
        return Autosave::Later;
    }
    if (const bool example = isExample(s.project.file); example || !s.project.writable) {
        if (s.dirty()) {
            sayOnce(example ? "Not saved: this is an example. Use Save As to keep your changes."
                    : toldGone_ ? "Not saved: this project was renamed, moved or deleted while it was open. Save a copy to keep your changes."
                            : "Not saved: this project's folder cannot be written. Save a copy to keep your changes.");
        }
        return Autosave::Never;
    }
    if (s.dirty() && (store_->show.active || store_->show.performanceMode)) {
        if (!std::exchange(toldWaiting_, true)) {
            sayOnce("Not saved yet: Studio saves when the show stops.");
        }
        return Autosave::Later;
    }
    if (!s.dirty() || runner_.busy() || ask_.has_value() || !save()) {
        return Autosave::Later;
    }
    toldWaiting_ = false;
    return Autosave::Started;
}

bool ProjectController::saveAs(const fs::path& location, const std::string& name) {
    if (keepForAfterSave([this, location, name] { (void)saveAs(location, name); })) {
        return true;
    }
    if (refuseSave() || !allow(location, "save the project")) {
        return false;
    }
    return start(makeSaveAsFlow(location, name, hooks_.exists), "saveAs");
}

bool ProjectController::importFiles(ImportRequest request) {
    return start(makeImportFlow(std::move(request), sessionFacts()), "import");
}

bool ProjectController::check(const fs::path& given) {
    const std::optional<fs::path> found = projectAt(given);
    if (!found) {
        return false;
    }
    const fs::path& file = *found;
    // ADR-2666: checking a project reads it, so its folder is granted as an open's is.
    if (!isExample(file) && !runner_.busy() && !allowOpen(file)) {
        return false;
    }
    return start(makeCheckProjectFlow(file), "check");
}

std::uint64_t ProjectController::revisionKey() const {
    const SessionSlice& s = store_->session;
    return (s.generation << 40) ^ (s.revisions.project << 20) ^ s.revisions.scene ^ 1;
}

bool ProjectController::refreshAssets() {
    if (refreshInFlight_ || !store_->session.projectOpen()) {
        return false;
    }
    refreshInFlight_ = true;
    const std::uint64_t key = revisionKey();
    std::weak_ptr<bool> alive = alive_;
    session::CallSpec spec;
    spec.onDone = [this, alive, key](const api::CallResult& r) {
        if (!alive.lock()) {
            return;
        }
        refreshInFlight_ = false;
        if (r.success && key == revisionKey()) {
            assetReport_ = session::assetReportOf(r.result);
            assetKey_ = key;
            stateKey_ = 0; // its fixes belong to what was just found: project.get_state is read again
        }
    };
    (void)client_->call(tool::project_refresh_assets, json::object(), std::move(spec));
    return true;
}

bool ProjectController::importOutside(std::vector<std::string> files) {
    json args = json::object();
    if (!files.empty()) {
        args["files"] = std::move(files);
    }
    return repair(tool::project_localize_assets, std::move(args), "Couldn't import into the project");
}

bool ProjectController::applyFix(const std::string& id) {
    return repair(tool::project_apply_fix, json{{"ids", json::array({id})}}, "Couldn't make that repair");
}

bool ProjectController::allowLeftOut(const std::string& kind) {
    if (!hooks_.allowLeftOut || runner_.busy() || repairInFlight_ || saving() || !appState().allow.enabled) {
        return false;
    }
    allowing_ = kind;
    return true;
}

// At the start of a frame: what is allowed is put in place by reading the project again, and the frame that was being
// drawn when the button was pressed still points into what that replaces.
void ProjectController::serviceAllowed() {
    if (allowing_.empty()) {
        return;
    }
    const std::string why = hooks_.allowLeftOut(std::exchange(allowing_, {}));
    if (!why.empty()) {
        store_->notify({.severity = Severity::Error, .title = "Couldn't allow that: " + why, .source = "Project"}, Clock::now());
        return;
    }
    arrivedDismissed_ = true; // the person is at the list
    leftOut_ = hooks_.leftOut ? hooks_.leftOut() : std::vector<LeftOut>{};
    if (lastOpen_ && !lastOpen_->error && hooks_.currentOpenRecord) { // what the open said is older than this
        OpenRecord rec = hooks_.currentOpenRecord();
        rec.file = lastOpen_->file;
        lastOpen_ = std::move(rec);
    }
    assetReport_ = nullptr;
    stateKey_ = 0;
}

bool ProjectController::repair(const session::ToolId& toolId, json args, const char* failedTitle) {
    if (repairInFlight_ || runner_.busy() || !store_->session.projectOpen()) {
        return false;
    }
    repairInFlight_ = true;
    std::weak_ptr<bool> alive = alive_;
    const std::string title = failedTitle;
    session::CallSpec spec;
    spec.onDone = [this, alive, title](const api::CallResult& r) {
        if (!alive.lock()) {
            return;
        }
        repairInFlight_ = false;
        assetReport_ = nullptr; // the answer is older than the edit
        stateKey_ = 0;          // project.get_state is read again
        if (!r.success) {
            store_->notify({.severity = Severity::Error,
                            .title = title + (r.error ? ": " + r.error->message : std::string{}),
                            .source = "Project"},
                           Clock::now());
        } else if (r.result.is_object() && r.result.contains("notImported") && !r.result.at("notImported").empty()) {
            store_->notify({.severity = Severity::Warning,
                            .title = std::to_string(r.result.at("notImported").size()) +
                                     " file(s) are somewhere AV Gen may not read, so they stay outside the project",
                            .source = "Project"},
                           Clock::now());
        }
    };
    (void)client_->call(toolId, std::move(args), std::move(spec));
    return true;
}

bool ProjectController::setDirection(const std::string& field, std::string text) {
    return writeDirection(json{{"field", field}, {"text", std::move(text)}});
}

std::uint64_t ProjectController::documentId() {
    const std::string file = store_->session.project.file;
    if (file != documentFile_) {
        const bool saving = running_ == "save" || running_ == "saveAs";
        const bool renamed = !file.empty() && (saving || fs::path(file).lexically_normal().string() == savedTo_);
        if (!renamed) {
            ++documentId_;
        }
        documentFile_ = file;
    }
    return documentId_;
}

bool ProjectController::keepDirection(const std::string& field) {
    return writeDirection(json{{"field", field}, {"keep", true}});
}

bool ProjectController::withdrawApproval(const std::string& id) {
    if (!store_->session.projectOpen()) {
        return false;
    }
    std::weak_ptr<bool> alive = alive_;
    session::CallSpec spec;
    spec.onDone = [this, alive](const api::CallResult& r) {
        if (!alive.lock()) {
            return;
        }
        stateKey_ = 0; // project.get_state is read again
        if (!r.success) {
            store_->notify({.severity = Severity::Error,
                            .title = "Couldn't remove the approval" + (r.error ? ": " + r.error->message : std::string{}),
                            .source = "Project"},
                           Clock::now());
        }
    };
    (void)client_->call(tool::project_withdraw_approval, json{{"id", id}}, std::move(spec));
    return true;
}

// Several of these can be in flight at once (the person leaves one box and goes straight into the next): the client runs
// them in the order they were made.
bool ProjectController::writeDirection(json args) {
    if (!store_->session.projectOpen()) {
        return false;
    }
    ++directionInFlight_;
    std::weak_ptr<bool> alive = alive_;
    session::CallSpec spec;
    spec.onDone = [this, alive](const api::CallResult& r) {
        if (!alive.lock()) {
            return;
        }
        --directionInFlight_;
        stateKey_ = 0; // project.get_state is read again: the boxes show what the engine now holds
        if (!r.success) {
            store_->notify({.severity = Severity::Error,
                            .title = "Couldn't change the creative direction" + (r.error ? ": " + r.error->message : std::string{}),
                            .source = "Project"},
                           Clock::now());
        }
    };
    (void)client_->call(tool::project_write_creative_direction, std::move(args), std::move(spec));
    return true;
}

bool ProjectController::locate(const fs::path& from, const fs::path& to) {
    const std::optional<fs::path> found = projectAt(to);
    if (!found || !recent_->relocate(from, *found)) {
        return false;
    }
    (void)recent_->save();
    if (hooks_.recentMoved) {
        hooks_.recentMoved(from, *found);
    }
    return true;
}

bool ProjectController::removeRecent(const fs::path& file) {
    const fs::path gone = file; // `file` may be the entry's own
    if (!recent_->remove(gone)) {
        return false;
    }
    (void)recent_->save();
    if (hooks_.recentRemoved) {
        hooks_.recentRemoved(gone);
    }
    return true;
}

void ProjectController::answer(Answer a) {
    if (!ask_ || !answerTo_) {
        return;
    }
    // Save a Copy: the copy's folder (<location>/<Name>/<Name>.json) is where the person chose.
    if (a.choice == Choice::SaveACopy && !a.target.empty() &&
        !allow(a.target.parent_path().parent_path(), "save the copy")) {
        a = Answer{Choice::Cancel, {}};
    }
    ask_.reset();
    auto to = std::move(answerTo_);
    answerTo_ = nullptr;
    to(std::move(a));
}

void ProjectController::dismissFailure() {
    failure_.reset();
    if (lastOpen_ && lastOpen_->error) {
        lastOpen_.reset();
    }
}

bool ProjectController::takeReopenSheet() {
    const bool r = reopenSheet_;
    reopenSheet_ = false;
    return r;
}

// The shell lands every project that becomes current (StudioShell::draw, on the store's generation) through the rule
// below; a project this controller just created goes to Create (Edit when manual-only) through `takeLanding`.
void ProjectController::landOn(const fs::path& file, bool created) {
    (void)file;
    if (created) {
        LandingInput in;
        in.created = true;
        in.manualOnly = settings_.manualOnly;
        if (const shell::WorkspaceDef* def = shell::findWorkspace(landingWorkspace(in))) {
            landing_ = def->id;
        }
    }
}

std::optional<shell::WorkspaceId> ProjectController::takeLanding() {
    auto l = landing_;
    landing_.reset();
    return l;
}

shell::LandingRule ProjectController::landingRule() {
    std::weak_ptr<bool> alive = alive_;
    return [this, alive](const shell::LandingContext& c) -> std::optional<shell::WorkspaceId> {
        if (!alive.lock()) {
            return std::nullopt;
        }
        LandingInput in;
        in.created = c.event == shell::LandingEvent::NewProject;
        in.manualOnly = c.manualOnly;
        if (c.event == shell::LandingEvent::ReturnedFromPerform && c.leftForPerform) {
            in.returningFrom = std::string(shell::workspace(*c.leftForPerform).key);
        }
        if (store_->session.projectOpen()) {
            in.lastWorkspace = recent_->lastWorkspace(store_->session.project.file);
        }
        const shell::WorkspaceDef* def = shell::findWorkspace(landingWorkspace(in));
        return def != nullptr ? std::optional<shell::WorkspaceId>(def->id) : std::nullopt;
    };
}

void ProjectController::workspaceChanged(const std::string& file, shell::WorkspaceId id) {
    // The workspace each project was left in (plan Q-N8), for its next landing. Home and Perform are not places a
    // project is left in.
    if (file.empty() || id == shell::WorkspaceId::Home || id == shell::WorkspaceId::Perform) {
        return;
    }
    recent_->setLastWorkspace(file, std::string(shell::workspace(id).key));
    (void)recent_->save();
}

void ProjectController::finished(const FlowStep& step) {
    const std::string what = std::move(running_);
    running_.clear();
    openingName_.reset();
    ask_.reset();
    answerTo_ = nullptr;
    const auto now = Clock::now();
    switch (step.kind) {
    case StepKind::Done: {
        const FlowDone& d = step.done;
        if (d.home) {
            lastOpen_.reset();
            break;
        }
        if (!d.findings.is_null()) {
            check_ = d.findings;
        }
        if (!d.imported.empty()) {
            store_->notify({.severity = Severity::Success,
                            .title = "Imported " + std::to_string(d.imported.size()) + " file(s) into the project",
                            .source = "Project"},
                           now);
        }
        for (const FlowFailure& r : d.refused) {
            store_->notify({.severity = Severity::Warning, .title = r.title, .body = r.error.message,
                            .source = "Project"},
                           now);
        }
        for (const std::string& n : d.notices) {
            store_->notify({.severity = Severity::Warning, .title = n, .source = "Project"}, now);
        }
        if (d.recovered && hooks_.adoptRecovered) {
            hooks_.adoptRecovered(d.file);
        }
        if (!d.passedOver.empty() && hooks_.setAside) {
            hooks_.setAside(d.file, d.passedOver);
        }
        const bool becomesCurrent = what == "new" || what == "open" || what == "saveAs" ||
                                    (what == "save" && !d.file.empty());
        if (becomesCurrent && !d.file.empty()) {
            recent_->opened(d.file, hooks_.now());
            (void)recent_->save();
            if (hooks_.becameCurrent) {
                hooks_.becameCurrent(d.file);
            }
            expectedFile_ = d.file.lexically_normal().string();
            if (what == "new" || what == "open") {
                OpenRecord rec;
                rec.file = d.file;
                rec.warnings = d.warnings;
                rec.unresolved = d.unresolved;
                lastOpen_ = rec;
                degradedDismissed_ = false;
                arrivedDismissed_ = false;
                landOn(d.file, d.created);
            }
        } else if (what == "save" && hooks_.becameCurrent && !store_->session.project.file.empty()) {
            hooks_.becameCurrent(store_->session.project.file);
        }
        savedTo_ = (what == "save" || what == "saveAs") ? d.file.lexically_normal().string() : std::string{};
        if (what == "save" || what == "saveAs") {
            store_->notify({.severity = Severity::Success, .title = "Saved", .source = "Project", .toast = true},
                           now);
        }
        if (d.initialPrompt && hooks_.initialPrompt) {
            hooks_.initialPrompt(*d.initialPrompt);
        }
        break;
    }
    case StepKind::Failed:
        if (step.failure.kind == FailureKind::OpenFailed) {
            OpenRecord rec;
            rec.file = step.failure.path;
            rec.error = step.failure.error;
            lastOpen_ = rec;
        }
        failure_ = step.failure;
        store_->notify({.severity = severityOf(step.failure),
                        .title = step.failure.title,
                        .body = step.failure.error.message,
                        .source = "Project",
                        .toast = false},
                       now);
        break;
    case StepKind::Cancelled:
        if (step.cancelReason == "chooseAnotherName") {
            reopenSheet_ = true;
        }
        break;
    default:
        break;
    }
}

void ProjectController::lookForProject() {
    const auto now = Clock::now();
    askedGone_ = now;
    followsWhen_.clear();
    if (hooks_.followProject && !runner_.busy() && writing_.ticket == nullptr) {
        ProjectHooks::Followed followed = hooks_.followProject();
        if (followed.move) {
            const std::string was = store_->session.project.file;
            store_->projectMoved(*followed.move);
            const std::string file = store_->session.project.file;
            for (std::string* known : {&lastFile_, &documentFile_, &savedTo_, &expectedFile_}) {
                (void)followed.move->apply(*known);
            }
            if (lastOpen_) {
                (void)followed.move->apply(lastOpen_->file);
            }
            const std::string name = nameOf(file);
            const bool renamed = name != nameOf(was);
            store_->notify({.severity = Severity::Info,
                            .title = renamed ? "The project is now called " + name : name + " was moved",
                            .body = "AV Gen goes on with it in " + displayLocation(app::package::shownFolder(file), settings_.home) + ".",
                            .source = "Project",
                            .toast = true},
                           now);
            toldGone_ = false;
            return;
        }
        followsWhen_ = std::move(followed.waits);
    }
    if (hooks_.projectGone) {
        const std::string gone = hooks_.projectGone();
        if (!gone.empty() && !toldGone_) {
            store_->notify({.severity = Severity::Warning,
                            .title = followsWhen_.empty() ? "The project was renamed, moved or deleted" : "The project was renamed or moved",
                            .body = app::package::composed(gone),
                            .source = "Project"},
                           now);
        }
        toldGone_ = !gone.empty();
    }
}

void ProjectController::service() {
    serviceWriting();
    serviceAllowed();
    leftOut_ = hooks_.leftOut ? hooks_.leftOut() : std::vector<LeftOut>{};
    if (Clock::now() - askedGone_ >= (followsWhen_.empty() ? std::chrono::milliseconds(1000) : std::chrono::milliseconds(100))) {
        lookForProject();
    }
    const SessionSlice& s = store_->session;
    if (!s.known) {
        return;
    }
    const std::string file = s.projectOpen() ? fs::path(s.project.file).lexically_normal().string() : std::string{};
    if (file != lastFile_) {
        if (file.empty()) {
            if (wasOpen_ && !closingOurselves_ && !runner_.busy() && hooks_.otherActor) {
                if (std::string who = hooks_.otherActor(); !who.empty()) {
                    closedBy_ = std::move(who);
                }
            }
        } else if (file == expectedFile_) {
            expectedFile_.clear(); // ours: it has landed already
        } else if (!runner_.busy()) {
            // Opened elsewhere (the legacy menus, --project, the assistant): it lands by the same rule, and says who
            // when it was not the person.
            lastOpen_.reset();
            if (hooks_.currentOpenRecord) {
                OpenRecord rec = hooks_.currentOpenRecord();
                rec.file = file;
                lastOpen_ = std::move(rec);
            }
            degradedDismissed_ = false;
            arrivedDismissed_ = false;

            if (hooks_.otherActor) {
                if (std::string who = hooks_.otherActor(); !who.empty()) {
                    who[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(who[0])));
                    store_->notify({.severity = Severity::Info, .title = who + " opened " + nameOf(file),
                                    .source = "Project"},
                                   Clock::now());
                }
            }
        }
        lastFile_ = file;
        wasOpen_ = !file.empty();
        closingOurselves_ = false;
        projectState_ = nullptr;
        stateKey_ = 0;
        assetReport_ = nullptr;
    }
    // project.get_state for Overview, once per project revision; never in steady state.
    if (!file.empty()) {
        const std::uint64_t key = revisionKey();
        if (key != stateKey_ && !stateInFlight_) {
            stateKey_ = key;
            stateInFlight_ = true;
            std::weak_ptr<bool> alive = alive_;
            session::CallSpec spec;
            spec.onDone = [this, alive](const api::CallResult& r) {
                if (!alive.lock()) {
                    return;
                }
                stateInFlight_ = false;
                if (r.success) {
                    projectState_ = r.result;
                }
            };
            (void)client_->call(tool::project_get_state, json::object(), std::move(spec));
        }
    }
}

StudioFacts ProjectController::studioFacts() const {
    StudioFacts f;
    f.opening = openingName_;
    if (openingName_ && hooks_.openingStage) {
        f.openingStage = hooks_.openingStage(); // ADR-3072: the background open's stage
    }
    f.lastOpen = lastOpen_;
    f.degradedDismissed = degradedDismissed_;
    f.leftOut = leftOut_;
    f.arrivedDismissed = arrivedDismissed_;
    f.gone = toldGone_;
    f.followsWhen = followsWhen_;
    f.saving = running_ == "save" || running_ == "saveAs";
    if (failure_ && failure_->kind == FailureKind::SaveFailed) {
        f.saveError = failure_->error;
    }
    f.closedBy = closedBy_;
    f.exampleFiles = exampleFiles_;
    f.scratchRun = store_->workspace.scratch; // the person chose to work without a project (the shell's Home)
    f.perform = store_->show.performanceMode;
    f.jobsActive = static_cast<int>(store_->jobs.unfinished);
    f.agentTasksActive = store_->agents.active() != nullptr ? 1 : 0;
    return f;
}

AppState ProjectController::appState(bool compiling) const {
    StudioFacts f = studioFacts();
    f.compiling = compiling;
    if (!store_->session.known) {
        return deriveAppState(json(nullptr), f);
    }
    json info = infoJsonFromStore(*store_);
    // The info snapshot trails the engine by up to a poll period (250 ms): the live show state decides whether a show is running.
    if (hooks_.showActiveNow && info.contains("show") && info["show"].is_object()) {
        info["show"]["active"] = hooks_.showActiveNow();
    }
    // A "Check again" answer is newer than session.info until the project's revision moves (it bumps none itself).
    if (assetReport_.is_object() && assetKey_ == revisionKey() && info.at("project").is_object()) {
        for (const auto& [key, value] : assetReport_.items()) {
            info["project"][key] = value;
        }
    }
    return deriveAppState(info, f);
}

HomeModel ProjectController::home() const {
    HomeOptions o;
    o.now = hooks_.now();
    o.home = settings_.home;
    o.manualOnly = settings_.manualOnly;
    o.presence = hooks_.presence;
    return buildHome(recent_->entries(), o);
}

json infoJsonFromStore(const StudioStore& store) {
    const SessionSlice& s = store.session;
    json project{{"state", s.project.state},
                 {"file", s.project.file.empty() ? json(nullptr) : json(s.project.file)},
                 {"folder", s.project.folder.empty() ? json(nullptr) : json(s.project.folder)},
                 {"writable", s.project.writable},
                 {"hasComposition", s.project.hasComposition}};
    if (s.project.assets.is_object()) {
        for (const auto& [key, value] : s.project.assets.items()) {
            project[key] = value;
        }
    }
    json show{{"active", store.show.active},
              {"reasons", store.show.reasons},
              {"remainingSeconds", store.show.remainingSeconds ? json(*store.show.remainingSeconds) : json(nullptr)},
              {"gpuLock", nullptr}};
    if (store.show.gpuLock) {
        const session::GpuLockView& g = *store.show.gpuLock;
        show["gpuLock"] = json{{"held", g.held},
                               {"contended", g.contended},
                               {"holder", g.holderName.empty() && g.holderPid == 0
                                              ? json(nullptr)
                                              : json{{"pid", g.holderPid}, {"name", g.holderName}}}};
    }
    return json{{"project", std::move(project)},
                {"revisions", {{"project", s.revisions.project},
                               {"scene", s.revisions.scene},
                               {"savedAt", s.revisions.savedAt},
                               {"dirty", s.revisions.dirty}}},
                {"show", std::move(show)}};
}

} // namespace avgen::ui::studio
