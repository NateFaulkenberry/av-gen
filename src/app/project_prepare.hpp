#pragma once

// ADR-3072: a project open is prepared on a worker, then committed on the main thread.
//
// `Engine::loadProject` rewrites the live engine stage by stage, so it runs on the main thread and the window froze
// for the whole of it (about 2.3 s on Neon Dreams after steps 1 and 2). The expensive parts that do not belong to the
// live engine -- decoding and analysing the song and its stems, the scene's glTF files and images, the procedural
// meshes -- are now built first, on a worker, into objects nothing else can see, while the open project keeps
// playing and drawing. Then the load runs as it always did and finds that work done:
//
//   - the analyses through the analysis cache (ADR-3071), under the keys the load computes;
//   - the decoded audio files through `ClipSources::adopt`;
//   - the scene's assets through `AssetRegistry::adopt`, under the keys the load resolves;
//   - the procedural meshes and LOD chains through their process-wide memos.
//
// The prepare never decides anything. It reads the document as the load will, calls the same functions with the
// same inputs, and stops quietly at the first thing it cannot do; the load then does that part itself and reports
// it exactly as before. A prepared item the load does not ask for is a cache entry nobody reads. So the project that
// opens is the one a plain load opens, whatever the prepare did.

#include "app/project_arrival.hpp"
#include "assets/asset_registry.hpp"
#include "audio/arrangement.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace avgen::app {

// What a prepare built, for the commit to adopt.
struct PreparedProject {
    std::filesystem::path path;
    std::unique_ptr<assets::AssetRegistry> registry; // the scene's glTF scenes and images; null when none
    audio::ClipSources clips;                        // the song's decoded files
    std::vector<std::string> done;                   // what was prepared, for the log
    double millis = 0.0;
    arrival::Ref arrival;                            // ADR-3500: null for the person's own
    bool cancelled = false;
    bool project = false; // the file was a project document (anything else prepares nothing)
};

struct PrepareProgress {
    std::string stage; // empty before the first stage
    int index = 0;
    int count = 1;
};

// The work itself, on the calling thread: reads the project at `path` and prepares what it names. `cancel` is read
// between steps; `progress` is called on entering each stage. Never throws; never touches an Engine.
[[nodiscard]] PreparedProject prepareProject(const std::filesystem::path& path, const std::atomic<bool>& cancel,
                                             const std::function<void(const PrepareProgress&)>& progress);

// One prepare on its own thread. The main thread polls `finished()` each frame and paints `progress()`; when the
// prepare has finished it calls `take()`. Destroying it cancels the work and waits for the thread.
class ProjectPrepare {
public:
    explicit ProjectPrepare(std::filesystem::path path);
    ~ProjectPrepare();
    ProjectPrepare(const ProjectPrepare&) = delete;
    ProjectPrepare& operator=(const ProjectPrepare&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    // Asks the worker to stop at its next step. It returns at once; the thread ends on its own.
    void cancel() { cancel_.store(true); }
    [[nodiscard]] bool cancelled() const { return cancel_.load(); }
    [[nodiscard]] bool finished() const { return finished_.load(std::memory_order_acquire); }
    [[nodiscard]] PrepareProgress progress() const;
    // Once `finished()`: whether the file was a project document.
    [[nodiscard]] bool project() const;
    // The products, once `finished()`; empty before that or after a first call.
    [[nodiscard]] PreparedProject take();

private:
    std::filesystem::path path_;
    std::atomic<bool> cancel_{false};
    std::atomic<bool> finished_{false};
    mutable std::mutex mutex_;
    PrepareProgress progress_;
    PreparedProject result_;
    bool taken_ = false;
    std::thread thread_;
};

// Whether opens are prepared in the background: on unless `AVGEN_BACKGROUND_OPEN=0` (the A/B, and the check that the
// E2E test fails without it).
[[nodiscard]] bool backgroundOpenEnabled();

} // namespace avgen::app
