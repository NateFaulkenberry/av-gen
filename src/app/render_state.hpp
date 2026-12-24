#pragma once

// What the application is doing, and what the viewport is therefore allowed to cost (ADR-364).
//
// Until this existed there was no render state in this program at all: no enum, no `paused`, no
// `needsRedraw`, no idle throttle, no frame limiter. The only three behaviours that ever shed work
// were a 50 ms sleep when the window is minimised, a 16 ms backoff on a failed swapchain acquire,
// and `PresentMode::Fifo`. An in-app render was pumped from the main loop as `job_->step(4, 0.010)`
// while the world went on being drawn behind it at full cost, into the same device the render was
// using -- and the Render panel advertised that as a feature, because for an author iterating it
// is one.
//
// Header-only and free of ImGui, the GPU and the engine, for the reason `output_preview.hpp` is:
// the decision is four lines and it is the part that will be got wrong, so it belongs where a test
// can reach it without a device.

#include <cstdint>

namespace avgen::app {

// Deliberately NOT called "offline": ADR-351 spends that word on `QualityTier::Offline` and on the
// ADR-020 batch pipeline, and a third meaning in a state enum is the collision that ADR exists to
// prevent. This is what the program is *doing*, not how good a frame is.
enum class RenderActivity : std::uint8_t {
    Interactive,       // an author at the editor; the viewport is the product
    OfflineRaster,     // the operator's own render (Render panel or queue) is stepping; the deliverable is the product
    ApiRaster,         // a render someone else asked for (an agent's, Create's review set, any API client) is stepping
};

[[nodiscard]] constexpr const char* renderActivityName(RenderActivity a) {
    switch (a) {
    case RenderActivity::OfflineRaster: return "offline render";
    case RenderActivity::ApiRaster: return "background render";
    case RenderActivity::Interactive: break;
    }
    return "interactive";
}

struct ViewportPolicy {
    // Record and submit the world's passes into the viewport's target. False leaves the last frame
    // on the canvas, which is honest -- it is the last frame -- and the panel has to say so.
    bool drawWorld = true;
    // ALWAYS true, and a test asserts it for every combination. Progress and Cancel live in the UI,
    // and a render that cannot be cancelled because the interface stopped being drawn is a worse
    // failure than the one this file exists to fix. The field is here so that invariant is written
    // down somewhere a change has to argue with, rather than being true by accident.
    bool drawUi = true;
    // The world is drawn at a reduced cadence (`kReducedDrawIntervalMs`), not every frame: a render nobody at the editor
    // started is running, and the viewport must still show the scene as agents change it, but not at full cost.
    bool reducedRate = false;
};

// ADR-364 (amended): 8 fps. A render started by an agent or by Create's review set shares the GPU with the viewport.
// 125 ms between world frames leaves nearly all of the device to the render, and still gives about 8 chances a second
// for a newly placed model to be loaded and its compressed textures swapped in (both happen inside the world draw).
inline constexpr double kReducedDrawIntervalMs = 125.0;


// ADR-3063: `watched` is whether anything shows the world this frame (a canvas, Perform's preview, an output, the
// projector, a share). An unwatched world is not drawn: its frame would go nowhere.
[[nodiscard]] constexpr ViewportPolicy viewportPolicyFor(RenderActivity activity, bool suspendSetting,
                                                        bool watched = true) {
    ViewportPolicy p;
    // The operator's own render suspends the world when the setting says so; a background render never does, it only
    // reduces the rate.
    p.drawWorld = watched && (activity != RenderActivity::OfflineRaster || !suspendSetting);
    p.reducedRate = p.drawWorld && activity == RenderActivity::ApiRaster;
    p.drawUi = true;
    return p;
}

// Whether this frame draws the world: always at full rate; at the reduced rate once the interval has passed since the
// last world frame that was drawn.
[[nodiscard]] constexpr bool worldDrawDue(const ViewportPolicy& policy, double msSinceLastWorldFrame) {
    return policy.drawWorld && (!policy.reducedRate || msSinceLastWorldFrame >= kReducedDrawIntervalMs);
}

// ADR-3060: the live editor's frames are split into command buffers at the pass boundaries, with the offline cloud
// budget, as a render's are (ADR-2445, ADR-2710): one buffer holding a whole heavy frame is what macOS aborts. ADR-3274: a
// headless run's too -- a profile runs beside the live window, and its whole frames kept the window's from finishing.
// `abArmOff` is AVGEN_LIVE_SPLIT_OFF, the measurement arm; a `--capture-ui` splits whatever it says (ADR-2463).
[[nodiscard]] constexpr bool liveSplitsSubmissions(bool captureUi, bool abArmOff) { return captureUi || !abArmOff; }

} // namespace avgen::app
