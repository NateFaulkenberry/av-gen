#pragma once

// The GPU half of checking a shader layer before it joins a project (ADR-3187). Runs on a device the caller holds
// the machine's GPU lock for (a render job's), after the static guard (shaders/shader_safety.hpp) has passed:
//
//   1. compiles the generated module, and reports the compiler's messages on the author's own lines;
//   2. builds the pipelines and draws the layer alone, off-screen, into a tiny target first (64x36), waiting with a
//      timeout rather than forever: a layer that cannot finish that frame in `timeoutSeconds` is refused;
//   3. times it at two sizes and estimates its cost at 1920x1080 from the difference (the fixed cost of a submit and
//      wait cancels out), and refuses a layer over `refuseMsAt1080p`. A GPU that was idle, or that compiles something
//      else at that moment, makes any layer look slow, so one that looks too slow is timed again before it is refused. A layer that reads scene depth is given a
//      stand-in depth picture of the frame's size, so the reads are in the estimate and in every limit, and is then
//      timed once more without it: the difference is what the depth costs.
//
// What a timeout cannot do is stop work already on the GPU: Dawn has no way to cancel a submitted command buffer and
// no watchdog of its own, so a frame that never finishes is ended only by the operating system's GPU watchdog. That is
// why the static guard bounds every loop first, and why the probe's first frame is tiny.

#include "shaders/shader_layers.hpp"
#include "shaders/shader_safety.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::gpu {
class Context;
class ShaderLibrary;
} // namespace avgen::gpu

namespace avgen::rendering {

struct ShaderProbeOptions {
    double timeoutSeconds = 3.0;    // per submitted probe frame
    double refuseMsAt1080p = 25.0;  // estimated cost over this: refused
    double warnMsAt1080p = 4.0;     // over this: a warning
    std::uint32_t frames = 3;       // timed frames per size (the fastest is kept)
    double againMs = 500.0;         // how long a layer that looks too slow is timed again before it is refused
};

// For a layer that came with somebody's project (ADR-3500). The 25 ms above is a rule of quality for what an assistant
// writes; this asks only whether the layer could hold this Mac up. A Mac with a quarter of its author's speed measures four
// times the cost, and an effect that is merely slow there is the person's to keep.
[[nodiscard]] inline ShaderProbeOptions arrivedProbe() {
    ShaderProbeOptions o;
    o.refuseMsAt1080p = 100.0;
    return o;
}

// The cost at 1920x1080 from the fastest frame at each size. `time(w, h, best)` times `frames` frames and says the fastest;
// false ends it. Nothing when a run was ended.
struct ShaderCost {
    double smallMs = 0.0;
    double largeMs = 0.0;
    double msAt1080p = 0.0;
    bool tooSlow = false; // over `refuseMsAt1080p`, also when timed again
};
[[nodiscard]] std::optional<ShaderCost> shaderCost(const std::function<bool(std::uint32_t, std::uint32_t, double&)>& time,
                                                   const ShaderProbeOptions& options);

struct ShaderProbeResult {
    bool passed = false;
    bool compiled = false;
    bool timedOut = false;
    bool deviceLost = false;
    bool overBudget = false;
    std::vector<shaders::ShaderDiagnostic> diagnostics; // compiler messages on the author's lines, and the verdicts
    double smallMs = 0.0;           // fastest frame at 64x36
    double largeMs = 0.0;           // fastest frame at 640x360
    double estimatedMsAt1080p = 0.0;
    bool readsDepth = false;               // the layer has "DEPTH" (ADR-3330)
    double estimatedDepthMsAt1080p = 0.0;  // the part of the estimate that is reading it, roughly
    std::string summary;            // one line
    [[nodiscard]] nlohmann::json toJson() const;
};

[[nodiscard]] ShaderProbeResult probeShaderLayer(gpu::Context& context, gpu::ShaderLibrary& shaders,
                                                 const shaders::ShaderLayer& layer, const ShaderProbeOptions& options = {});

} // namespace avgen::rendering
