#pragma once

// Substance 3D Painter on the art lane (ADR-3130): the art agent's `painter.*` tools.
//
//   painter.list_materials   the smart materials and materials Painter installs with itself, read from its bundle on disk
//   painter.texture          one model textured in Painter: the model loaded, its mesh maps baked, a smart material or a
//                            material fill applied, the maps exported under the shared names into art/work/<asset>/maps/
//                            and the editable project saved as art/src/painter/<asset>.spp
//
// Painter runs as a normal launch does, not in the art sandbox, from which its licence, its own folders and its preferences
// cannot be reached (the supervised probe, 128-substance, report 2). What keeps it safe instead:
//   - A looser wall: the person's files are closed to it (ai/art_sandbox personalWallProfile, ADR-3457).
//   - Fixed actions only. Studio drives Painter through Adobe's remote scripting (`--enable-remote-scripting`, an HTTP
//     JSON server on 127.0.0.1:60041) with Python Studio wrote. Every step is one of a few fixed scripts; the tool's
//     arguments reach them as data (JSON, base64), never as code. No agent-written code ever runs inside Painter.
//   - Started per call and quit right after: the remote-scripting port takes Python from any local process while
//     Painter runs. Quit is: close the project, SIGTERM, then the process group killed (Painter's aiserver child lingers).
//     Never `application.close()`, which crashes Painter and leaves a recovery prompt for the next start.
//   - A start that does not open the port within the ready deadline (a recovery, licence or update prompt) is killed and
//     reported; Studio never answers a dialog.
//   - One Painter at a time; none while the person's own Painter is open; never during a show (a show or Stop kills it).
//   - Painter opens only files of Studio's (ADR-3457): the model rewritten with nothing but its shape and material names
//     (ai/painter_mesh), a copy of a library material. It saves into the job's folder, and Studio takes the results from
//     there; a job whose reported files lie anywhere else is refused.
//   - Windowed: offscreen crashes even unsandboxed (measured).
//
// Painter updates its own preferences and folders as it does when the person opens it. Nothing here reads a credential.

#include "ai/lane_stops.hpp"
#include "ai/art_apps.hpp"
#include "ai/run_processes.hpp"
#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <sys/types.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

inline constexpr const char* kPainterDefaultApp = "/Applications/Adobe Substance 3D Painter/Adobe Substance 3D Painter.app";
inline constexpr int kPainterRemotePort = 60041;

// A configured Painter (`.app` bundle), else the default install. Empty when neither holds Painter's executable.
[[nodiscard]] std::filesystem::path locatePainter(std::string_view configured);
// `<app>/Contents/MacOS/<the executable named by its bundle>`; the default name when the bundle does not say.
[[nodiscard]] std::filesystem::path painterExecutable(const std::filesystem::path& app);

// ---- the fixed steps --------------------------------------------------------------------------------------------------

// The steps of one texturing job, in order. Each is one fixed Python script; `args` reach it as data.
enum class PainterStep : std::uint8_t { Ready, Create, Bake, Material, Export, Save, Close };
[[nodiscard]] const char* painterStepName(PainterStep s);
// The script sent for a step: Studio's fixed text with `args` (a JSON object) embedded as base64 JSON. Every script
// starts with "# avgen-painter-step: <name>" and writes what it did into the JSON file `args["result"]`.
[[nodiscard]] std::string painterStepScript(PainterStep step, const nlohmann::json& args);
// The body POSTed to /run.json for a script: {"python": "<base64>"}.
[[nodiscard]] std::string painterRequestBody(std::string_view script);
// What the remote-scripting server answered: empty on success, else the error it described.
[[nodiscard]] std::string painterReplyError(std::string_view body);
// Standard base64 (RFC 4648, padded).
[[nodiscard]] std::string base64Encode(std::string_view bytes);
// The command line Studio starts Painter with.
[[nodiscard]] std::vector<std::string> painterArgv(const std::filesystem::path& executable, int vramBudgetMb);
// A shared map name for one of Painter's exported files ("crate_occlusionRoughnessMetallic.png" -> "orm"), or empty.
[[nodiscard]] std::string painterMapForFile(std::string_view fileName);

// ---- the tools --------------------------------------------------------------------------------------------------------

struct PainterToolSpec {
    std::string name;
    std::string title;
    std::string description;
    bool readOnly = false;
    bool launchesApp = false;
};
[[nodiscard]] const std::vector<PainterToolSpec>& painterToolSpecs();
[[nodiscard]] const PainterToolSpec* findPainterTool(std::string_view name);
[[nodiscard]] bool isPainterTool(std::string_view name);
// Registry entries with schemas and annotations. Their bodies refuse: they run only on Studio's art lane.
[[nodiscard]] std::vector<Tool> painterToolDefinitions();

// ---- the lane ---------------------------------------------------------------------------------------------------------

struct PainterConfig {
    std::filesystem::path app;        // the Painter `.app` bundle; empty: not found
    std::filesystem::path home;       // the person's home folder, closed to Painter; empty: the account's
    std::filesystem::path tempParent; // where the lane's scratch folder is made
    int vramBudgetMb = 2048;          // --vram-budget
    std::filesystem::path materialLibrary; // the person's own folder of .sbsar and .spsm files, read in place; empty: none
    int port = kPainterRemotePort;    // where Painter's remote scripting listens (tests: the stand-in's)
    std::chrono::milliseconds readyTimeout{std::chrono::seconds{30}};
    std::chrono::milliseconds stepTimeout{std::chrono::minutes{5}};
    // Tests: how to tell whether the person's own Painter is open (default: a process running Painter's executable
    // that this lane did not start).
    std::function<bool()> personsPainterOpen;
    bool operator==(const PainterConfig& o) const {
        return app == o.app && home == o.home && tempParent == o.tempParent && vramBudgetMb == o.vramBudgetMb &&
               materialLibrary == o.materialLibrary && port == o.port &&
               readyTimeout == o.readyTimeout && stepTimeout == o.stepTimeout;
    }
};

struct PainterStatus {
    bool available = false;
    bool installed = false;
    std::string reason;
    std::string version;
    int smartMaterials = 0;
    int materials = 0;
    [[nodiscard]] nlohmann::json toJson() const;
    // As the art lane's availability set lists it: a window Studio owns, on the GPU, no licence port through a sandbox.
    [[nodiscard]] AppStatus appStatus() const;
};

class PainterLane {
public:
    PainterLane() = default;
    ~PainterLane(); // stop()
    PainterLane(const PainterLane&) = delete;
    PainterLane& operator=(const PainterLane&) = delete;

    void configure(PainterConfig config);
    [[nodiscard]] PainterConfig config() const;
    [[nodiscard]] PainterStatus status() const;
    // One `painter.*` tool for the open project. `mesh` for painter.texture is an OBJ (the art lane converts a GLB or FBX
    // with Blender first). `cancelled` is polled: when it turns true Painter's process group is killed and the call ends
    // Cancelled with nothing half-written in the art folder.
    [[nodiscard]] api::CallResult call(const std::string& tool, const nlohmann::json& arguments,
                                       const std::filesystem::path& project, const std::function<bool()>& cancelled);
    bool cancelRunning();
    void stop();
    [[nodiscard]] std::filesystem::path scratch() const;

private:
    api::CallResult listMaterials(const nlohmann::json& arguments) const;
    api::CallResult texture(const nlohmann::json& arguments, const std::filesystem::path& project,
                            const std::function<bool()>& cancelled);
    [[nodiscard]] Result<void> ensureScratchLocked();

    mutable std::mutex mutex_;
    PainterConfig config_;
    std::filesystem::path scratch_;
    int runs_ = 0;
    LaneStops stops_; // ADR-3382
    mutable std::mutex handleMutex_;
    pid_t running_ = -1; // Painter's process group while a job runs
    RunProcesses runningRun_; // and what else is its
};

} // namespace avgen::ai
