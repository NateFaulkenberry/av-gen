#pragma once

// The Create workspace's Results region, without a window (ADR-2360; C0.3; the create-layout design note, D8).
//
// The results are the project's render outputs as `output.list` reports them (each one's manifest: the job, its kind,
// when it was made, its files), grouped by the iteration that made them, newest first, then "Other results". An
// output belongs to the iteration whose run it was made during: from the iteration's start to its outcome (or to the
// next iteration's start, or now while it runs). Nothing is computed about the output itself; the card shows the
// engine's facts and a thumbnail of the output's own PNG.
//
// ImGui-free: tests/unit/test_create_results_logic.cpp.

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::workspace {

class IterationLog;

enum class ResultKind : std::uint8_t { Still, Clip };

struct ResultCard {
    std::string job;       // the engine's job id
    std::string title;     // the output's file stem (a capture) or its folder (a sequence)
    std::string author;    // "Orchestrator" for an iteration's; the job feed's source otherwise ("You"); may be ""
    std::string at;        // when the job was made (ISO-8601)
    ResultKind kind = ResultKind::Still;
    std::string image;     // a PNG to show (the capture, or a sequence's first frame); "" for a video
    std::string imageHash; // its sha256 from the manifest ("" when not recorded)
    std::string video;     // a video file, for a clip rendered as one
    std::string manifest;
    bool current = false;  // made from the scene as it is now
    bool present = true;   // its file is still on disk
    std::size_t frames = 0;
    std::string iteration; // the iteration it belongs to ("" for Other results)
    int n = 0;
    // C1 (the result viewer): a review-set render says which moment it shows (its title is then the moment's name), and
    // `older` marks a result made from an earlier state of the scene than the one open now ("older version").
    std::string moment;
    double momentTime = 0.0;
    std::string tier;    // the tier it was rendered at (`provenance.render.tier`); "" when not recorded
    std::string history; // "play" or "seek" (`provenance.render.history`)
    bool older = false;
    [[nodiscard]] bool review() const { return !moment.empty(); }
};

// A result the review set attached to an iteration (a `review` journal record): the job's iteration and moment.
struct ResultAttachment {
    std::string iteration;
    std::string moment;
    double time = 0.0;
};

// The cards in an `output.list` result (`{"outputs": [...]}`), in its order (newest first). Tolerant: an entry with
// no job or no files is skipped.
[[nodiscard]] std::vector<ResultCard> parseOutputs(const nlohmann::json& result);

struct IterationWindow {
    std::string id;
    int n = 0;
    std::chrono::system_clock::time_point from;
    std::optional<std::chrono::system_clock::time_point> to; // none: still running
};
// Every iteration's window, oldest first. An iteration with no outcome ends where the next one starts.
[[nodiscard]] std::vector<IterationWindow> iterationWindows(const IterationLog& log);

enum class ResultFilter : std::uint8_t { Everything, Stills, Clips, ThisIteration };
[[nodiscard]] const char* filterLabel(ResultFilter f);
// "everything", "stills", "clips", "iteration" (the capture flag's names).
[[nodiscard]] std::optional<ResultFilter> filterFromName(std::string_view name);

struct ResultGroup {
    std::string title;     // "Iteration 3", "Other results"
    std::string iteration; // "" for Other results
    int n = 0;
    std::vector<ResultCard> cards; // newest first
};

// `sources` maps a job id to who started it ("Assistant", "You", "Render panel"), from the job feed; an iteration's
// cards say "Orchestrator". Groups with no cards after the filter are left out. ThisIteration keeps only the newest
// iteration's group. `attached` (job id to attachment) puts a review render in the iteration that asked for it, whenever
// it finished, and orders those by their moment's time after the iteration's other results.
[[nodiscard]] std::vector<ResultGroup> groupResults(std::vector<ResultCard> cards,
                                                    const std::vector<IterationWindow>& windows, ResultFilter filter,
                                                    const std::map<std::string, std::string>& sources = {},
                                                    const std::map<std::string, ResultAttachment>& attached = {});

} // namespace avgen::ui::workspace
