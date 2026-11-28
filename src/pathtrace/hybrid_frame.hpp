#pragma once

// The traced frame a hybrid job hands the raster (ADR-2256), from a holdout trace. GPU-free: it is plain data in,
// plain data out (rendering/traced_frame.hpp is a header of CPU structs).

#include "pathtrace/path_tracer.hpp"
#include "core/error.hpp"
#include "rendering/traced_frame.hpp"

namespace avgen::pathtrace {

// The traced frame a holdout trace (`TraceSettings::holdout`) makes: a pixel is the traced surface when at least half
// its camera samples hit one, and then its radiance, emission, normal and roughness are the means over the samples
// that hit (so a silhouette against the sky is the surface or the sky, never a blend of the surface with the
// tracer's idea of the sky), and its depth and id are those of its first hit. Otherwise it is a miss, and the raster
// draws its sky there.
[[nodiscard]] rendering::TracedFrame tracedFrameFrom(const Framebuffer& fb);

// ADR-2259: denoises a holdout trace in place, before `tracedFrameFrom`. The filter sees what the traced frame will
// hold -- each surface pixel's mean over the samples that hit, its albedo and normal; every pixel the raster will draw
// (fewer than half the samples hit) black, with black albedo and a zero normal -- and the surface pixels' radiance is
// replaced by the denoised value (scaled back by their coverage, so `tracedFrameFrom` divides it out again). Depth,
// ids, coverage, emission and roughness are untouched: the denoiser changes colour, never geometry or identity.
// Fails when the build has no denoiser (ADR-353) or the trace is not a holdout trace with feature buffers.
[[nodiscard]] Result<void> denoiseHoldout(Framebuffer& fb);

} // namespace avgen::pathtrace
