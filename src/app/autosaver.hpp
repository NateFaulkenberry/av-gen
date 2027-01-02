#pragma once

// ADR-3351: Studio saving by itself. One per editor window; `service` is called once a frame on the engine's thread.
// The engine's documents are built there (at most once per interval, and only when something changed); turning them to
// text and writing them happens on a thread of its own.

#include "app/autosave.hpp"
#include "app/engine.hpp"

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::app {

class Autosaver {
public:
    // What the window knows that the engine does not.
    struct Conditions {
        bool enabled = false;
        double intervalSeconds = 300.0;
        double now = 0.0;      // seconds on a monotonic clock
        bool request = false;  // an agent request is running
        bool show = false;     // a live show is running
        bool held = false;     // a mouse button is down: a click or a drag under the person's hand
        bool editing = false;  // an edit is open: its values are in the project and may yet be taken back
        bool busy = false;     // something is playing, or there was input in the last moments
        bool writable = true;  // the project's folder can be written
        bool example = false;  // a bundled example, or a file under the repository's examples
    };

    // `elsewhere`: where the recovery copy of a project without a folder of its own goes (the preferences folder).
    Autosaver(Engine& engine, std::filesystem::path elsewhere) : engine_(engine), elsewhere_(std::move(elsewhere)) {
        engine_.onDiscardUnsaved = [this] {
            if (auto r = discard(); !r) {
                notice_ = "Your last save could not be put back: " + r.error().message;
            }
        };
    }
    ~Autosaver() {
        engine_.onDiscardUnsaved = nullptr;
        finishOrAbandon();
    }
    Autosaver(const Autosaver&) = delete;
    Autosaver& operator=(const Autosaver&) = delete;

    void service(const Conditions& now);
    // For tests: called on the writing thread once the files' text is on its way to disk, before they are replaced.
    std::function<void()> whileWritingForTest;
    // How long closing or quitting waits for a write in flight before dropping it.
    static constexpr double kQuitWaitSeconds = 1.0;
    // Waits for the write in flight.
    void flush();
    // Before a save Studio makes on its own when a request ends: the person's last own save is kept first.
    void keepBeforeRequestSave();
    // The person chose Don't Save: the files an autosave replaced are put back as their last save left them.
    [[nodiscard]] Result<void> discard();
    // The system is taking Studio down with unsaved changes and nobody to ask (ADR-3455): the recovery copy, now, even
    // with autosave off.
    void keepForQuit();
    // The project was closed, or Studio is quitting, in the ordinary way: the recovery copy is not needed.
    void closed();
    // The same project was loaded again (a take was played): keep the recovery copy and what is unsaved.
    void adopt();
    // ADR-3414: the open project's folder has another name now, and the engine works there.
    void moved(const FolderMove& move);
    // Something to tell the person, once.
    [[nodiscard]] std::optional<std::string> takeNotice();
    [[nodiscard]] const std::filesystem::path& recoveryWritten() const { return recovery_; }
    // Unsaved changes this long past their due time with nothing written: the log says why, once per reason.
    static constexpr double kSayHeldSeconds = 300.0;

private:
    struct Outcome {
        std::string error;
        bool sceneUnreadable = false;            // nothing was written: a recovery copy is owed
        bool dropped = false;                    // nothing was written: the project was saved or replaced meanwhile
        std::optional<autosave::Version> before; // the version a save kept
        bool saved = false;                      // the project's files were replaced
        std::filesystem::path recovery;          // the copy written
        autosave::Stamp project, scene;
    };
    // Shared with the writing thread, which may outlive this object: everything it needs, it owns.
    struct Job {
        std::mutex commit; // held while the temporaries take the files' places, and to give the write up
        std::atomic<bool> abandoned{false};
        std::vector<std::filesystem::path> targets; // whose temporaries are being written
    };
    // Runs `work` on a thread of its own. Nothing it throws reaches the frame: it becomes the outcome's error.
    template <class Work> void start(Work work) {
        launch(std::packaged_task<Outcome()>([work = std::move(work), job = job_]() mutable {
            try {
                return work();
            } catch (const std::exception& e) {
                return failed(*job, e.what());
            }
        }));
    }
    void launch(std::packaged_task<Outcome()> task);
    [[nodiscard]] static Outcome failed(Job& job, const char* what);
    // Of the project's file and its scene's, those in the project's folder: the only ones this writes or keeps.
    [[nodiscard]] std::vector<std::filesystem::path> ownFiles() const;
    void finishOrAbandon();
    void take();
    void follow(double now);
    void stamp();
    [[nodiscard]] std::filesystem::path sceneFile() const;
    [[nodiscard]] bool changedOnDisk() const;
    void removeRecovery();
    void writeRecovery(const Conditions& now);
    // What was marked as written is not on disk: still owed, an interval from the attempt.
    void owe() { written_ = 0; }
    void sayHeld(const Conditions& now, const char* why);

    Engine& engine_;
    std::filesystem::path elsewhere_;
    std::filesystem::path project_;
    std::uint64_t generation_ = 0;
    std::uint64_t writes_ = 0;
    bool following_ = false;
    autosave::Stamp projectStamp_, sceneStamp_;
    double lastWrite_ = 0.0;
    std::uint64_t written_ = 0;      // the revision at the last write; 0: whatever is there is still owed
    std::uint64_t writtenEdits_ = 0; // Engine::transactionEdits then
    std::string saidHeld_;           // the reason last logged since the last write
    bool request_ = false;
    bool recoveryDue_ = false;
    bool replaced_ = false;      // the files on disk are an autosave's (or a request's), not what Don't Save means
    std::optional<autosave::Version> discardTo_;
    // ADR-3158's save when a request ends is Studio's, not the person's: what it leaves is kept as an autosave.
    bool requestSaveDue_ = false;
    bool requestSaved_ = false;
    std::filesystem::path recovery_;
    std::future<Outcome> inFlight_;
    std::shared_ptr<Job> job_;
    std::optional<std::string> notice_;
    bool toldChanged_ = false;
    bool gone_ = false; // ADR-3414: the project's folder was gone at the last look
    Conditions last_;
};

} // namespace avgen::app
