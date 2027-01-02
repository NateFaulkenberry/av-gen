#pragma once

// The review set and its auto-render (C1; ADR-2360, the plan's section 5.2 and A2 report section 4.1).
//
// The REVIEW SET is the project's list of named moments (start with four) that every iteration renders, so two
// iterations compare like for like. When an iteration of this run completes and changed something, the planner asks for
// one `render.capture` per moment (`history: seek`, the project's tier), through the existing render job path. The jobs
// are attached to the iteration by a `review` journal record, so the results stay in its group after a restart, and the
// rail shows each as its job finishes (`output.list`).
//
//   - The moments come from the project's markers: `sequence.get_state`'s cues and sections, spread across the piece,
//     topped up with fractions of its duration. Once chosen they are written (a `reviewset` record) and reused, so the
//     second iteration renders the same moments as the first.
//   - It is switchable per project (the `reviewset` record's `enabled`).
//   - Only an iteration that ran in this run, finished Done and changed something is rendered: opening an old project
//     never starts a render, and an answer that changed nothing has nothing to compare.
//   - It is skipped while a show runs and left for the person ("Render now"), never queued.
//
// ImGui-free: tests/unit/test_review_set_logic.cpp.

#include "app/workspace_journal.hpp"
#include "ui/workspace/create_results_logic.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::workspace {

class IterationLog;
struct Iteration;

// Up to `count` moments from `sequence.get_state`'s answer (`cues`, `sections`, `durationSeconds`, `audio.
// durationSeconds`), in time order, each with a name that is a file-safe word ("chorus", "t12s"). Cues and sections
// are spread evenly across the list; a short list is topped up with fractions of the duration. No duration and no
// markers: moments at 1, 3, 5 and 7 seconds.
[[nodiscard]] std::vector<app::JournalMoment> pickMoments(const nlohmann::json& sequenceState, std::size_t count = 4);

// A moment's file-safe name: lower case, letters and digits, other runs one dash ("Pre Chorus" -> "pre-chorus").
[[nodiscard]] std::string momentSlug(std::string_view name);
// The image a review render writes, relative to the project folder: `renders/review/it<N>-<slug>.png`.
[[nodiscard]] std::string reviewPath(int iterationNumber, const app::JournalMoment& moment);
// `render.capture`'s arguments for it: the time, `history: seek`, the path, and a width (the height follows the project's
// aspect): 1280, or half of `projectWidth` when that is more, so that it is a Final (ADR-3448), and never more than all of
// it. 0: the project's width is not known.
[[nodiscard]] nlohmann::json reviewCaptureArgs(int iterationNumber, const app::JournalMoment& moment, int projectWidth = 0);

// "12.5 s" / "1:02.5" for a moment's time, for the viewer's header.
[[nodiscard]] std::string momentTimeText(double seconds);

// Whether an iteration's outcome is one worth reviewing: Done, and it changed the scene, the look, the routes or files
// (any `affected` group other than Renders, or the flat list of changed parameters).
[[nodiscard]] bool changedSomething(const app::JournalOutcome& outcome);

struct ReviewFacts {
    bool projectOpen = false;
    bool writable = false;       // the project's folder can be written (the renders land beside the project)
    bool showActive = false;     // a show is running: nothing renders on its own
    bool renderAvailable = true; // `render.capture` is callable now (the engine's gate)
};

struct ReviewStep {
    enum class Kind : std::uint8_t {
        None,
        FetchMoments, // ask `sequence.get_state`, then `momentsFound`
        Render,       // submit one capture per moment, then `submitted`
    };
    Kind kind = Kind::None;
    std::string iteration; // the iteration to render (Render)
    int n = 0;
    std::vector<app::JournalMoment> moments;
};

// What the review set knows between frames: the journal's records, and the one render pass in flight.
class ReviewPlanner {
public:
    // A project's journal is read: its review set and the reviews it holds. Forgets everything else.
    void load(const std::optional<app::JournalReviewSet>& set, const std::vector<app::JournalReview>& reviews);
    // The next thing to do, if anything. Returns None while a step is in flight (`busy`).
    [[nodiscard]] ReviewStep next(const ReviewFacts& facts, const IterationLog& log);

    // `sequence.get_state` answered (or failed: pass an empty json, the fixed fallback moments are used). Returns the
    // journal record for the review set.
    [[nodiscard]] nlohmann::json momentsFound(const nlohmann::json& sequenceState, std::string_view at);
    // Every capture of a Render step was submitted (a job id, or the reason it was refused). Returns the `review`
    // record.
    [[nodiscard]] nlohmann::json submitted(const std::string& iteration, std::vector<app::JournalReviewJob> jobs,
                                           std::string_view at);

    // The person's switch. Returns the `reviewset` record to write.
    [[nodiscard]] nlohmann::json setEnabled(bool enabled, std::string_view at);
    // "Render now" for an iteration (a show ended, or the switch was off): it is rendered at the next `next`.
    void requestRender(const std::string& iterationId);

    [[nodiscard]] bool enabled() const { return enabled_; }
    [[nodiscard]] const std::vector<app::JournalMoment>& moments() const { return moments_; }
    [[nodiscard]] bool busy() const { return busy_; }
    // The review the journal holds for an iteration, null when none.
    [[nodiscard]] const app::JournalReview* reviewOf(const std::string& iterationId) const;
    // What the viewer says about an iteration's review frames when there are none ("" when nothing needs saying):
    // "Review frames not rendered: show running", "...: turned off", ...
    [[nodiscard]] std::string whyNoReview(const std::string& iterationId, const ReviewFacts& facts,
                                          const IterationLog& log) const;

    // job id -> its attachment, for every review in the journal (`groupResults`).
    using Attachment = ResultAttachment;
    [[nodiscard]] std::map<std::string, Attachment> attachments() const;

private:
    bool enabled_ = true;
    std::vector<app::JournalMoment> moments_;
    std::map<std::string, app::JournalReview> reviews_;
    std::set<std::string> forced_;   // "Render now"
    std::set<std::string> tried_;    // iterations a pass was started for in this project's life
    bool busy_ = false;
    std::string pending_;            // the iteration the pass in flight is for ("" while fetching moments)
    bool fetching_ = false;
};

} // namespace avgen::ui::workspace
