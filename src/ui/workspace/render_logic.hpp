#pragma once

// The Render workspace's decisions, without a window (ADR-2398; plan E-11, E.3).
//
//   - THE FORM. A `RenderForm` is what the person has set; `buildStartRequest` turns it into `render.start`'s arguments
//     or says in a sentence what is wrong. Raster and Hybrid only: Hybrid is the owner's replacement for the pure path
//     trace (Q2), which the editor no longer starts (`avgen --pathtrace` still does). Nothing the form leaves unset is sent: the width, height, fps
//     and tier a person did not change are the project's.
//   - THE QUEUE. The engine has no held submit (U-15), so the UI sequences it: an entry is submitted when nothing this
//     session rendered is still unfinished, in the order added. `queueDue` is that decision.
//   - THE JOB ROWS. One line per job from the one jobs list, with the words a state takes, whether Cancel is offered
//     (only the operator session's own jobs: `job.cancel` is that session's), and held or waiting shown as a state.
//   - THE OUTPUT ROWS and the Review pair: which result opens in Create's compare viewer, and against which.
//
// ImGui-free: tests/unit/test_render_logic.cpp.

#include "core/project_folder.hpp"
#include "ui/session/job_feed.hpp"
#include "ui/studio/overview_model.hpp"
#include "ui/workspace/create_results_logic.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

enum class RenderOutputKind : std::uint8_t { Png, Exr, Video };
enum class RendererChoice : std::uint8_t { Raster, Hybrid };
enum class RenderCameraChoice : std::uint8_t { Shot, Viewport, Named };
enum class RenderTierChoice : std::uint8_t { Project, Preview, Realtime, High, Offline };

[[nodiscard]] const char* outputKindName(RenderOutputKind k);   // "png", "exr", "video"
[[nodiscard]] const char* tierChoiceName(RenderTierChoice t);   // "" for Project (the project's own)

struct RenderForm {
    // The range. The whole song is [0, duration); a custom range is seconds, end exclusive.
    bool wholeSong = true;
    double start = 0.0;
    double end = 4.0;
    // 0 means "the project's": not sent.
    int width = 0;
    int height = 0;
    double fps = 0.0;
    RenderOutputKind output = RenderOutputKind::Png;
    std::string path; // relative to the project folder; empty: a name made from the time
    // `path` as the person picked or typed it on the page. A path that anything else filled in opens no folder.
    std::string personPath;
    RendererChoice renderer = RendererChoice::Raster;
    // Hybrid's trace settings; 0 means "the project's" (render.renderers' defaults), not sent.
    int samples = 0;
    int bounces = 0;
    bool denoiseOverride = false; // false: the project's
    bool denoise = true;
    RenderCameraChoice camera = RenderCameraChoice::Shot;
    std::string cameraName;
    RenderTierChoice tier = RenderTierChoice::Project;
    bool preRoll = true;
    // ADR-3340: a recorded take to render instead of a range; empty: the project. `takeOffsetMs` moves its sound earlier.
    std::string take;
    double takeOffsetMs = 0.0;
};

// ADR-3414: the project's folder was renamed or moved; a place inside it goes with it.
void moveForm(RenderForm& form, const FolderMove& move);

struct BuiltRequest {
    std::optional<nlohmann::json> args; // render.start's arguments
    std::string problem;                // when `args` is empty: what to change, in a sentence
    std::string label;                  // "Whole song, video, Hybrid": the queue's and the jobs' words
    std::string doing;                  // "Rendering the whole song": the page bar's, while it runs
};

// `songSeconds` is the project's audio length (0: unknown). `stamp` names an unnamed output ("20261207-101530").
[[nodiscard]] BuiltRequest buildStartRequest(const RenderForm& form, double songSeconds, const std::string& stamp);

// A path the Choose... dialog returned, as the form holds it: relative to the project folder when it is inside it (so the
// render goes with the project), otherwise as chosen. `folder` empty: unchanged.
[[nodiscard]] std::string pathForForm(const std::string& chosen, const std::string& folder);

// Where a render of `form` goes, for a path the person named themselves outside the project.
struct OutputPlace {
    std::string path;                            // what is sent: absolute when it leaves the project, else as the form holds it
    std::optional<std::filesystem::path> folder; // the folder to open for the person's session: a video's own, or the frames'
    std::string problem;                         // why it cannot go there, for the person
};
// A video with no place of its own goes to the folder in Settings, named after the project. Anything else is unchanged.
[[nodiscard]] RenderForm inVideosFolder(RenderForm form, const std::filesystem::path& videos, const std::string& project,
                                        const std::string& stamp);
// Reads the disk; makes nothing. `home` is what a leading "~/" stands for.
[[nodiscard]] OutputPlace outputPlace(const RenderForm& form, const std::filesystem::path& projectFolder, const std::filesystem::path& home);
// What the page says when a render could not be saved to `path`.
[[nodiscard]] std::string cannotSaveTo(const std::string& path);

// "m:ss" for a time in seconds.
[[nodiscard]] std::string clockLabel(double seconds);
// "13,320".
[[nodiscard]] std::string countLabel(std::uint64_t n);
// "Video", "PNG frames", "EXR frames".
[[nodiscard]] const char* outputKindLabel(RenderOutputKind k);
// "H.264" for a codec's name in the project.
[[nodiscard]] std::string codecLabel(const std::string& codec);

// ---- the queue ----

struct QueuedRender {
    std::uint64_t id = 0;
    RenderForm form;
    std::string label;
};

class RenderQueue {
public:
    std::uint64_t add(const RenderForm& form, std::string label);
    void remove(std::uint64_t id);
    void clear();
    void projectMoved(const FolderMove& move); // ADR-3414: places inside the project's folder go with it
    [[nodiscard]] const std::deque<QueuedRender>& entries() const { return entries_; }
    [[nodiscard]] bool empty() const { return entries_.empty(); }
    // "Run": from now, entries are submitted one at a time. Stops by itself when the queue is empty.
    void run() { running_ = !entries_.empty(); }
    void pause() { running_ = false; }
    [[nodiscard]] bool running() const { return running_; }
    // The next entry, removed. Stops running when it was the last.
    std::optional<QueuedRender> take();

private:
    std::deque<QueuedRender> entries_;
    std::uint64_t nextId_ = 1;
    bool running_ = false;
};

struct QueueFacts {
    bool submitEnabled = true;     // render.start's gate
    std::size_t ownUnfinished = 0; // renders the operator session started that have not ended
    bool callInFlight = false;     // a submit is on its way
};
// True when the next queued entry should be submitted now.
[[nodiscard]] bool queueDue(const RenderQueue& queue, const QueueFacts& facts);
// How many of this session's jobs are renders that have not ended.
[[nodiscard]] std::size_t ownUnfinishedRenders(const std::vector<session::JobEntry>& jobs);

// ---- jobs ----

enum class JobTone : std::uint8_t { Running, Waiting, Held, Done, Failed, Cancelled };

struct JobRow {
    std::string id;
    std::string title;  // the render's own words when this page started it; else "Render", "Assistant: picture"
    std::string status; // "Done, 13,320 frames", "Waiting", "Held: show active", "Failed: ..."; "" while it just renders
    std::string detail; // "31 of 120 frames", while it is not ended
    JobTone tone = JobTone::Waiting;
    double progress = 0.0;
    bool showProgress = false;
    bool ended = false;
    bool canCancel = false;
    std::string cancelHint; // when it cannot be cancelled here: where it can
};
// `name`: what this page called the render when it started it, or empty.
[[nodiscard]] JobRow describeJob(const session::JobEntry& entry, const std::string& name = {});
// Newest first, at most `limit`.
[[nodiscard]] std::vector<JobRow> jobRows(const std::vector<session::JobEntry>& jobs, std::size_t limit = 40,
                                          const std::map<std::string, std::string>& names = {});
// "1 rendering, 3 waiting", "3 waiting", "Empty": what the Queue section says at its heading.
[[nodiscard]] std::string queueLabel(std::size_t rendering, std::size_t waiting);

// ---- outputs ----

enum class OutputStanding : std::uint8_t { Current, Older, Unknown };
[[nodiscard]] OutputStanding standingOf(const ResultCard& card);
// "current", "older version", "" -- and "file missing" first when the files are gone.
[[nodiscard]] std::string standingLabel(const ResultCard& card);
// The file to reveal (the video, else the first frame), or empty.
[[nodiscard]] std::string revealFile(const ResultCard& card);
[[nodiscard]] bool canReview(const ResultCard& card);
// What a file is: "Video, 13,320 frames", "480 PNG frames", "Still".
[[nodiscard]] std::string fileKindLabel(const ResultCard& card);
// Its name in its folder; the folder's own for a folder of frames.
[[nodiscard]] std::string fileName(const ResultCard& card);
// When it was made, on this machine's clock: "30 Dec, 21:14"; "" when that was not recorded.
[[nodiscard]] std::string madeLabel(const ResultCard& card);

// The newest of them for Overview: pictures that are there, renders only.
[[nodiscard]] studio::OverviewResults latestResults(const std::vector<ResultCard>& cards, std::chrono::system_clock::time_point now);

struct ReviewPair {
    std::string a;
    std::string b; // empty: nothing to compare against
};
// Opens `card` as A in Create's compare viewer, against the nearest other still: for an older one the newest current
// one, for a current one the newest older one. `cards` is output.list's order, newest first.
[[nodiscard]] ReviewPair reviewPairFor(const std::vector<ResultCard>& cards, const ResultCard& card);

// ---- the renderers ----

// What `render.renderers` says about the hybrid renderer: the project's trace defaults and the ranges.
struct HybridInfo {
    bool known = false;
    int samples = 64;
    int bounces = 4;
    bool denoise = true;
    bool denoiseAvailable = true;
    int samplesMin = 1, samplesMax = 65536;
    int bouncesMin = 0, bouncesMax = 64;
};
[[nodiscard]] HybridInfo parseHybridInfo(const nlohmann::json& renderersResult);

} // namespace avgen::ui::workspace
