#pragma once

// The application-level state (ADR-2273; plan §5.1, A1 §4.6), derived each frame from engine facts. ImGui-free.
//
// One pure function, `deriveAppState`, from what the engine says (`session.info`) and the few things only Studio
// knows (that it is still compiling shaders, that it is in the middle of an open, the last open's answer, who closed
// the project), to what the shell shows. It holds no project data and infers nothing the engine reports: dirty is
// `revisions.dirty`, a show is `show.active` (never "the transport is playing"), read-only is `project.writable`,
// degraded is the engine's own `degraded` (ADR-2208: unresolvedCount > 0 or an asset root that cannot be written).
//
// States coexist: an open project can be dirty, degraded, an example and under a show at once. So the answer is one
// phase (what fills the window) plus flags, the banners in the order they stack, and the availability of the
// lifecycle actions with the reason when one is refused.
//
// Bind-ready, never faked: `session.info.project.degraded`, `unresolvedCount`, `externalCount` and `assetRoot` are
// read when the engine sends them (programme 115's asset-root contract) and are absent otherwise; nothing here
// computes them from paths.

#include "ui/studio/tool_outcome.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::studio {

// What fills the window.
enum class AppPhase : std::uint8_t {
    Booting, // behind the splash (ADR-3454), or no session.info yet
    Home,    // no project: session.info.project.state == "none"
    Opening, // Studio is loading a project: the body is "Opening <name>: <stage>"
    Project, // a project (or a scratch session) is open
};
[[nodiscard]] const char* appPhaseName(AppPhase phase);

// ADR-3500: one thing of a project that came from someone else that is off: a "file" outside it, a "shader", "sending"
// ("host:port"), or a shader that is "waiting" for the show to end before it is tried.
struct LeftOut {
    std::string kind;
    std::string name;
    std::string file;   // the whole path; empty for sending
    std::string detail; // why, in the engine's words
};

// One reference from the engine's asset-root report (ADR-2208): a broken one (`reason` set), or a working one outside
// the asset store (external, or unmanaged).
struct AssetItem {
    std::string pointer;
    std::string path;
    std::string kind;
    std::string reason;  // unresolved only: "missing" | "undecodable" | "refused"
    std::string message; // unresolved only: the loader's own words
};

// One line for it: "audio: song.wav (not found)".
[[nodiscard]] std::string unresolvedLine(const AssetItem& item);

// True when `warning` is the engine's free-text line for a reference that `unresolved` already lists: it opens with the
// loader's own prefix for that kind ("audio: ", "scene: ", "environment: ") and names the reference's path. Anything
// else is a different warning and stays (A1b follow-up: a missing file showed twice).
[[nodiscard]] bool coveredByUnresolved(const std::string& warning, const std::vector<AssetItem>& unresolved);
// ADR-3500: ... or a line that says what a row about a left-out file or shader says.
[[nodiscard]] bool coveredByLeftOut(const std::string& said, const std::vector<LeftOut>& leftOut);

// The answer to the last project open Studio made (`project.open`, or the local load the legacy menus use).
struct OpenRecord {
    std::filesystem::path file;          // what was asked for
    std::optional<ToolError> error;      // set when the open failed
    std::vector<std::string> warnings;   // project.open `warnings[]` (free text)
    nlohmann::json unresolved = nullptr; // project.open `unresolved[]` (ADR-2164), when present
};

// What only Studio knows.
struct StudioFacts {
    bool compiling = false;                  // the shader compile screen
    std::optional<std::string> opening;      // the name being opened, while the load runs
    std::string openingStage;                // the LoadReporter stage, "" before the first
    std::optional<OpenRecord> lastOpen;      // until the person dismisses its sheet or banner
    bool degradedDismissed = false;          // "Dismiss for this session" on the degraded banner
    std::vector<LeftOut> leftOut;            // ADR-3500: of a project that came from someone else; else empty
    bool arrivedDismissed = false;           // its banner was dismissed, or something was allowed
    bool saving = false;                     // a save call is in flight
    std::optional<ToolError> saveError;      // the last save's refusal, until dismissed
    std::optional<std::string> closedBy;     // the project went away and the person did not do it: who did
    std::vector<std::filesystem::path> exampleFiles; // the examples index's project files (absolute)
    bool scratchRun = false;                 // launched with only --audio: work with no project file
    bool perform = false;                    // Studio is in Perform mode
    bool gone = false;                       // ADR-3414: the open project was renamed, moved or deleted
    std::string followsWhen;                 // gone, and AV Gen goes on in its new place when this is so ("the render ends")
    int jobsActive = 0;                      // queued or running jobs, every source
    int agentTasksActive = 0;                // agent tasks working or waiting
};

enum class BannerKind : std::uint8_t {
    Scratch,  // "Scratch: not saved" (an --audio run with no project file)
    ReadOnly, // "Read-only: Save a copy"
    Example,  // "Example": the first save asks
    Arrived,  // ADR-3500: "This project came from someone else. N things in it are off."
    Degraded, // "N files are missing": only from structured unresolved[], the engine's degraded flag or the root state
    Warnings, // "N warnings when this project opened": free-text open warnings, which are not missing files
};
[[nodiscard]] const char* bannerKindName(BannerKind kind);

struct Banner {
    BannerKind kind;
    std::string text;
};

// One lifecycle action's availability: enabled, or the reason it is not (shown in the tooltip).
struct ActionGate {
    bool enabled = false;
    std::string reason;
};

struct AppState {
    AppPhase phase = AppPhase::Booting;

    // The project (empty in Home and Booting).
    std::string name;                 // the file's stem
    std::filesystem::path file;
    std::filesystem::path folder;
    bool hasComposition = false;
    bool dirty = false;
    bool readOnly = false;
    bool gone = false;                // no longer where it was opened (readOnly too: nothing is written there)
    bool example = false;
    bool scratch = false;
    bool degraded = false;
    std::vector<std::string> issues;          // what the asset report says is wrong, then the open's warnings, one line each
    std::vector<std::string> warnings;        // the open's free-text warnings (never a missing file)
    std::optional<std::size_t> unresolvedCount; // engine-reported (asset-root contract), when present
    std::optional<std::size_t> externalCount;   // engine-reported (asset-root contract), when present
    std::optional<std::size_t> unmanagedCount;  // in the project folder, outside assets/ (information only)
    std::vector<AssetItem> unresolved;          // the first 50 broken references, with the reason each
    std::vector<AssetItem> external;            // the first 50 working references outside the project folder
    std::vector<AssetItem> unmanaged;           // the first 50 working references in the folder, outside assets/
    std::optional<std::string> assetRoot;       // engine-reported (asset-root contract), when present
    std::optional<std::string> assetRootState;  // "none" | "ok" | "missing" | "unwritable" (asset-root contract), when present

    // The show (session.info.show).
    bool showActive = false;
    std::vector<std::string> showReasons;     // transport | liveInput | output | share | performance
    bool performance = false;                 // `performance` is among the reasons
    std::optional<double> showRemainingSeconds;
    bool gpuLockHeld = false;
    std::optional<std::string> gpuLockHolder; // the holder's name, when another process has it
    bool perform = false;

    // Transient.
    std::string openingName;
    std::string openingStage;
    bool saving = false;
    std::optional<ToolError> saveFailed;
    std::optional<OpenRecord> openFailed;     // the Open-failed sheet, over whatever is underneath
    bool previousLost = false;                // that failure left an empty session (ADR-2164): Home underneath
    std::optional<std::string> closedFromElsewhere; // the notice: "The project was closed by <who>"

    bool busy = false;
    int jobsActive = 0;
    int agentTasksActive = 0;

    std::vector<LeftOut> leftOut; // ADR-3500
    ActionGate allow;             // whether it may be allowed now

    std::vector<Banner> banners; // stacked in this order

    ActionGate newProject, open, save, saveAs, close, import;
};

[[nodiscard]] AppState deriveAppState(const nlohmann::json& sessionInfo, const StudioFacts& facts);

// "Show: output, share" -- the indicator's text, or "" when no show is running.
// What to say when a save was asked for and did not happen: "" while a save is already under way. `running` is the
// project action in progress ("import", "open", ...), "" for none.
[[nodiscard]] std::string notSavedText(const AppState& state, std::string_view running);
[[nodiscard]] std::string showIndicatorText(const AppState& state);

} // namespace avgen::ui::studio
