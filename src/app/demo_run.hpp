#pragma once

// The acceptance-demo driver's bookkeeping (ADR-2520): the `c2demo` and `journey` arms of `--ui-script`, which drive
// Studio through an owner-facing acceptance demo and say, step by step, what held.
//
// An acceptance demo is not a benchmark: its steps wait on real state (an agent's row, a task's hold, a result on disk)
// rather than on frame numbers, because the same driver runs against the fake `claude` in seconds and against a real
// Claude account in minutes. So the driver is a list of PHASES, each polled once a frame until it says it is done or its
// timeout passes, and a table of STEPS (the demo's numbered acceptance items), each recorded once as PASS, FAIL or SKIP
// with the reason. A phase may record several steps, and in any order: the C2 demo's decision and show happen whenever
// the agents reach them.
//
//   - Every verdict is logged when it is recorded: `ui-script c2demo: step 6 decision: PASS <detail>`.
//   - A step nothing recorded by the end is NOT RUN, and counts as a failure: a driver that silently skipped a step
//     would be a demo that "passed" what it never showed.
//   - A phase that times out records its open steps as FAIL (or as SKIP, when the phase says a timeout is an honest
//     skip: a model-dependent step the real account may simply not take) and the run goes on, unless the phase is marked
//     `required`, when the rest of the run is stopped cleanly (its steps NOT RUN).
//   - Captures are queued by name ("06-decision.png"); the host writes one per frame into the output folder.
//
// ImGui-free and engine-free: tests/unit/test_demo_run.cpp.

#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app {

enum class DemoVerdict : std::uint8_t { Pass, Fail, Skip, NotRun };
[[nodiscard]] const char* demoVerdictName(DemoVerdict v);

struct DemoStepRecord {
    std::string key;  // "6", "2b"
    std::string name; // "decision"
    std::optional<DemoVerdict> verdict;
    std::string detail;
    double at = -1.0; // seconds since the run began
};

struct DemoPhase {
    std::string name;
    double timeoutSeconds = 60.0;
    // The steps this phase is responsible for: on a timeout, those still open are recorded.
    std::vector<std::string> steps;
    bool timeoutIsSkip = false; // a timeout is SKIP (model-dependent), not FAIL
    std::string timeoutReason;  // said with the timeout's verdict
    bool required = false;      // a timeout stops the run
    std::function<void()> begin;  // once, the first frame the phase runs
    std::function<bool()> poll;   // every frame; true: done
};

class DemoRun {
public:
    DemoRun(std::string arm, std::filesystem::path outDir);

    // The demo's steps, in the order the summary lists them. A step recorded without being declared is added.
    void declare(std::string key, std::string name);
    void addPhase(DemoPhase phase);

    // Records a verdict once; a second verdict for the same step is ignored (and logged). Returns false then.
    bool pass(const std::string& key, const std::string& detail);
    bool fail(const std::string& key, const std::string& detail);
    bool skip(const std::string& key, const std::string& detail);
    [[nodiscard]] bool recorded(const std::string& key) const;
    [[nodiscard]] std::optional<DemoVerdict> verdict(const std::string& key) const;

    // A capture into the output folder: `name` is a file name ("06-decision.png").
    void capture(std::string name);
    [[nodiscard]] std::optional<std::filesystem::path> takeCapture();
    [[nodiscard]] bool capturesPending() const { return !captures_.empty(); }

    // Every frame, with the seconds since the run began. Runs the current phase. True once every phase has ended (or the
    // run was stopped) and every capture has been taken.
    bool tick(double seconds);
    // Stops the run now: the remaining phases do not run; their steps are NOT RUN.
    void stop(const std::string& why);

    [[nodiscard]] bool finished() const { return finished_; }
    [[nodiscard]] double now() const { return now_; }
    [[nodiscard]] double phaseSeconds() const { return now_ - phaseStarted_; } // in the current phase
    [[nodiscard]] const std::string& arm() const { return arm_; }
    [[nodiscard]] const std::filesystem::path& outDir() const { return outDir_; }
    [[nodiscard]] const std::vector<DemoStepRecord>& steps() const { return steps_; }
    // Failures, counting NOT RUN. Valid once finished.
    [[nodiscard]] int failures() const;
    // The closing table, one line per step, then the counts: "ui-script c2demo: summary: 9 PASS, 1 SKIP, 0 FAIL, 0 NOT RUN".
    [[nodiscard]] std::vector<std::string> summary() const;

    // Where verdict lines go (the host's log::info / log::error). Unset: nowhere.
    std::function<void(bool ok, const std::string& line)> sink;

private:
    bool record(const std::string& key, DemoVerdict v, const std::string& detail);
    DemoStepRecord& slot(const std::string& key);
    void say(bool ok, const std::string& line) const;
    void endPhase();

    std::string arm_;
    std::filesystem::path outDir_;
    std::vector<DemoStepRecord> steps_;
    std::vector<DemoPhase> phases_;
    std::size_t phase_ = 0;
    bool phaseBegun_ = false;
    double phaseStarted_ = 0.0;
    double now_ = 0.0;
    bool stopped_ = false;
    bool finished_ = false;
    std::deque<std::filesystem::path> captures_;
};

// "Iteration 2: 3 change(s)" -- a short, single-line rendering of free text for a verdict's detail: newlines become
// spaces and anything past `max` characters is cut with "...".
[[nodiscard]] std::string demoClip(std::string_view text, std::size_t max = 160);

} // namespace avgen::app
