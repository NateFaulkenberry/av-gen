#pragma once

// Substance 3D Sampler on the art lane (ADR-3131): the art agent's `sampler.image_to_material`.
//
// One photo or scan of a real surface (from the project's references/, references/web/ or art/) becomes a tileable PBR
// material: Sampler's Image to Material, AI-powered (the default) or B2M, exported to art/materials/<name>/ under the
// shared names, with the recipe in art/src/sampler/<name>.recipe.json.
//
// The owner's decision after the supervised probe (128-substance, report 2): Sampler runs as a normal launch does, with
// ONE wall: outbound network is denied by a sandbox profile that denies nothing else. Measured on Sampler 6.1.1: with
// the network denied it licenses (through Creative Cloud's local broker), runs AI-powered Image to Material on its own
// Core ML models in seconds and exits; with the network open the same job took minutes waiting on hosts. So nothing of
// the image leaves the machine.
//
//   - Fixed actions only: Sampler runs `--run-script-silent` with Studio's own script, which reads the job (a JSON file
//     Studio writes) and does one thing. No agent-written code runs inside Sampler.
//   - Started per call; the process group is killed if Sampler has not exited once the script is done.
//   - One at a time; never during a show (a show or Stop kills it and removes what it wrote).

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

inline constexpr const char* kSamplerDefaultApp = "/Applications/Adobe Substance 3D Sampler/Adobe Substance 3D Sampler.app";

// A configured Sampler (`.app` bundle), else the default install. Empty when neither holds Sampler's executable.
[[nodiscard]] std::filesystem::path locateSampler(std::string_view configured);
[[nodiscard]] std::filesystem::path samplerExecutable(const std::filesystem::path& app);

// The sandbox profile Sampler runs under: everything allowed but outbound network.
[[nodiscard]] std::string samplerNetworkProfile(const std::string& runMark = {});
// Studio's fixed script (the same text for every job; the job is a JSON file named by AVGEN_SAMPLER_JOB).
[[nodiscard]] const std::string& samplerScript();
// The shared map name for one of Sampler's exported files ("brick_BaseColor.png" -> "baseColor"), or empty.
[[nodiscard]] std::string samplerMapForFile(std::string_view fileName);

struct SamplerToolSpec {
    std::string name;
    std::string title;
    std::string description;
    bool readOnly = false;
    bool launchesApp = false;
};
[[nodiscard]] const std::vector<SamplerToolSpec>& samplerToolSpecs();
[[nodiscard]] const SamplerToolSpec* findSamplerTool(std::string_view name);
[[nodiscard]] bool isSamplerTool(std::string_view name);
[[nodiscard]] std::vector<Tool> samplerToolDefinitions();

struct SamplerConfig {
    std::filesystem::path app;        // the Sampler `.app` bundle; empty: not found
    std::filesystem::path tempParent; // where the lane's scratch folder is made
    std::chrono::milliseconds jobTimeout{std::chrono::minutes{5}};
    std::chrono::milliseconds exitGrace{std::chrono::seconds{20}}; // after the script is done
    bool operator==(const SamplerConfig&) const = default;
};

struct SamplerStatus {
    bool available = false;
    bool installed = false;
    std::string reason;
    std::string version;
    [[nodiscard]] AppStatus appStatus() const;
};

class SamplerLane {
public:
    SamplerLane() = default;
    ~SamplerLane();
    SamplerLane(const SamplerLane&) = delete;
    SamplerLane& operator=(const SamplerLane&) = delete;

    void configure(SamplerConfig config);
    [[nodiscard]] SamplerConfig config() const;
    [[nodiscard]] SamplerStatus status() const;
    [[nodiscard]] api::CallResult call(const std::string& tool, const nlohmann::json& arguments,
                                       const std::filesystem::path& project, const std::function<bool()>& cancelled);
    bool cancelRunning();
    void stop();
    [[nodiscard]] std::filesystem::path scratch() const;

private:
    [[nodiscard]] Result<void> ensureScratchLocked();
    mutable std::mutex mutex_;
    SamplerConfig config_;
    std::filesystem::path scratch_;
    int runs_ = 0;
    LaneStops stops_; // ADR-3382
    mutable std::mutex handleMutex_;
    pid_t running_ = -1;
    RunProcesses runningRun_; // what else is that run's
};

} // namespace avgen::ai
