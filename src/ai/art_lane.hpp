#pragma once

// The art lane (ADR-2419; C2 Piece 3; the C2 plan, section 4): the art agent's Blender tools, run in headless Blender
// inside a sandbox, through Studio's tool runner.
//
//   art agent ── mcp__avgen-art__blender_run ──▶ Studio's attach endpoint (the art ticket) ──▶ ToolRunner, art lane
//        ──▶ ArtLane ── sandbox-exec ── Blender --background --python <run.py>                       (blender.run, ADR-3155)
//                    ── McpStdioClient (stdio JSON-RPC) ──▶ sandbox-exec ── blender-mcp ── blender --background
//                                                                         (the .blend summaries and the doc searches)
//
// `blender.run` starts Blender itself, one process group a run, under a profile written for this run of the lane
// (ai/art_sandbox): it writes only `<project>/art/` and the lane's scratch folder, reads nothing else of the person's home,
// never opens `~/.claude` or the Keychains, has no network and runs nothing but Blender. Its limit is the lane's
// (`runTimeout`, `timeoutSeconds` up to `maxRunTimeout`), not blender-mcp's 120 s. Studio's own files (the profiles, the
// wrapper and the job) are in a control folder the run can read and never write; what the run writes back (its result,
// the scene it saved) Studio reads through no link. The other Blender tools go through `blender-mcp`, started the same
// way; only its background tools are offered, under AV Gen names (one table, `artToolSpecs`, risk R8); the tools that
// drive the person's open Blender are never offered (owner decision 2: headless only; Blender never opens a window).
//
// Each run of `blender.run` gets a fixed prelude first (`artPrelude`): Cycles on the CPU, a small render size, the art
// folders as `AVGEN_OUT` / `AVGEN_PREVIEW`. It is a rule, not a wall (R5): the sandbox cannot keep Blender off the GPU.
// After every call the lane diffs `<project>/art/`: the result carries `produced[]` (path, bytes, sha256).
//
// Studio never installs Blender or blender-mcp. Both are found (Settings, then the usual places); without either, or
// without the sandbox, the lane is off and `status().reason` says why in words a person can act on.
//
// `status().apps` is the availability of every application the lane drives (ai/art_apps, ADR-3091), which the art role,
// its skills and its tools are made from. Each tool names its application (`ArtToolSpec::app`).
//
// Houdini is the lane's second application (ai/houdini_lane, ADR-3092): its `houdini.*` tools run through the same
// runner, the same show cut-off and the same produced-file diff, each call in a fresh windowless hython.
//
// Nothing here reads a credential, `~/.claude` or the Keychain. The server's environment is built from nothing: no
// variable of Studio's own environment reaches it.

#include "ai/art_apps.hpp"
#include "ai/character_lane.hpp"
#include "ai/houdini_lane.hpp"
#include "ai/designer_lane.hpp"
#include "ai/painter_lane.hpp"
#include "ai/sampler_lane.hpp"
#include "ai/mcp_stdio_client.hpp"
#include "ai/tool_api.hpp"
#include "api/session.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

// ---- the tools -------------------------------------------------------------------------------------------------------

struct ArtToolSpec {
    enum class Args : std::uint8_t { Run, BlendFile, Search, Identifier, HoudiniRun, HoudiniSearch, HoudiniPage };
    std::string app;     // the application that answers it: "blender", "houdini"
    std::string name;    // AV Gen's: "blender.run"
    std::string mcpName; // blender-mcp's: "search_api_docs" (empty for the tools Studio runs itself: blender.run, Houdini's)
    std::string title;
    std::string description;
    Args args = Args::Run;
    bool readOnly = false;
    bool launchesApp = false; // starts the application: refused during a show, cancelled when one starts
};
// Every tool the art lane offers, in order. The one place blender-mcp's names appear.
[[nodiscard]] const std::vector<ArtToolSpec>& artToolSpecs();
[[nodiscard]] const ArtToolSpec* findArtTool(std::string_view name);
[[nodiscard]] bool isArtTool(std::string_view name);
// The tools as registry entries for the assistant's session, so the art role's `tools/list` carries them with their
// schemas and annotations. Their bodies refuse: they run only on the runner's art lane, never through `Session::call`.
[[nodiscard]] std::vector<Tool> artToolDefinitions();

// ---- finding Blender and blender-mcp ----------------------------------------------------------------------------------

// A configured path (an executable file, or a `.app` bundle), else `/Applications/Blender.app/Contents/MacOS/Blender`, else
// `blender` on `pathEnv`. Empty when none is executable.
[[nodiscard]] std::filesystem::path locateBlender(std::string_view configured, std::string_view pathEnv);
// A configured path, else `blender-mcp` on `pathEnv`, else `<home>/.local/bin/blender-mcp`. Empty when none.
[[nodiscard]] std::filesystem::path locateBlenderMcp(std::string_view configured, std::string_view pathEnv,
                                                     const std::filesystem::path& home);

// What the sandbox must let a blender-mcp launcher read and run: the launcher, its virtual environment (and the source
// checkout around it, for an editable install), and its interpreter under its real name. Read from the launcher's first
// line and the venv's `pyvenv.cfg`; nothing else is opened. `problem` is set for a launcher that cannot be used (missing,
// not executable, or `uv`/`uvx`, which may download).
struct BlenderMcpInstall {
    std::filesystem::path launcher;
    std::filesystem::path interpreter; // resolved
    std::vector<std::filesystem::path> readRoots;
    std::vector<std::filesystem::path> executables;
    std::vector<std::filesystem::path> names; // the launcher and its interpreter as they are named (ArtSandbox::names)
    std::string problem;
};
[[nodiscard]] BlenderMcpInstall inspectBlenderMcp(const std::filesystem::path& launcher);
// The `.app` bundle around a Blender executable, or the executable's own folder.
[[nodiscard]] std::filesystem::path blenderBundle(const std::filesystem::path& blender);

// ---- the produced-file diff -------------------------------------------------------------------------------------------

struct ArtFileStamp {
    std::uint64_t bytes = 0;
    std::int64_t modified = 0; // nanoseconds, as the file system reports them
    std::int64_t changed = 0;  // ... its last change of any kind, which no program can set; not part of being the same file
    bool operator==(const ArtFileStamp& o) const { return bytes == o.bytes && modified == o.modified; }
};
using ArtFolderState = std::map<std::string, ArtFileStamp>; // path relative to the project ("art/out/a.glb")

struct ProducedFile {
    std::string path; // relative to the project: "art/out/obelisk.glb"
    std::uint64_t bytes = 0;
    std::string sha256; // empty for a file over 512 MB
    [[nodiscard]] nlohmann::json toJson() const;
};
// Regular files under `<project>/art`, recursively; symbolic links are not followed or listed.
[[nodiscard]] ArtFolderState scanArtFolder(const std::filesystem::path& project);
// New and changed files (hashed), and the paths that went away. A model a run wrote that names files outside the project
// is deleted (ADR-3449): the run itself could not read them, and the engine, which loads what a model names, could. It is
// in `removed`, with why.
[[nodiscard]] std::vector<ProducedFile> producedFiles(const std::filesystem::path& project, const ArtFolderState& before,
                                                      const ArtFolderState& after, std::vector<std::string>* removed = nullptr);
// ---- a run's scratch ----

// The folders under art/work (and art/work/<asset>) a run's scratch may be in, as they were before it began.
using ArtScratchState = std::set<std::string>;
[[nodiscard]] ArtScratchState scanArtScratch(const std::filesystem::path& project);
// When a run ends: removes what it left as scratch. That is every folder it made under art/work/_scratch (the run's own
// scratch folder, AVGEN_SCRATCH), and any new folder directly under art/work or art/work/<asset> whose name starts with
// trial, scratch, tmp or temp (any case, with or without a leading underscore, dot or dash). Folders that were there
// before the run, and everything outside art/work (sources, exports, previews, maps), are never touched. Returns the
// folders removed, relative to the project.
std::vector<std::string> pruneRunScratch(const std::filesystem::path& project, const ArtScratchState& before);
// An asset name Studio accepts for a source file: letters, digits, - and _, at most 64.
[[nodiscard]] bool plainAssetName(const std::string& name);
// The asset a run made, when it was not named: the first GLB it wrote into art/out, else the first art/work/<asset>/
// folder it wrote into; empty when it made neither.
[[nodiscard]] std::string assetFromProduced(const std::vector<ProducedFile>& produced);

// ---- the prelude ------------------------------------------------------------------------------------------------------

// Python prepended to every `blender.run`: Cycles on the CPU (and no GPU compute device), at most 32 samples and 1280
// pixels on the long side, re-applied after any file load; `AVGEN_ART`, `AVGEN_OUT`, `AVGEN_PREVIEW` set and made; the
// working folder is the art folder. Then the rigged-model helpers (the rigged-models skill): avgen_import_model,
// avgen_attach_to_bone, avgen_export_rigged and their readers, which keep a supplied rig's skeleton, weights and clips;
// the clip helpers (avgen_new_clip, avgen_key_rotation, avgen_key_location, avgen_finish_clip, the idle and look-around
// presets, avgen_preview_clip); the retarget helpers (avgen_import_bvh, avgen_guess_bone_map, avgen_retarget).
[[nodiscard]] std::string artPrelude(const std::filesystem::path& artFolder);

// ---- the lane ---------------------------------------------------------------------------------------------------------

struct ArtLaneConfig {
    std::filesystem::path blender;    // the executable inside the bundle
    std::filesystem::path blenderMcp; // its launcher
    std::filesystem::path home;       // the person's home: the sandbox denies reading it
    std::filesystem::path tempParent; // where the lane's scratch folder is made
    std::chrono::milliseconds callTimeout{std::chrono::minutes{5}};
    std::chrono::milliseconds startTimeout{std::chrono::seconds{30}};
    // blender.run: a run's limit, and the most `timeoutSeconds` may ask for.
    std::chrono::milliseconds runTimeout{std::chrono::minutes{10}};
    std::chrono::milliseconds maxRunTimeout{std::chrono::minutes{30}};
    HoudiniConfig houdini; // hython empty: no Houdini
    // Substance 3D Designer's command-line tools (ai/designer_lane, ADR-3093): `designer.*`. Its home and temporary
    // folder are this config's.
    DesignerConfig designer;
    // Substance 3D Painter (ai/painter_lane, ADR-3130): `painter.*`, behind the looser wall, fixed actions only. Its temporary
    // folder is this config's.
    PainterConfig painter;
    // The person's own folder of Substance materials (Settings > Claude > Agents > Material library), read in place by
    // Designer and Painter; empty: none.
    std::filesystem::path materialLibrary;
    // Substance 3D Sampler (ai/sampler_lane, ADR-3131): `sampler.*`, a normal launch with the network denied.
    SamplerConfig sampler;
    bool operator==(const ArtLaneConfig&) const = default;
};

struct ArtLaneStatus {
    bool available = false; // any application can run
    std::string reason;     // why Blender cannot (empty when it can)
    std::filesystem::path blender;
    std::filesystem::path blenderMcp;
    ArtApps apps; // Blender first, then Houdini
    [[nodiscard]] nlohmann::json toJson() const;
};

// Tests and the app-choice evaluation only (never set by the app): the lane answers as the applications of `apps` that
// are `available`, every call going to `answer` instead of an application. Availability, the tools offered and the refusal
// of an application that is off are the real lane's; only what a call returns is the stand-in's.
struct ArtLaneStandIn {
    ArtApps apps;
    std::function<api::CallResult(const std::string& tool, const nlohmann::json& arguments)> answer;
};

class ArtLane {
public:
    ArtLane() = default;
    ~ArtLane(); // stop()
    ArtLane(const ArtLane&) = delete;
    ArtLane& operator=(const ArtLane&) = delete;

    // A new configuration ends a running server; the next call starts one with it.
    void configure(ArtLaneConfig config);
    // Tests and the app-choice evaluation: see ArtLaneStandIn. An empty `answer` turns it off again.
    void useStandIn(ArtLaneStandIn standIn);
    [[nodiscard]] ArtLaneConfig config() const;
    // The open project's folder (empty: none; the lane then refuses). A change ends a running server.
    void setProject(std::filesystem::path folder);
    [[nodiscard]] ArtLaneStatus status() const;
    // Whether `tool` may be offered now: its application is available, and for Blender the server (once started) offers
    // its blender-mcp tool.
    [[nodiscard]] bool offers(std::string_view tool) const;

    // Runs one art tool. On the runner's art worker; one at a time. `cancelled` is polled: when it turns true the
    // application's process group is killed and the call ends Cancelled. `produced[]` is in the result (and in error
    // details).
    // `owner` names the art delegation the call is for: Houdini keeps one session per owner (ADR-3122).
    [[nodiscard]] api::CallResult call(const std::string& tool, const nlohmann::json& arguments,
                                       const std::function<bool()>& cancelled, const std::string& owner = {});
    // The request is over: ends the applications' sessions (Houdini's), so no licence seat or memory is held for it.
    void endSessions();
    // Any thread: kills a running server and its Blender, and a running Houdini, now. True when one was running a call.
    bool cancelRunning();
    [[nodiscard]] bool busy() const;
    // Ends the server and removes the scratch folder.
    void stop();
    // The running server's pid (its process group), or -1. Tests.
    [[nodiscard]] pid_t serverPid() const;
    // The scratch folder of this run of the lane (empty before the first call). Tests.
    [[nodiscard]] std::filesystem::path scratch() const;
    // The running blender.run's Blender (its process group), or -1. Tests.
    [[nodiscard]] pid_t runningPid() const;
    // The folder Studio writes the profiles and scripts in, which no run can write (empty before the first run). Tests.
    [[nodiscard]] std::filesystem::path controlFolder() const;
    // Houdini's half of the lane. Tests.
    [[nodiscard]] HoudiniLane& houdini() { return houdini_; }

private:
    [[nodiscard]] Result<std::shared_ptr<McpStdioClient>> ensureServer(const std::function<bool()>& cancelled);
    [[nodiscard]] Result<void> ensureScratch();
    [[nodiscard]] Result<std::filesystem::path> blendFileArgument(const nlohmann::json& arguments);
    // blender.run (ADR-3155): Blender run by Studio itself. Called with `lock` held on mutex_; lets it go while Blender runs.
    [[nodiscard]] api::CallResult runBlender(std::unique_lock<std::mutex>& lock, const nlohmann::json& arguments,
                                             const std::function<bool()>& cancelled);
    [[nodiscard]] AppStatus blenderStatusLocked() const;
    void stopLocked();

    HoudiniLane houdini_; // its own locks; never takes mutex_

    mutable std::mutex mutex_;
    ArtLaneConfig config_;
    std::filesystem::path project_;
    std::filesystem::path scratch_;
    std::filesystem::path control_; // Studio's files for the runs: the sandbox reads it, never writes it
    std::filesystem::path profile_; // blender-mcp's, in control_
    unsigned runs_ = 0;
    std::shared_ptr<McpStdioClient> client_;
    std::filesystem::path clientProject_; // the project the running server was sandboxed for
    std::vector<std::string> missing_;     // mapped blender-mcp tools the server did not list
    std::string startProblem_;             // the last start failure
    std::atomic<bool> busy_{false};
    std::shared_ptr<const ArtLaneStandIn> standIn_; // under mutex_
    // What a cancel reaches, under its own mutex so `cancelRunning` never waits behind a server that is starting.
    mutable std::mutex handleMutex_;
    std::shared_ptr<McpStdioClient> runningClient_; // the server a call is using (or starting)
    pid_t runningPid_ = -1;                         // blender.run's Blender (its group), while it runs
    std::string runningMark_;                       // that run's mark (ai/run_processes)
    bool cancelRequested_ = false;                  // cancelRunning reached that run
    // painter.* (ADR-3130): a GLB is converted to OBJ by a fixed Blender script first, then the Painter lane runs.
    api::CallResult callPainter(const std::string& tool, const nlohmann::json& arguments,
                                const std::function<bool()>& cancelled, const std::string& owner);
    // character.*, motion.*, performance.* (ADR-3283): fixed scripts through blender.run.
    api::CallResult callCharacter(const std::string& tool, const nlohmann::json& arguments,
                                  const std::function<bool()>& cancelled, const std::string& owner);
    DesignerLane designer_; // its own locks: a Designer call never takes mutex_
    PainterLane painter_;   // its own locks too
    SamplerLane sampler_;   // and this
};

} // namespace avgen::ai
