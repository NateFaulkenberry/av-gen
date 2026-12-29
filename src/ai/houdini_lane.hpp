#pragma once

// Houdini on the art lane (ADR-3092): the art agent's `houdini.*` tools.
//
//   houdini.run          a Python script in a windowless Houdini (`hython`) inside the art sandbox; one Houdini serves an
//                        art delegation's calls, so its scene and variables last between them (the session)
//   houdini.search_docs  the Houdini install's own help (the `hou` API, every node, VEX), searched by Studio itself
//   houdini.read_doc     one page of it
//
// Studio runs hython itself through a short runner it writes into the lane's scratch folder (`houdiniRunnerSource`):
// no third-party server, nothing installed into Houdini. The sandbox is the art lane's (ai/art_sandbox) with what
// Houdini needs and nothing more: the licence server on localhost:1714 is the one reachable port, the GPU is denied
// (IOKit), the shell may run (the Karma ROP starts husk through it), only hython, hython3.13 and husk may run from the
// install, and the person's Houdini preferences are never opened. Houdini's preferences, caches and temporary files live in
// the scratch folder; `HOUDINI_NOHKEY` keeps a failed licence check from opening the License Administrator.
//
// The session (ADR-3122): one Houdini per art delegation, fed one request at a time on a pipe of its own (descriptor 3;
// stdin is /dev/null, so a program the script starts cannot read a request). It ends when the request
// ends (`endSession`), after `idleTimeout` with no call, when a call is cut off, cancelled or runs past its time, when
// Houdini dies, and on `stop()`. A call from another delegation, or with `fresh`, starts a new one: a reset is a new
// process, never a cleared scene, so nothing of one request reaches the next.
//
// The licence decides what may leave Houdini. On Apprentice, glTF export is not allowed (OBJ is): the status's
// capabilities say so, the runner's `avgen_export_glb` refuses, and the agent takes the OBJ to Blender for the GLB.
// The licence is read once per configuration by a short probe run, and again from every run's result.

#include "ai/lane_stops.hpp"
#include "ai/art_apps.hpp"
#include "ai/tool_api.hpp"
#include "api/session.hpp"

#include <nlohmann/json.hpp>

#include <sys/types.h>

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace avgen::ai {

// ---- finding Houdini --------------------------------------------------------------------------------------------------

// The default place the Houdini Launcher installs to (`Current` is a link to the newest build).
inline constexpr const char* kHoudiniDefaultHython =
    "/Applications/Houdini/Current/Frameworks/Houdini.framework/Versions/Current/Resources/bin/hython";

// A configured hython (an executable file), else the default install. Empty when none is executable.
[[nodiscard]] std::filesystem::path locateHython(std::string_view configured);
// The installation a hython belongs to, resolved: the folder that holds `Frameworks` (".../Houdini22.0.508"), else the
// executable's own folder (a stand-in).
[[nodiscard]] std::filesystem::path houdiniInstallRoot(const std::filesystem::path& hython);
// The installation's help folder (`<Resources>/houdini/help`, the zips the help browser reads).
[[nodiscard]] std::filesystem::path houdiniHelpDir(const std::filesystem::path& hython);

// The runner Studio writes beside each run (Python; the art agent's script is executed inside it).
[[nodiscard]] const std::string& houdiniRunnerSource();

// The whole environment of a Houdini run: nothing of Studio's own; preferences, temporary files and caches in `scratch`.
[[nodiscard]] std::vector<std::string> houdiniEnvironment(const std::filesystem::path& scratch,
                                                          const std::filesystem::path& hython, int threads);

// ---- the docs ---------------------------------------------------------------------------------------------------------

// Houdini's help, read in place from the installation's zips (`hom`, `nodes`, `vex`, `io`): no Houdini process, no
// licence, no network, and nothing copied anywhere.
class HoudiniDocs {
public:
    explicit HoudiniDocs(std::filesystem::path helpDir) : dir_(std::move(helpDir)) {}
    // Pages whose path, title or text hold the query's words, best first: {page, title, summary, snippet}.
    [[nodiscard]] Result<nlohmann::json> search(const std::string& query, const std::string& section, int maxResults);
    // One page's text from `offset`, at most 24 KB: {page, title, text, nextOffset (null at the end)}.
    [[nodiscard]] Result<nlohmann::json> page(const std::string& path, std::size_t offset);
    [[nodiscard]] static const std::vector<std::string>& sections();

private:
    struct Page {
        std::string path; // "nodes/sop/scatter"
        std::string title;
        std::string summary;
        std::string text;
        std::string lower; // the text, lower case, for search
    };
    Result<void> load();
    std::filesystem::path dir_;
    std::mutex mutex_;
    bool loaded_ = false;
    std::vector<Page> pages_;
    std::map<std::string, std::size_t> byPath_;
};

// ---- the lane ---------------------------------------------------------------------------------------------------------

struct HoudiniConfig {
    std::filesystem::path hython;     // empty: not found
    std::filesystem::path helpDir;    // empty: houdiniHelpDir(hython)
    std::filesystem::path home;       // the person's home: the sandbox denies reading it
    std::filesystem::path tempParent; // where the lane's scratch folder is made
    std::chrono::milliseconds callTimeout{std::chrono::minutes{5}};
    std::chrono::milliseconds maxCallTimeout{std::chrono::minutes{15}};
    std::chrono::milliseconds probeTimeout{std::chrono::minutes{2}};
    std::chrono::milliseconds idleTimeout{std::chrono::minutes{10}}; // a session with no call this long is ended
    bool probeLicence = true; // read the licence once per configuration, in the background
    bool operator==(const HoudiniConfig&) const = default;
};

class HoudiniLane {
public:
    HoudiniLane() = default;
    ~HoudiniLane(); // stop()
    HoudiniLane(const HoudiniLane&) = delete;
    HoudiniLane& operator=(const HoudiniLane&) = delete;

    // A new configuration ends any run and starts the licence probe (when Houdini is found and probing is on).
    void configure(HoudiniConfig config);
    [[nodiscard]] HoudiniConfig config() const;
    [[nodiscard]] AppStatus status() const;
    // `houdini.run`, `houdini.search_docs`, `houdini.read_doc` for the open project. `cancelled` is polled: when it turns
    // true the run's process group is killed.
    [[nodiscard]] api::CallResult call(const std::string& tool, const nlohmann::json& arguments,
                                       const std::filesystem::path& project, const std::function<bool()>& cancelled,
                                       const std::string& owner = {});
    // Ends the session's Houdini, if there is one (the request it belonged to is over).
    void endSession();
    // The session's Houdini (its process group), or -1. Tests.
    [[nodiscard]] pid_t sessionPid() const;
    // Any thread: kills a hython that is running a call (and the husk it started) now; the session goes with it. True
    // when one was running.
    bool cancelRunning();
    // Ends any run, the session and the probe, and removes the scratch folder.
    void stop();
    // Tests: waits for the licence probe to finish; the scratch folder of this configuration.
    void waitForProbe();
    [[nodiscard]] std::filesystem::path scratch() const;
    // The folder Studio's own files for the runs are in (the runner, the sandbox profiles, each call's script and request,
    // the logs), which no run can write. Tests.
    [[nodiscard]] std::filesystem::path controlFolder() const;

private:
    enum class Licence : std::uint8_t { Unknown, Licensed, None };
    [[nodiscard]] Result<void> ensureScratchLocked();
    [[nodiscard]] Result<std::filesystem::path> profileFor(const std::filesystem::path& project, const std::string& mark);
    void probe(HoudiniConfig config, std::filesystem::path scratch, std::filesystem::path control);
    api::CallResult run(const nlohmann::json& arguments, const std::filesystem::path& project,
                        const std::function<bool()>& cancelled, const std::string& owner);
    void learnFromResult(const nlohmann::json& result);
    // The session's process is gone (or was never there): forget it. Kills and reaps it first when it is alive.
    void endSessionLocked();
    void watch();

    // The session: one Houdini serving one art delegation's calls (under mutex_).
    struct Session {
        pid_t pid = -1;     // its process group
        std::string mark;   // its run's mark (ai/run_processes)
        int input = -1;     // its request pipe (descriptor 3 in Houdini): one request path per line
        std::string owner;  // the art delegation it serves
        std::filesystem::path project;
        std::filesystem::path log; // its stdout and stderr; each call reads the part written during it
        int calls = 0;
        bool busy = false;  // a call is running in it
        std::chrono::steady_clock::time_point lastUsed{};
    };
    Session session_;
    int sessions_ = 0;
    std::thread watchdog_;          // ends an idle session
    std::condition_variable wake_; // with mutex_

    mutable std::mutex mutex_;
    HoudiniConfig config_;
    std::filesystem::path scratch_;
    std::filesystem::path control_; // Studio's files for the runs: the sandbox reads it, never writes it
    Licence licence_ = Licence::Unknown;
    std::string licenceProblem_;
    nlohmann::json capabilities_ = nlohmann::json::object();
    std::string version_;
    std::unique_ptr<HoudiniDocs> docs_;
    std::thread probe_;
    std::atomic<bool> stopping_{false};
    int jobs_ = 0;
    // What a cancel reaches, under its own mutex so a cancel never waits behind a run.
    LaneStops stops_; // ADR-3382
    mutable std::mutex handleMutex_;
    pid_t running_ = -1; // the run's process group
    pid_t probing_ = -1; // the probe's process group
    std::string runningMark_; // their marks
    std::string probingMark_;
};

} // namespace avgen::ai
