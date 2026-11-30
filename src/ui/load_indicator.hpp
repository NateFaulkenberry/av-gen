#pragma once

// The canvas's "Opening <name> -- <stage> (i/n)" pill, as a state with one owner (ADR-2297).
//
// Two things turn it on:
//  * a deferred open (`Application::beginOpen`), which names the file and paints that name for one frame before the
//    load runs, so the freeze that follows is labelled rather than mysterious;
//  * the engine's load reporter (`Engine::setLoadReporter`), which fires for EVERY project load, whoever started it:
//    the legacy File > Open, Home, Recent, Overview, a start-up `--project`, and the operator session's
//    `project.open`.
//
// One thing turns it off, and it is the fact that makes the whole state honest: a load runs synchronously on the main
// thread (engine.hpp, `LoadStage`), so at the top of a frame no load is in progress unless one is about to be
// serviced. `frameStarted(openPending)` therefore clears the pill on every frame that has no deferred open waiting.
// That one rule covers success, failure, and every caller, including the ones that never went through `beginOpen`.
// Before it, only the deferred path cleared the pill, so any other load left it on "Finishing (9/9)" for ever.
//
// ImGui-free, so the rule is tested without a window (tests/unit/test_load_indicator.cpp).

#include <string>
#include <string_view>

namespace avgen::ui {

struct LoadIndicator {
    bool active = false;
    std::string what;  // the file being opened, when the open was requested by name; may be empty
    std::string stage; // the last stage the loader reported; empty before the first one
    int index = 0;
    int count = 1;

    // A deferred open: the name is painted on the frame before the load runs.
    void requested(std::string name) {
        *this = LoadIndicator{};
        active = true;
        what = std::move(name);
    }

    // The engine's reporter, on entering each stage of a load.
    void reported(std::string_view stageName, int stageIndex, int stageCount) {
        active = true;
        stage.assign(stageName);
        index = stageIndex;
        count = stageCount;
    }

    // Top of every frame, after the deferred open (if any) has been serviced. A load cannot be running here, so the
    // pill stays only while an open is still waiting for its frame.
    void frameStarted(bool openPending) {
        if (!openPending) {
            *this = LoadIndicator{};
        }
    }

    // The pill's text; empty when inactive. An unnamed load (the reporter alone) reads "Opening -- <stage> (i/n)"
    // rather than leaving a gap where the name would be.
    [[nodiscard]] std::string text() const {
        if (!active) {
            return {};
        }
        std::string out = "Opening";
        if (!what.empty()) {
            out += " " + what;
        }
        if (!stage.empty()) {
            out += " -- " + stage + " (" + std::to_string(index + 1) + "/" + std::to_string(count) + ")";
        }
        return out;
    }
};

} // namespace avgen::ui
