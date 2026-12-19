#pragma once

// Houdini on the art lane (ADR-3092): the art agent's `houdini.*` tools.
//
//   houdini.run          one Python script in a fresh, windowless Houdini (`hython`) per call, inside the art sandbox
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
// The licence decides what may leave Houdini. On Apprentice, glTF export is not allowed (OBJ is): the status's
// capabilities say so, the runner's `avgen_export_glb` refuses, and the agent takes the OBJ to Blender for the GLB.
// The licence is read once per configuration by a short probe run, and again from every run's result.

#include "ai/art_apps.hpp"
#include "ai/tool_api.hpp"
#include "api/session.hpp"

#include <nlohmann/json.hpp>

#include <sys/types.h>

#include <atomic>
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
                                       const std::filesystem::path& project, const std::function<bool()>& cancelled);
    // Any thread: kills a running hython (and the husk it started) now. True when one was running.
    bool cancelRunning();
    // Ends any run and the probe, and removes the scratch folder.
    void stop();
    // Tests: waits for the licence probe to finish; the scratch folder of this configuration.
    void waitForProbe();
    [[nodiscard]] std::filesystem::path scratch() const;

private:
    enum class Licence : std::uint8_t { Unknown, Licensed, None };
    [[nodiscard]] Result<void> ensureScratchLocked();
    [[nodiscard]] Result<std::filesystem::path> profileFor(const std::filesystem::path& project);
    void probe(HoudiniConfig config, std::filesystem::path scratch);
    api::CallResult run(const nlohmann::json& arguments, const std::filesystem::path& project,
                        const std::function<bool()>& cancelled);
    void learnFromResult(const nlohmann::json& result);

    mutable std::mutex mutex_;
    HoudiniConfig config_;
    std::filesystem::path scratch_;
    Licence licence_ = Licence::Unknown;
    std::string licenceProblem_;
    nlohmann::json capabilities_ = nlohmann::json::object();
    std::string version_;
    std::unique_ptr<HoudiniDocs> docs_;
    std::thread probe_;
    std::atomic<bool> stopping_{false};
    int jobs_ = 0;
    // What a cancel reaches, under its own mutex so a cancel never waits behind a run.
    mutable std::mutex handleMutex_;
    pid_t running_ = -1; // the run's process group
    pid_t probing_ = -1; // the probe's process group
};

} // namespace avgen::ai
