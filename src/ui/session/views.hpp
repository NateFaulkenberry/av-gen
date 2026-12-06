#pragma once

// Typed views of Session results (ADR-2262; plan section 8, A4 section 5.4).
//
// A panel reads a struct, not a JSON tree. Each view is hand-written for one tool's output, parsed tolerantly (a
// missing key leaves the default, a wrong type is reported in `problems`), and checked against that tool's
// `outputSchema` by tests/unit/test_ui_session_views.cpp: every top-level field a view reads must be a property the
// schema declares, so a schema change fails a named view instead of a panel at run time.
//
// Only tools with an output schema ON MAIN have views here: `session.info`, `transaction.*` and `job.*`. The level 3
// branch adds schemas for most of the catalogue; views for those land with its merge, in the module that binds them.
// A tool without a schema binds as plain JSON (`CallHandle::result().result`).

#include "api/jobs.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::session {

// `revisions`: the only source of "dirty" in Studio (ADR-2154).
struct RevisionsView {
    std::uint64_t project = 0;
    std::uint64_t scene = 0;
    std::uint64_t savedAt = 0;
    bool dirty = false;
    friend bool operator==(const RevisionsView&, const RevisionsView&) = default;
};

// `session.info.project`.
struct ProjectView {
    std::string state = "none"; // "none" | "open"
    std::string file;           // empty when none
    std::string folder;
    bool writable = false;
    bool hasComposition = false;
    // ADR-2208's asset-root report as the engine sent it (projectFolder, assetRoot, assetRootState, degraded,
    // unresolvedCount/unresolved[], externalCount/external[], unmanagedCount/unmanaged[]): verbatim, null when the
    // engine sent none of it. The Studio's application state reads it; nothing here interprets it.
    nlohmann::json assets = nullptr;
    [[nodiscard]] bool open() const { return state == "open"; }
    friend bool operator==(const ProjectView&, const ProjectView&) = default;
};

// `session.info.show.gpuLock`, verbatim (ADR-2167). Absent on a host with no show.
struct GpuLockView {
    bool held = false;      // this process holds the machine GPU lock for the show
    bool contended = false; // the show runs while another process holds it
    long holderPid = 0;
    std::string holderName; // who holds it when contended ("" when unknown)
    std::uint64_t attempts = 0;
    friend bool operator==(const GpuLockView&, const GpuLockView&) = default;
};

// `session.info.show`: never inferred from the transport in the UI.
struct ShowView {
    bool active = false;
    std::vector<std::string> reasons; // transport | liveInput | output | share (performance arrives with SHOW)
    std::optional<double> remainingSeconds;
    std::optional<GpuLockView> gpuLock;
    friend bool operator==(const ShowView&, const ShowView&) = default;
};

struct TimePolicyView {
    std::string policy;
    std::string effective;
    double renderTime = 0.0;
};

// `transaction.begin/commit/rollback/status`, and `session.info.transaction` (the open one).
struct TransactionView {
    std::string id;
    std::string label;
    std::string state; // open | committed | rolled-back | none
    bool partial = false;
    int calls = 0;
    std::uint64_t editState = 0; // commit: the history state it produced
    std::optional<RevisionsView> revisions;
};

// One entry of `session.info.tools.unavailable` / `.notPermitted`.
struct ToolReason {
    std::string name;
    std::string reason;
};

struct ToolsSummaryView {
    std::size_t supported = 0;
    std::size_t available = 0;
    std::size_t permitted = 0;
    std::vector<ToolReason> unavailable;
    std::vector<ToolReason> notPermitted;
};

// `session.info` (no `tools` argument).
struct SessionInfoView {
    std::uint64_t session = 0;
    std::string state;
    std::string clientKind;
    std::string clientName;
    std::string policy;
    int apiLevel = 0;
    std::string engineVersion;
    ProjectView project;
    RevisionsView revisions;
    ShowView show;
    TimePolicyView timePolicy;
    std::optional<TransactionView> transaction;
    std::string transactionSink;
    ToolsSummaryView tools;
};

// `job.status`, one row of `job.list`, and a record read in process (JobSources).
struct JobView {
    std::string id;
    std::string tool;
    std::string kind;
    api::JobState state = api::JobState::Queued;
    std::string phase;
    double progress = 0.0;
    std::uint64_t framesDone = 0;
    std::uint64_t framesTotal = 0;
    bool cancelRequested = false;
    std::optional<std::string> errorCode; // "BUSY", ...
    std::string errorMessage;
    [[nodiscard]] bool finished() const { return api::jobFinished(state); }
    // "held: show active", "paused: show active", "waiting for the GPU lock": states, never failures.
    [[nodiscard]] bool heldOrWaiting() const;
};

// Parsers. Each collects what did not parse into `problems` (empty on a clean parse) and never throws.
// The asset-root report's fields out of `session.info.project`, `project.get_state` or `project.refresh_assets`
// (ADR-2208), verbatim; null when none is present.
[[nodiscard]] nlohmann::json assetReportOf(const nlohmann::json& source);
[[nodiscard]] SessionInfoView parseSessionInfo(const nlohmann::json& j, std::vector<std::string>* problems = nullptr);
[[nodiscard]] RevisionsView parseRevisions(const nlohmann::json& j, std::vector<std::string>* problems = nullptr);
[[nodiscard]] TransactionView parseTransaction(const nlohmann::json& j, std::vector<std::string>* problems = nullptr);
[[nodiscard]] JobView parseJob(const nlohmann::json& j, std::vector<std::string>* problems = nullptr);
[[nodiscard]] JobView jobViewOf(const api::JobRecord& record);
[[nodiscard]] std::optional<api::JobState> parseJobState(std::string_view name);

// The top-level output fields each view reads, for the schema-conformance test.
struct ViewFields {
    std::string_view tool;
    std::span<const std::string_view> fields;
};
[[nodiscard]] std::span<const ViewFields> viewFieldTable();

} // namespace avgen::ui::session
