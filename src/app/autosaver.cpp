#include "app/autosaver.hpp"

#include "api/open_for_write.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "core/project_folder.hpp"

#include <chrono>
#include <fstream>
#include <thread>

#include <unistd.h>

namespace avgen::app {

namespace fs = std::filesystem;

namespace {
nlohmann::json readJsonFile(const fs::path& file) {
    std::ifstream in(file);
    return in ? nlohmann::json::parse(in, nullptr, false) : nlohmann::json();
}
} // namespace

fs::path Autosaver::sceneFile() const {
    if (!engine_.compositionPath().empty()) {
        return engine_.compositionPath();
    }
    return project_.empty() ? fs::path() : project_.parent_path() / (project_.stem().string() + ".scene.json");
}

void Autosaver::stamp() {
    projectStamp_ = autosave::stampOf(project_);
    sceneStamp_ = autosave::stampOf(sceneFile());
}

bool Autosaver::changedOnDisk() const {
    return !project_.empty() &&
           (autosave::stampOf(project_) != projectStamp_ || autosave::stampOf(sceneFile()) != sceneStamp_);
}

void Autosaver::removeRecovery() {
    if (!recovery_.empty()) {
        std::error_code ec;
        fs::remove(recovery_, ec);
        recovery_.clear();
    }
}

void Autosaver::adopt() {
    if (following_ && engine_.projectPath() == project_) {
        generation_ = engine_.projectGeneration();
    }
}

void Autosaver::moved(const FolderMove& move) {
    if (!following_ || !move.apply(project_)) {
        return;
    }
    flush();
    move.apply(recovery_);
    if (discardTo_) {
        move.apply(discardTo_->folder);
        for (fs::path& file : discardTo_->files) {
            move.apply(file);
        }
    }
    gone_ = false;
}

// A project opened, closed or saved since the last look.
void Autosaver::follow(double now) {
    const std::uint64_t writes = engine_.fileGuard()->writes.load();
    const bool other = !following_ || engine_.projectGeneration() != generation_ || engine_.projectPath() != project_;
    if (!other && writes == writes_) {
        return;
    }
    if (other) {
        removeRecovery(); // the project it was for was closed or replaced, in the ordinary way
        project_ = engine_.projectPath();
        generation_ = engine_.projectGeneration();
        written_ = engine_.revisions().project;
        writtenEdits_ = engine_.transactionEdits();
        toldChanged_ = false;
        requestSaveDue_ = requestSaved_ = false;
    } else if (!engine_.revisions().dirty()) {
        removeRecovery(); // a save
        if (!project_.empty()) {
            std::error_code ec; // ... and one an earlier run left
            fs::remove(autosave::recoveryFile(project_, true, elsewhere_), ec);
        }
    }
    if (!other) {
        requestSaved_ = std::exchange(requestSaveDue_, false);
    }
    following_ = true;
    writes_ = writes;
    replaced_ = false;
    discardTo_.reset();
    lastWrite_ = now;
    saidHeld_.clear();
    stamp();
}

void Autosaver::take() {
    if (!inFlight_.valid() || inFlight_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return;
    }
    Outcome o = inFlight_.get();
    if (o.sceneUnreadable) {
        log::warn("autosave: the scene file cannot be read: writing a recovery copy instead");
        recoveryDue_ = true;
        return;
    }
    if (!o.error.empty()) {
        log::warn("autosave: {}", o.error);
        owe();
        notice_ = "Autosave could not write: " + o.error;
        return;
    }
    if (o.dropped) {
        log::info("autosave: a write was dropped, as the project was saved or replaced while it was being made");
        owe();
        return;
    }
    if (!o.recovery.empty()) {
        recovery_ = o.recovery;
    }
    if (o.saved) {
        if (!replaced_) {
            discardTo_ = o.before;
        }
        replaced_ = true;
        projectStamp_ = o.project;
        sceneStamp_ = o.scene;
    }
}

void Autosaver::flush() {
    if (inFlight_.valid()) {
        inFlight_.wait();
        take();
    }
}

Autosaver::Outcome Autosaver::failed(Job& job, const char* what) {
    log::warn("autosave: the writing thread stopped: {}", what);
    {
        const std::lock_guard lock(job.commit);
        autosave::discardStaged(job.targets);
    }
    Outcome o;
    o.error = "the project could not be turned into a file";
    return o;
}

std::vector<fs::path> Autosaver::ownFiles() const {
    std::vector<fs::path> files{project_};
    if (const fs::path scene = sceneFile(); scene.parent_path() == project_.parent_path()) {
        files.push_back(scene);
    }
    return files;
}

void Autosaver::launch(std::packaged_task<Outcome()> task) {
    inFlight_ = task.get_future();
    std::thread(std::move(task)).detach(); // detached: closing must be able to leave it behind
}

void Autosaver::finishOrAbandon() {
    if (!inFlight_.valid()) {
        return;
    }
    if (inFlight_.wait_for(std::chrono::duration<double>(kQuitWaitSeconds)) == std::future_status::ready) {
        take();
        return;
    }
    {
        // Waits only if the files are being renamed this moment, and then they are whole.
        const std::lock_guard lock(job_->commit);
        job_->abandoned = true;
        autosave::discardStaged(job_->targets);
    }
    log::warn("autosave: a write was still going; the last complete save stands");
    inFlight_ = {};
}

std::optional<std::string> Autosaver::takeNotice() { return std::exchange(notice_, std::nullopt); }

void Autosaver::writeRecovery(const Conditions& c) {
    // ADR-3414: a project that was renamed or moved keeps its copy with it, where opening it again finds the copy.
    const fs::path moved = engine_.projectMovedTo();
    const fs::path project = moved.empty() ? project_ : moved / project_.filename();
    const bool beside = !project.empty() && !c.example &&
                        (engine_.projectGone() ? !moved.empty() && !inTrash(moved) && ::access(moved.c_str(), W_OK) == 0 : c.writable);
    const fs::path to = autosave::recoveryFile(project, beside, elsewhere_);
    const std::function<void()> back = engine_.followMovedProject();
    auto snapshot = engine_.recoveryDocument(to);
    if (back) {
        back();
    }
    auto guard = engine_.fileGuard();
    job_ = std::make_shared<Job>();
    start([hold = whileWritingForTest, to, beside, guard, job = job_, at = guard->writes.load(),
                                         snapshot = std::move(snapshot)]() mutable {
        Outcome o;
        if (snapshot.live.present) {
            // An unreadable or missing scene records every list the session holds: the safe direction for a copy.
            Engine::addSceneOverlays(snapshot.documents.front().document, snapshot.live, readJsonFile(snapshot.sceneFile));
        }
        const std::vector<autosave::Write> writes{{to, snapshot.documents.front().document.dump(2) + "\n"}};
        snapshot = {}; // freed here, not on the frame that collects the outcome
        {
            const std::lock_guard lock(job->commit);
            if (job->abandoned) {
                return o;
            }
            job->targets = {to};
        }
        std::error_code ec;
        if (!beside) { // the project's own folder is never made again
            fs::create_directories(to.parent_path(), ec);
        }
        const auto staged = autosave::stage(writes, [&] { return job->abandoned.load(); });
        if (hold) {
            hold();
        }
        const std::lock_guard files(guard->mutex);
        const std::lock_guard lock(job->commit);
        if (job->abandoned || guard->writes.load() != at) {
            autosave::discardStaged({to}); // saved or replaced meanwhile: an older copy must not appear after it
            o.dropped = true;
            return o;
        }
        if (!staged) {
            o.error = staged.error().message;
            autosave::discardStaged({to});
            return o;
        }
        fs::rename(autosave::temporaryFor(to), to, ec);
        if (ec) {
            o.error = ec.message();
            autosave::discardStaged({to});
        } else {
            o.recovery = to;
        }
        return o;
    });
}

void Autosaver::sayHeld(const Conditions& c, const char* why) {
    if (why == nullptr || !following_ || !c.enabled || !engine_.revisions().dirty() || saidHeld_ == why ||
        c.now - lastWrite_ < c.intervalSeconds + kSayHeldSeconds) {
        return;
    }
    saidHeld_ = why;
    log::info("autosave: unsaved changes, and nothing written for {:.0f} minutes: {} (request {}, revision {}, written {}, "
              "edits in the open transaction {}, written {})",
              (c.now - lastWrite_) / 60.0, why, c.request ? "running" : "none", engine_.revisions().project, written_,
              engine_.transactionEdits(), writtenEdits_);
}

void Autosaver::service(const Conditions& c) {
    take();
    if (inFlight_.valid() || engine_.savePending()) {
        sayHeld(c, inFlight_.valid() ? "the last write has not finished" : "a save has not finished");
        return;
    }
    follow(c.now);
    last_ = c;
    const bool gone = engine_.projectGone();
    if (gone && !std::exchange(gone_, gone) && engine_.revisions().dirty()) {
        recoveryDue_ = true; // at once, and with autosave off too: Save is refused from now on
    }
    gone_ = gone;
    if (std::exchange(recoveryDue_, false)) {
        writeRecovery(c);
        return;
    }
    const bool ended = request_ && !c.request;
    request_ = c.request;
    if (ended) {
        // However the request ended (done, stopped, undone): what was copied during it may not be what is here now.
        removeRecovery();
        written_ = 0;
    }
    const bool dirty = engine_.revisions().dirty();
    if (!dirty) {
        removeRecovery(); // undone back to what is saved
        if (replaced_ && !c.request && !c.held && !c.editing) {
            // The person is back at their last save, so closing will not ask: the files must say the same.
            if (auto r = discard(); !r) {
                notice_ = "Your last save could not be put back: " + r.error().message;
                replaced_ = false;
            }
        }
    }
    autosave::Facts f;
    f.enabled = c.enabled;
    f.now = c.now;
    f.lastWrite = lastWrite_;
    f.intervalSeconds = c.intervalSeconds;
    f.revision = engine_.revisions().project;
    f.written = written_;
    f.edited = engine_.transactionEdits() != writtenEdits_;
    f.dirty = dirty;
    f.hasFile = !project_.empty();
    f.writable = c.writable && !gone;
    f.example = c.example;
    f.request = c.request;
    f.show = c.show;
    f.held = c.held;
    f.editing = c.editing;
    f.busy = c.busy;
    autosave::Action action = autosave::decide(f);
    if (action == autosave::Action::Nothing) {
        sayHeld(c, autosave::whyNothing(f));
        return;
    }
    // Looked at only when something is due: two stats.
    if (action == autosave::Action::Save && changedOnDisk()) {
        f.changedOnDisk = true;
        action = autosave::decide(f);
        if (!toldChanged_) {
            toldChanged_ = true;
            notice_ = "The project file was changed by something else, so autosave did not write over it. A recovery "
                      "copy is kept beside it.";
        }
    }
    lastWrite_ = c.now;
    saidHeld_.clear();
    // A copy written only because of a hand or an open edit still owes the files their save.
    autosave::Facts free = f;
    free.held = free.editing = false;
    if (action != autosave::Action::Recovery || autosave::decide(free) != autosave::Action::Save) {
        written_ = f.revision;
        writtenEdits_ = engine_.transactionEdits();
    }
    if (action == autosave::Action::Recovery) {
        writeRecovery(c);
        return;
    }
    auto documents = engine_.autosaveDocuments();
    if (!documents) {
        log::info("autosave: {}: writing a recovery copy instead", documents.error().message);
        writeRecovery(c);
        return;
    }
    auto guard = engine_.fileGuard();
    const autosave::Kind keepAs =
        replaced_ || requestSaved_ ? autosave::Kind::Autosave : autosave::Kind::Saved;
    job_ = std::make_shared<Job>();
    start([hold = whileWritingForTest, job = job_, guard, keepAs, at = guard->writes.load(), project = project_,
                                                scene = sceneFile(), projectStamp = projectStamp_,
                                                sceneStamp = sceneStamp_, snapshot = std::move(*documents),
                                                discardTo = discardTo_ ? discardTo_->folder : fs::path()]() mutable {
        Outcome o;
        {
            // Read and compared here: the file grows with the scene, and reading it on the frame froze Studio.
            nlohmann::json onDisk;
            if (!snapshot.sceneFile.empty()) {
                onDisk = readJsonFile(snapshot.sceneFile);
                if (!onDisk.is_object()) {
                    o.sceneUnreadable = true;
                    return o;
                }
            }
            const nlohmann::json& against = snapshot.documents.size() > 1 ? snapshot.documents.front().document : onDisk;
            Engine::addSceneOverlays(snapshot.documents.back().document, snapshot.live, against);
        }
        std::vector<autosave::Write> writes;
        for (auto& d : snapshot.documents) {
            if (d.target == project && writes.size() == 1) {
                // The project records the scene file's size and hash: those of the one written with it.
                auto& document = d.document;
                const nlohmann::json::json_pointer at_("/assets/scene/path");
                if (document.contains(at_) && document.at(at_).is_object()) {
                    document.at(at_)["size"] = writes.front().text.size();
                    document.at(at_)["sha256"] = sha256Hex(std::string_view(writes.front().text));
                }
            }
            writes.push_back({d.target, d.document.dump(2) + "\n"});
        }
        snapshot = {};
        const fs::path folder = project.parent_path();
        std::vector<fs::path> targets;
        for (const autosave::Write& w : writes) {
            targets.push_back(w.target);
        }
        {
            const std::lock_guard lock(job->commit);
            if (job->abandoned) {
                return o;
            }
            job->targets = targets;
        }
        // The long part, with no lock: a Save meanwhile does not wait for it, and makes this write moot.
        const auto staged = autosave::stage(writes, [&] { return job->abandoned.load(); });
        if (hold) {
            hold();
        }
        const std::lock_guard files(guard->mutex);
        const std::lock_guard lock(job->commit);
        if (job->abandoned || guard->writes.load() != at) {
            autosave::discardStaged(targets);
            o.dropped = true;
            return o;
        }
        if (!staged) {
            o.error = staged.error().message;
            autosave::discardStaged(targets);
            return o;
        }
        if (autosave::stampOf(project) != projectStamp || autosave::stampOf(scene) != sceneStamp) {
            o.error = "the project file was changed by something else";
            autosave::discardStaged(targets);
            return o;
        }
        auto before = autosave::commit(folder, targets, keepAs);
        if (!before) {
            o.error = before.error().message;
            return o;
        }
        try {
            autosave::prune(folder, autosave::kHistoryCap, autosave::kKeptAutosaves,
                            discardTo.empty() ? before->folder : discardTo);
        } catch (const std::exception& e) {
            log::warn("autosave: old versions were not tidied: {}", e.what());
        }
        o.before = std::move(*before);
        o.saved = true;
        o.project = autosave::stampOf(project);
        o.scene = autosave::stampOf(scene);
        return o;
    });
}

void Autosaver::keepBeforeRequestSave() {
    engine_.finishSave();
    flush();
    follow(lastWrite_);
    if (project_.empty() || replaced_ || changedOnDisk()) {
        return;
    }
    requestSaveDue_ = true;
    auto guard = engine_.fileGuard();
    const std::lock_guard files(guard->mutex);
    if (auto kept = autosave::keepVersion(project_.parent_path(), autosave::Kind::Saved, ownFiles())) {
        autosave::prune(project_.parent_path());
    } else {
        log::warn("autosave: {}", kept.error().message);
    }
}

Result<void> Autosaver::discard() {
    flush();
    if (engine_.projectGone()) {
        // ADR-3414: it could not be saved, so Don't Save is no choice against the changes: the copy stays, and opening the
        // project where it is now offers it. Its files are not looked for.
        if (engine_.revisions().dirty()) {
            writeRecovery(last_);
            flush();
        }
        recovery_.clear();
        replaced_ = false;
        return {};
    }
    removeRecovery();
    if (!replaced_ || !discardTo_ || project_.empty()) {
        return {};
    }
    auto guard = engine_.fileGuard();
    const std::lock_guard files(guard->mutex);
    const fs::path folder = project_.parent_path();
    if (auto kept = autosave::keepVersion(folder, autosave::Kind::Autosave, ownFiles()); !kept) {
        return std::unexpected(kept.error());
    }
    if (auto r = autosave::restore(folder, *discardTo_); !r) {
        return r;
    }
    replaced_ = false;
    written_ = engine_.revisions().project;
    writtenEdits_ = engine_.transactionEdits();
    autosave::prune(folder);
    stamp();
    return {};
}

void Autosaver::keepForQuit() {
    finishOrAbandon();
    recoveryDue_ = false;
    writeRecovery(last_);
    finishOrAbandon(); // bounded: a system that is shutting down is not kept waiting
}

void Autosaver::closed() {
    finishOrAbandon();
    removeRecovery();
}

} // namespace avgen::app
