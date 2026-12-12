#pragma once

// The acceptance demos' driver (ADR-2520): `--ui-script c2demo` and `--ui-script journey`. It runs inside Studio's frame
// loop as the Application's friend and does what the person does in the demo -- types the request into Create and
// sends it, answers the decision card with its default, opens and closes an output window, presses Cmd+Z, pins a box
// note on a result and requests a revision, selects in Inspect and drags a row in Edit, starts a render, enters and leaves
// Perform -- through the workspaces' own actions and commands (the same calls their buttons make), and checks after each
// step what the engine, the control plane and the journal say happened. Every step waits on real state (an agent's
// row, a task's hold, a result on disk) with a generous timeout, so the same driver runs against the fake `claude`
// (`--ai-script`) in a couple of minutes and against a real Claude account in tens of minutes.
//
// Bookkeeping, logging and the summary are `DemoRun`'s (app/demo_run.hpp). The environment:
//   AVGEN_DEMO_OUT               the folder for captures and the summary (else --demo-out; else the working folder)
//   AVGEN_DEMO_REOPEN=1          the second launch: only the "reopened" step (c2demo: the journal's delegations;
//                                journey: Home offers Continue on the project the first launch made)
//   AVGEN_DEMO_TIMEOUT_SCALE     every timeout times this (default 1 against a real account, 0.25 with --ai-script)
//   AVGEN_DEMO_TIMELAPSE=<s>     a capture every <s> seconds as well, into <out>/timelapse/
//   AVGEN_DEMO_PROMPT            the C2 request, instead of the plan's obelisk sentence
//   AVGEN_DEMO_PROVOKE_DECISION=1  c2demo against a real account: the request asks the art agent to import its body as
//                                obelisk_body.glb, which tools/demo/run-demo.sh has already put (other bytes) in the
//                                project's assets/models/, so the import meets a file that exists and the engine asks
//                                the person (step 6)
//   AVGEN_DEMO_MUSIC             journey: the music for the new project (else a generated 24 s click track)

#include "app/demo_run.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace avgen::app {

class Application;

class DemoDriver {
public:
    enum class Kind : std::uint8_t { C2, Journey };
    DemoDriver(Application& app, Kind kind, std::filesystem::path outDir);

    // Once a frame, from the ui-script step.
    void step();
    [[nodiscard]] DemoRun& run() { return run_; }
    [[nodiscard]] bool done() const { return done_; }
    // The next capture due this frame, if any (the host writes it after the frame is drawn).
    [[nodiscard]] std::optional<std::filesystem::path> takeCapture();

private:
    void buildC2();
    void buildC2Reopen();
    void buildJourney();
    void buildJourneyReopen();

    // ---- helpers shared by the phases (application_demo.cpp) ----
    [[nodiscard]] double scaled(double seconds) const { return seconds * scale_; }
    bool sendRequest(const std::string& text, std::string& why);
    bool invoke(const char* command, std::string& why);
    void pressKey(int key, bool shift);
    [[nodiscard]] std::filesystem::path projectFolder() const;
    [[nodiscard]] std::uint64_t frame() const;

    Application& app_;
    Kind kind_;
    DemoRun run_;
    bool reopen_ = false;
    double scale_ = 1.0;
    double timelapse_ = 0.0;
    double nextTimelapse_ = 0.0;
    int timelapseIndex_ = 0;
    std::chrono::steady_clock::time_point began_;
    bool started_ = false;
    bool done_ = false;
    std::uint64_t frames_ = 0;
    int keyReset_ = 0; // frames until a scripted modifier is released

    // State the phases share. Named for what it holds; the phases' lambdas read and write it.
    struct State;
    std::shared_ptr<State> s_;
};

} // namespace avgen::app
