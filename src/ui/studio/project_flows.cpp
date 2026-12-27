#include "ui/studio/project_flows.hpp"

#include "ui/session/tool_ids.gen.hpp"
#include "ui/studio/project_assets.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

namespace avgen::ui::studio {

using nlohmann::json;
namespace fs = std::filesystem;
namespace tool = session::tool;

const char* askKindName(AskKind kind) {
    switch (kind) {
    case AskKind::UnsavedChanges: return "unsavedChanges";
    case AskKind::ProjectExists: return "projectExists";
    case AskKind::ExampleFirstSave: return "exampleFirstSave";
    case AskKind::ReadOnlySave: return "readOnlySave";
    case AskKind::ReplaceMusic: return "replaceMusic";
    case AskKind::RecoveredCopy: return "recoveredCopy";
    }
    return "unsavedChanges";
}

const char* choiceName(Choice choice) {
    switch (choice) {
    case Choice::Save: return "save";
    case Choice::DontSave: return "dontSave";
    case Choice::Cancel: return "cancel";
    case Choice::OpenExisting: return "openExisting";
    case Choice::ChooseAnotherName: return "chooseAnotherName";
    case Choice::SaveIntoExample: return "saveIntoExample";
    case Choice::SaveACopy: return "saveACopy";
    case Choice::Replace: return "replace";
    case Choice::AsStem: return "asStem";
    case Choice::OpenRecovered: return "openRecovered";
    case Choice::OpenSaved: return "openSaved";
    }
    return "cancel";
}

const char* failureKindName(FailureKind kind) {
    switch (kind) {
    case FailureKind::InvalidRequest: return "invalidRequest";
    case FailureKind::SaveFailed: return "saveFailed";
    case FailureKind::CreateFailed: return "createFailed";
    case FailureKind::OpenFailed: return "openFailed";
    case FailureKind::ImportFailed: return "importFailed";
    case FailureKind::CheckFailed: return "checkFailed";
    case FailureKind::CloseFailed: return "closeFailed";
    }
    return "invalidRequest";
}

const char* stepKindName(StepKind kind) {
    switch (kind) {
    case StepKind::Call: return "call";
    case StepKind::Ask: return "ask";
    case StepKind::Done: return "done";
    case StepKind::Failed: return "failed";
    case StepKind::Cancelled: return "cancelled";
    }
    return "cancelled";
}

namespace {

FlowStep callStep(const session::ToolId& id, json arguments) {
    FlowStep s;
    s.kind = StepKind::Call;
    s.call = ToolCall{id, std::move(arguments)};
    return s;
}

FlowStep askStep(Ask ask) {
    FlowStep s;
    s.kind = StepKind::Ask;
    s.ask = std::move(ask);
    return s;
}

FlowStep doneStep(FlowDone done) {
    FlowStep s;
    s.kind = StepKind::Done;
    s.done = std::move(done);
    return s;
}

FlowStep failedStep(FailureKind kind, std::string title, ToolError error, fs::path path = {}) {
    FlowStep s;
    s.kind = StepKind::Failed;
    s.failure.kind = kind;
    s.failure.title = std::move(title);
    s.failure.previousLost = error.details.is_object() && error.details.value("previousLost", false);
    s.failure.error = std::move(error);
    s.failure.path = std::move(path);
    return s;
}

FlowStep invalid(std::string message, fs::path path = {}) {
    return failedStep(FailureKind::InvalidRequest, "Check the details", ToolError{"INVALID_ARGUMENTS", std::move(message), {}, nullptr},
                      std::move(path));
}

FlowStep cancelledStep(std::string reason = {}) {
    FlowStep s;
    s.kind = StepKind::Cancelled;
    s.cancelReason = std::move(reason);
    return s;
}

// An answer or outcome that arrives at a stage that did not ask for it: a driver bug, said rather than guessed at.
FlowStep outOfTurn(const char* what) {
    return failedStep(FailureKind::InvalidRequest, "Studio lost track of this step",
                      ToolError{"INTERNAL", std::string("the flow received ") + what + " it did not ask for", {}, nullptr});
}

std::string displayName(const fs::path& file) {
    const std::string stem = file.stem().string();
    return stem.empty() ? file.string() : stem;
}

ToolError errorOf(const CallOutcome& o) {
    return o.error ? *o.error : ToolError{"INTERNAL", "the call failed", {}, nullptr};
}

// The close gate, shared by every flow that replaces or closes the open project. It wraps ui::UnsavedChangesGate
// (ADR-440): Save, Don't save or Cancel; a save that fails or is cancelled abandons the whole flow.
class CloseGate {
public:
    enum class Result : std::uint8_t { Proceed, Step };

    // `out` is the step to emit when the answer is Step.
    Result begin(const SessionFacts& session, CloseIntent intent, FlowStep& out) {
        name_ = session.projectName;
        if (gate_.requestClose(intent, session.projectOpen && session.dirty)) {
            return Result::Proceed;
        }
        Ask ask;
        ask.kind = AskKind::UnsavedChanges;
        ask.title = "Unsaved changes";
        ask.body = unsavedChangesQuestion(intent, name_) + " If you don't save, your changes will be lost.";
        ask.choices = {Choice::Save, Choice::DontSave, Choice::Cancel};
        out = askStep(std::move(ask));
        return Result::Step;
    }
    [[nodiscard]] bool asking() const { return gate_.prompting(); }
    [[nodiscard]] bool saving() const { return gate_.state() == UnsavedChangesGate::State::AwaitingSave; }

    Result answer(const Answer& a, FlowStep& out) {
        switch (a.choice) {
        case Choice::Save:
            gate_.answer(UnsavedAnswer::Save);
            out = callStep(tool::project_save, json::object());
            return Result::Step;
        case Choice::DontSave:
            gate_.answer(UnsavedAnswer::Discard);
            (void)gate_.takeReady();
            discarded_ = true;
            return Result::Proceed;
        default:
            gate_.answer(UnsavedAnswer::Cancel);
            out = cancelledStep();
            return Result::Step;
        }
    }

    Result saved(const CallOutcome& o, FlowStep& out) {
        gate_.saveFinished(o.ok());
        if (gate_.takeReady()) {
            return Result::Proceed;
        }
        out = failedStep(FailureKind::SaveFailed,
                         "Couldn't save " + (name_.empty() ? std::string("the project") : name_) +
                             ", so nothing else was done",
                         errorOf(o));
        return Result::Step;
    }

    // API level 3's guard for the call that replaces or closes the project: "discard" only when the person said
    // Don't save; otherwise "refuse", so a project that became dirty after the question is refused, not lost.
    [[nodiscard]] const char* ifDirty() const { return discarded_ ? "discard" : "refuse"; }

private:
    UnsavedChangesGate gate_;
    std::string name_;
    bool discarded_ = false;
};

// ---- Open ----

class OpenFlow final : public ProjectFlow {
public:
    OpenFlow(OpenRequest request, SessionFacts session) : request_(std::move(request)), session_(std::move(session)) {}

    FlowStep start() override {
        FlowStep step;
        if (gate_.begin(session_, CloseIntent::OpenProject, step) == CloseGate::Result::Step) {
            return step;
        }
        return offer();
    }
    FlowStep onAnswer(const Answer& a) override {
        if (offering_) {
            offering_ = false;
            if (a.choice == Choice::OpenRecovered) {
                recovered_ = true;
                return open();
            }
            if (a.choice == Choice::OpenSaved) {
                passedOver_ = true;
                return open();
            }
            return cancelledStep();
        }
        if (!gate_.asking()) {
            return outOfTurn("an answer");
        }
        FlowStep step;
        if (gate_.answer(a, step) == CloseGate::Result::Step) {
            return step;
        }
        return offer();
    }
    FlowStep onCall(const CallOutcome& o) override {
        if (gate_.saving()) {
            FlowStep step;
            if (gate_.saved(o, step) == CloseGate::Result::Step) {
                return step;
            }
            return open();
        }
        if (!opening_) {
            return outOfTurn("a call result");
        }
        opening_ = false;
        if (!o.ok()) {
            return failedStep(FailureKind::OpenFailed, "Couldn't open " + displayName(request_.file), errorOf(o),
                              request_.file);
        }
        FlowDone done;
        done.recovered = recovered_;
        if (passedOver_) {
            done.passedOver = request_.recovery;
        }
        done.file = o.result.contains("file") && o.result.at("file").is_string()
                        ? fs::path(o.result.at("file").get<std::string>())
                        : request_.file;
        if (recovered_) {
            done.file = neverSaved() ? fs::path() : request_.file;
        }
        done.folder = done.file.parent_path();
        done.example = request_.example;
        if (const auto w = o.result.find("warnings"); w != o.result.end() && w->is_array()) {
            for (const json& line : *w) {
                if (line.is_string()) {
                    done.warnings.push_back(line.get<std::string>());
                }
            }
        }
        if (const auto u = o.result.find("unresolved"); u != o.result.end() && u->is_array()) {
            done.unresolved = *u;
        }
        return doneStep(std::move(done));
    }

private:
    [[nodiscard]] bool neverSaved() const { return request_.recovery == request_.file; }

    FlowStep offer() {
        if (request_.recovery.empty()) {
            return open();
        }
        offering_ = true;
        Ask ask;
        ask.kind = AskKind::RecoveredCopy;
        ask.title = "Recovered work";
        ask.path = request_.recovery;
        if (neverSaved()) {
            ask.body = "Studio closed unexpectedly while a project that had never been saved was open.";
            ask.choices = {Choice::OpenRecovered, Choice::Cancel};
        } else {
            ask.body = displayName(request_.file) +
                       " has a recovered version that is newer than the last saved one. Which do you want to open?";
            ask.choices = {Choice::OpenRecovered, Choice::OpenSaved, Choice::Cancel};
        }
        return askStep(std::move(ask));
    }

    FlowStep open() {
        opening_ = true;
        const fs::path& from = recovered_ ? request_.recovery : request_.file;
        return callStep(tool::project_open, json{{"path", from.string()}, {"ifDirty", gate_.ifDirty()}});
    }

    OpenRequest request_;
    SessionFacts session_;
    CloseGate gate_;
    bool opening_ = false;
    bool offering_ = false;
    bool recovered_ = false;
    bool passedOver_ = false;
};

// ---- Close ----

class CloseFlow final : public ProjectFlow {
public:
    explicit CloseFlow(SessionFacts session) : session_(std::move(session)) {}

    FlowStep start() override {
        if (!session_.projectOpen) {
            FlowDone done;
            done.home = true;
            return doneStep(std::move(done));
        }
        FlowStep step;
        if (gate_.begin(session_, CloseIntent::CloseProject, step) == CloseGate::Result::Step) {
            return step;
        }
        return close();
    }
    FlowStep onAnswer(const Answer& a) override {
        if (!gate_.asking()) {
            return outOfTurn("an answer");
        }
        FlowStep step;
        if (gate_.answer(a, step) == CloseGate::Result::Step) {
            return step;
        }
        return close();
    }
    FlowStep onCall(const CallOutcome& o) override {
        if (gate_.saving()) {
            FlowStep step;
            if (gate_.saved(o, step) == CloseGate::Result::Step) {
                return step;
            }
            return close();
        }
        if (!closing_) {
            return outOfTurn("a call result");
        }
        closing_ = false;
        if (!o.ok()) {
            return failedStep(FailureKind::CloseFailed, "Couldn't close the project", errorOf(o));
        }
        FlowDone done;
        done.home = true;
        return doneStep(std::move(done));
    }

private:
    FlowStep close() {
        closing_ = true;
        return callStep(tool::project_close, json{{"ifDirty", gate_.ifDirty()}});
    }

    SessionFacts session_;
    CloseGate gate_;
    bool closing_ = false;
};

// ---- Save / Save As ----

// A Save As goes ahead when the project already had files missing, and says which.
std::vector<std::string> missingNotice(const json& result) {
    const auto it = result.find("missing");
    if (it == result.end() || !it->is_array() || it->empty()) {
        return {};
    }
    std::string names;
    for (const json& file : *it) {
        names += (names.empty() ? "" : ", ") + fs::path(file.get<std::string>()).filename().string();
    }
    return {std::string(it->size() == 1 ? "Saved. This file was already missing: " : "Saved. These files were already missing: ") + names};
}

FlowStep existsQuestion(const fs::path& file, bool projectThere) {
    Ask ask;
    ask.kind = AskKind::ProjectExists;
    ask.path = file;
    if (projectThere) {
        ask.title = "A project called " + displayName(file) + " is already there";
        ask.body = "Open it, or choose another name. Nothing is overwritten.";
        ask.choices = {Choice::OpenExisting, Choice::ChooseAnotherName, Choice::Cancel};
    } else {
        ask.title = "A folder called " + file.parent_path().filename().string() + " is already there";
        ask.body = "A new project gets a folder of its own. Choose another name.";
        ask.choices = {Choice::ChooseAnotherName, Choice::Cancel};
    }
    return askStep(std::move(ask));
}

class SaveFlow final : public ProjectFlow {
public:
    SaveFlow(SaveRequest request, ExistsProbe exists) : request_(request), exists_(std::move(exists)) {}

    FlowStep start() override {
        if (request_.readOnly) {
            stage_ = Stage::AskingReadOnly;
            Ask ask;
            ask.kind = AskKind::ReadOnlySave;
            ask.title = "This project's folder cannot be written";
            ask.body = "Save a copy somewhere you can write, and keep working in the copy.";
            ask.choices = {Choice::SaveACopy, Choice::Cancel};
            return askStep(std::move(ask));
        }
        if (request_.example) {
            stage_ = Stage::AskingExample;
            Ask ask;
            ask.kind = AskKind::ExampleFirstSave;
            ask.title = "This is an example";
            ask.body = "Save a copy as your own project, or save into the example itself?";
            ask.choices = {Choice::SaveACopy, Choice::SaveIntoExample, Choice::Cancel};
            return askStep(std::move(ask));
        }
        return save();
    }
    FlowStep onAnswer(const Answer& a) override {
        switch (stage_) {
        case Stage::AskingReadOnly:
        case Stage::AskingExample:
            if (a.choice == Choice::SaveIntoExample && stage_ == Stage::AskingExample) {
                return save();
            }
            if (a.choice == Choice::SaveACopy) {
                if (a.target.empty()) {
                    return cancelledStep();
                }
                copy_ = a.target;
                if (exists_ && (exists_(copy_) || exists_(copy_.parent_path()))) {
                    stage_ = Stage::AskingExists;
                    return existsQuestion(copy_, exists_(copy_));
                }
                return saveAs();
            }
            return cancelledStep();
        case Stage::AskingExists:
            if (a.choice == Choice::OpenExisting) {
                // Opening the other project would drop this one's unsaved work; the person asked to save. Back to
                // the sheet, so they pick another name.
                return cancelledStep("chooseAnotherName");
            }
            return cancelledStep(a.choice == Choice::ChooseAnotherName ? "chooseAnotherName" : "");
        default:
            return outOfTurn("an answer");
        }
    }
    FlowStep onCall(const CallOutcome& o) override {
        if (stage_ != Stage::Saving) {
            return outOfTurn("a call result");
        }
        stage_ = Stage::Finished;
        if (!o.ok()) {
            return failedStep(FailureKind::SaveFailed, copy_.empty() ? "Couldn't save" : "Couldn't save the copy",
                              errorOf(o), copy_);
        }
        FlowDone done;
        if (const auto f = o.result.find("file"); f != o.result.end() && f->is_string()) {
            done.file = f->get<std::string>();
            done.folder = done.file.parent_path();
        }
        done.notices = missingNotice(o.result);
        return doneStep(std::move(done));
    }

private:
    enum class Stage : std::uint8_t { Start, AskingReadOnly, AskingExample, AskingExists, Saving, Finished };

    FlowStep save() {
        stage_ = Stage::Saving;
        return callStep(tool::project_save, json::object());
    }
    FlowStep saveAs() {
        stage_ = Stage::Saving;
        return callStep(tool::project_save_as, json{{"path", copy_.string()}, {"ifExists", "refuse"}});
    }

    SaveRequest request_;
    ExistsProbe exists_;
    Stage stage_ = Stage::Start;
    fs::path copy_;
};

class SaveAsFlow final : public ProjectFlow {
public:
    SaveAsFlow(fs::path location, std::string name, ExistsProbe exists)
        : location_(std::move(location)), name_(cleanProjectName(name)), exists_(std::move(exists)) {}

    FlowStep start() override {
        if (const std::string problem = projectNameProblem(name_); !problem.empty()) {
            return invalid(problem);
        }
        if (location_.empty()) {
            return invalid("Choose where to keep the project");
        }
        file_ = projectFileFor(location_, name_);
        if (exists_ && (exists_(file_) || exists_(file_.parent_path()))) {
            asking_ = true;
            return existsQuestion(file_, exists_(file_));
        }
        saving_ = true;
        return callStep(tool::project_save_as, json{{"path", file_.string()}, {"ifExists", "refuse"}});
    }
    FlowStep onAnswer(const Answer& a) override {
        if (!asking_) {
            return outOfTurn("an answer");
        }
        asking_ = false;
        return cancelledStep(a.choice == Choice::Cancel ? "" : "chooseAnotherName");
    }
    FlowStep onCall(const CallOutcome& o) override {
        if (!saving_) {
            return outOfTurn("a call result");
        }
        saving_ = false;
        if (!o.ok()) {
            return failedStep(FailureKind::SaveFailed, "Couldn't save " + name_, errorOf(o), file_);
        }
        FlowDone done;
        done.file = file_;
        done.folder = file_.parent_path();
        done.notices = missingNotice(o.result);
        return doneStep(std::move(done));
    }

private:
    fs::path location_;
    std::string name_;
    ExistsProbe exists_;
    fs::path file_;
    bool asking_ = false;
    bool saving_ = false;
};

// ---- Check ----

class CheckProjectFlow final : public ProjectFlow {
public:
    explicit CheckProjectFlow(fs::path file) : file_(std::move(file)) {}
    FlowStep start() override { return callStep(tool::project_validate, json{{"path", file_.string()}}); }
    FlowStep onAnswer(const Answer&) override { return outOfTurn("an answer"); }
    FlowStep onCall(const CallOutcome& o) override {
        if (!o.ok()) {
            return failedStep(FailureKind::CheckFailed, "Couldn't check " + displayName(file_), errorOf(o), file_);
        }
        FlowDone done;
        done.findings = o.result;
        return doneStep(std::move(done));
    }

private:
    fs::path file_;
};

// ---- New project ----

class NewProjectFlow final : public ProjectFlow {
public:
    NewProjectFlow(NewProjectRequest request, SessionFacts session, ExistsProbe exists)
        : request_(std::move(request)), session_(std::move(session)), exists_(std::move(exists)) {
        request_.name = cleanProjectName(request_.name);
    }

    FlowStep start() override {
        if (const std::string problem = projectNameProblem(request_.name); !problem.empty()) {
            return invalid(problem);
        }
        if (request_.location.empty()) {
            return invalid("Choose where to keep the project");
        }
        if (request_.start == StartingPoint::FromExample && request_.example.empty()) {
            return invalid("Choose the example to start from");
        }
        file_ = projectFileFor(request_.location, request_.name);
        // Studio's own check, before anything is replaced: main's project.save_as (the example path) overwrites
        // without asking, and a new project gets a folder of its own, so an existing folder is refused here.
        if (exists_ && (exists_(file_) || exists_(file_.parent_path()))) {
            stage_ = Stage::AskingExists;
            return existsQuestion(file_, exists_(file_));
        }
        return gateThenCreate();
    }

    FlowStep onAnswer(const Answer& a) override {
        if (open_) {
            return open_->onAnswer(a); // "Open it" handed the rest to an OpenFlow: its end is this flow's end
        }
        switch (stage_) {
        case Stage::AskingExists:
            if (a.choice == Choice::OpenExisting) {
                open_ = std::make_unique<OpenFlow>(OpenRequest{file_, false}, session_);
                return open_->start();
            }
            return cancelledStep(a.choice == Choice::ChooseAnotherName ? "chooseAnotherName" : "");
        case Stage::Gate: {
            FlowStep step;
            if (gate_.answer(a, step) == CloseGate::Result::Step) {
                return step;
            }
            return create();
        }
        default:
            return outOfTurn("an answer");
        }
    }

    FlowStep onCall(const CallOutcome& o) override {
        if (open_) {
            return open_->onCall(o);
        }
        switch (stage_) {
        case Stage::Gate: {
            FlowStep step;
            if (gate_.saved(o, step) == CloseGate::Result::Step) {
                return step;
            }
            return create();
        }
        case Stage::Creating:
            if (!o.ok() && o.error->is("CONFLICT") && fs::path(o.error->detailPath()) == file_) {
                // Something made the project between the sheet's check and the call: the same question, without
                // "Open it" (the close gate has already been answered for a create).
                stage_ = Stage::AskingExists;
                FlowStep q = existsQuestion(file_, true);
                std::erase(q.ask.choices, Choice::OpenExisting);
                q.ask.body = "Choose another name. Nothing is overwritten.";
                return q;
            }
            if (!o.ok()) {
                return failedStep(FailureKind::CreateFailed, "Couldn't create " + request_.name, errorOf(o), file_);
            }
            readWhere(o.result);
            return music();
        case Stage::OpeningExample:
            if (!o.ok()) {
                return failedStep(FailureKind::OpenFailed, "Couldn't open the example " + displayName(request_.example),
                                  errorOf(o), request_.example);
            }
            stage_ = Stage::SavingCopy;
            // Self-contained on API level 3: the scene and the assets the example uses are copied into the folder.
            return callStep(tool::project_save_as, json{{"path", file_.string()}, {"ifExists", "refuse"}});
        case Stage::SavingCopy:
            if (!o.ok()) {
                // The example is open, unchanged; the shell shows its Example banner. Nothing of the new project
                // was written.
                return failedStep(FailureKind::CreateFailed,
                                  "Couldn't save " + request_.name + ": you are in the example itself", errorOf(o),
                                  file_);
            }
            readWhere(o.result);
            notices_ = missingNotice(o.result);
            return music();
        case Stage::ImportingMusic:
            if (!o.ok()) {
                notices_.push_back("The music was not imported: " + errorOf(o).message);
            } else {
                imported_ = true;
                musicImported_ = true;
            }
            return nextStem();
        case Stage::ImportingStems:
            if (!o.ok()) {
                notices_.push_back("Could not add " + displayName(request_.stems[stemAt_ - 1]) + ": " +
                                   errorOf(o).message);
            } else {
                imported_ = true;
            }
            return nextStem();
        case Stage::Analysing:
            return analysed(o);
        case Stage::Using:
            if (!o.ok()) {
                notices_.push_back(analysisNotice(errorOf(o).message));
            }
            return save();
        case Stage::SavingImports:
            if (!o.ok()) {
                notices_.push_back("The music was added but the project was not saved: " + errorOf(o).message);
            }
            return finish();
        default:
            return outOfTurn("a call result");
        }
    }

private:
    enum class Stage : std::uint8_t { Start, AskingExists, Gate, Creating, OpeningExample, SavingCopy, ImportingMusic, ImportingStems, Analysing, Using, SavingImports };

    FlowStep gateThenCreate() {
        stage_ = Stage::Gate;
        FlowStep step;
        if (gate_.begin(session_, CloseIntent::NewProject, step) == CloseGate::Result::Step) {
            return step;
        }
        return create();
    }

    FlowStep create() {
        if (request_.start == StartingPoint::FromExample) {
            stage_ = Stage::OpeningExample;
            return callStep(tool::project_open, json{{"path", request_.example.string()}, {"ifDirty", gate_.ifDirty()}});
        }
        stage_ = Stage::Creating;
        return callStep(tool::project_create, json{{"path", file_.string()},
                                               {"scene", "empty"},
                                               {"ifExists", "refuse"},
                                               {"ifDirty", gate_.ifDirty()}});
    }

    void readWhere(const json& result) {
        if (const auto f = result.find("file"); f != result.end() && f->is_string()) {
            file_ = f->get<std::string>();
        }
        folder_ = file_.parent_path();
        if (const auto d = result.find("folder"); d != result.end() && d->is_string()) {
            folder_ = d->get<std::string>();
        }
    }

    FlowStep music() {
        if (request_.music.empty()) {
            return nextStem();
        }
        stage_ = Stage::ImportingMusic;
        return callStep(tool::asset_import_audio, json{{"file", request_.music.string()}});
    }

    // The stems go in one by one the way "Import stem" adds them to an open project: the same call, the same key
    // rule, the default role.
    FlowStep nextStem() {
        if (stemKeys_.empty() && !request_.stems.empty()) {
            stemKeys_ = stemKeysFor(request_.stems);
        }
        if (stemAt_ >= request_.stems.size()) {
            // ADR-3204: a new song gets its tempo, bar lines, sections and key worked out once, before the first save.
            if (musicImported_ && !analysisTried_) {
                analysisTried_ = true;
                stage_ = Stage::Analysing;
                return callStep(tool::audio_analyze_song, json::object());
            }
            return save();
        }
        stage_ = Stage::ImportingStems;
        const std::size_t i = stemAt_++;
        return callStep(tool::audio_import_stem, json{{"file", request_.stems[i].string()}, {"key", stemKeys_[i]}});
    }

    static std::string analysisNotice(const std::string& why) {
        return "The song was added but its tempo and sections were not worked out: " + why;
    }

    // audio.analyze_song answers at once with a job (poll it with job.status, a frame at a time) or, when everything
    // is already known, with the finished answer. Whatever happens, the project is still created.
    FlowStep analysed(const CallOutcome& o) {
        if (!o.ok()) {
            notices_.push_back(analysisNotice(errorOf(o).message));
            return save();
        }
        // analyze_song answers "done" (cached: no job) or a job's state; job.status answers the job's own record, whose
        // `error` is an object {code, message} once it failed.
        std::string state = o.result.value("state", std::string{});
        if (state == "done" || o.result.value("cached", false)) {
            state = "succeeded";
        }
        if (state == "queued" || state == "preparing" || state == "running") {
            stage_ = Stage::Analysing;
            if (const auto j = o.result.find("job"); j != o.result.end() && j->is_string()) {
                jobId_ = j->get<std::string>(); // analyze_song's answer; job.status's record has "id"
            }
            return callStep(tool::job_status, json{{"id", jobId_}});
        }
        if (state != "succeeded") {
            std::string why;
            if (const auto e = o.result.find("error"); e != o.result.end() && e->is_object()) {
                if (const auto m = e->find("message"); m != e->end() && m->is_string()) {
                    why = m->get<std::string>();
                }
            }
            if (why.empty()) {
                why = "the analysis " + (state.empty() ? std::string("did not finish") : state);
            }
            notices_.push_back(analysisNotice(why));
            return save();
        }
        stage_ = Stage::Using;
        return callStep(tool::audio_use_analysis, json::object());
    }

    // Saves what the imports changed; the flow ends after it.
    FlowStep save() {
        // Importing marks the project edited; a project just created from the sheet is saved, not "unsaved".
        if (stage_ != Stage::SavingImports && imported_) {
            stage_ = Stage::SavingImports;
            return callStep(tool::project_save, json::object());
        }
        return finish();
    }

    FlowStep finish() {
        FlowDone done;
        done.file = file_;
        done.folder = folder_;
        done.created = true;
        done.notices = std::move(notices_);
        if (request_.start == StartingPoint::Describe && !request_.description.empty()) {
            done.initialPrompt = request_.description;
        }
        return doneStep(std::move(done));
    }

    NewProjectRequest request_;
    SessionFacts session_;
    ExistsProbe exists_;
    CloseGate gate_;
    Stage stage_ = Stage::Start;
    fs::path file_;
    fs::path folder_;
    std::vector<std::string> notices_;
    std::vector<std::string> stemKeys_;
    std::size_t stemAt_ = 0;
    bool musicImported_ = false;
    bool analysisTried_ = false;
    std::string jobId_;
    bool imported_ = false; // something went in, so the project is edited and is saved before the flow ends
    std::unique_ptr<OpenFlow> open_;
};

std::string trim(const std::string& s) {
    const auto first = std::find_if_not(s.begin(), s.end(), [](unsigned char c) { return std::isspace(c) != 0; });
    const auto last = std::find_if_not(s.rbegin(), s.rend(), [](unsigned char c) { return std::isspace(c) != 0; });
    return first >= last.base() ? std::string{} : std::string(first, last.base());
}

} // namespace

std::string cleanProjectName(const std::string& name) { return trim(name); }

std::string projectNameProblem(const std::string& raw) {
    const std::string name = trim(raw);
    if (name.empty()) {
        return "Give the project a name";
    }
    if (name.size() > 120) {
        return "That name is too long: keep it under 120 characters";
    }
    if (name.front() == '.') {
        return "A project name cannot start with a dot";
    }
    if (name == "..") {
        return "Choose another name";
    }
    for (const unsigned char c : name) {
        if (c == '/' || c == '\\' || c == ':') {
            return "A project name cannot contain / \\ or :";
        }
        if (c < 0x20 || c == 0x7f) {
            return "A project name cannot contain control characters";
        }
    }
    return {};
}

fs::path projectFileFor(const fs::path& location, const std::string& name) {
    const std::string n = trim(name);
    return (location / n / (n + ".json")).lexically_normal();
}

std::unique_ptr<ProjectFlow> makeNewProjectFlow(NewProjectRequest request, SessionFacts session, ExistsProbe exists) {
    return std::make_unique<NewProjectFlow>(std::move(request), std::move(session), std::move(exists));
}

std::unique_ptr<ProjectFlow> makeOpenFlow(OpenRequest request, SessionFacts session) {
    return std::make_unique<OpenFlow>(std::move(request), std::move(session));
}

std::unique_ptr<ProjectFlow> makeCloseFlow(SessionFacts session) {
    return std::make_unique<CloseFlow>(std::move(session));
}

std::unique_ptr<ProjectFlow> makeSaveFlow(SaveRequest request, ExistsProbe exists) {
    return std::make_unique<SaveFlow>(request, std::move(exists));
}

std::unique_ptr<ProjectFlow> makeSaveAsFlow(fs::path location, std::string name, ExistsProbe exists) {
    return std::make_unique<SaveAsFlow>(std::move(location), std::move(name), std::move(exists));
}

std::unique_ptr<ProjectFlow> makeCheckProjectFlow(fs::path file) {
    return std::make_unique<CheckProjectFlow>(std::move(file));
}

std::string failureDetailsText(const FlowFailure& failure) {
    std::string out = failure.title + "\n";
    if (!failure.path.empty()) {
        out += "File: " + failure.path.string() + "\n";
    }
    out += "Error: " + failure.error.code + ": " + failure.error.message + "\n";
    if (!failure.error.recovery.empty()) {
        out += "What to do: " + failure.error.recovery + "\n";
    }
    if (!failure.error.details.is_null()) {
        out += "Details: " + failure.error.details.dump() + "\n";
    }
    return out;
}

std::string landingWorkspace(const LandingInput& in) {
    if (in.returningFrom && !in.returningFrom->empty()) {
        return *in.returningFrom;
    }
    if (in.created) {
        return in.manualOnly ? kWorkspaceInspect : kWorkspaceCreate;
    }
    if (in.lastWorkspace && !in.lastWorkspace->empty()) {
        if (in.manualOnly && *in.lastWorkspace == kWorkspaceCreate) {
            return kWorkspaceOverview;
        }
        return *in.lastWorkspace;
    }
    return kWorkspaceOverview;
}

// ---- FlowRunner ----

bool FlowRunner::run(std::unique_ptr<ProjectFlow> flow) {
    if (flow_ != nullptr || flow == nullptr) {
        return false;
    }
    flow_ = std::move(flow);
    advance(flow_->start());
    return true;
}

void FlowRunner::advance(FlowStep step) {
    if (step.finished()) {
        flow_.reset();
        ++generation_;
        port_->finished(step);
        return;
    }
    const std::uint64_t gen = generation_;
    // Each continuation checks it is still this flow's: an answer that arrives after the flow ended (a sheet that
    // outlived it) is dropped, never fed to the next flow.
    switch (step.kind) {
    case StepKind::Call:
        port_->call(step.call, [this, gen](CallOutcome o) {
            if (gen == generation_ && flow_) {
                advance(flow_->onCall(o));
            }
        });
        return;
    case StepKind::Ask:
        port_->ask(step.ask, [this, gen](Answer a) {
            if (gen == generation_ && flow_) {
                advance(flow_->onAnswer(a));
            }
        });
        return;
    default:
        return;
    }
}

} // namespace avgen::ui::studio
