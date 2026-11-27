#pragma once

// The traced frame a hybrid job hands the raster (ADR-2256), from a holdout trace. GPU-free: it is plain data in,
// plain data out (rendering/traced_frame.hpp is a header of CPU structs).

#include "pathtrace/path_tracer.hpp"
#include "rendering/traced_frame.hpp"

namespace avgen::pathtrace {

// The traced frame a holdout trace (`TraceSettings::holdout`) makes: a pixel is the traced surface when at least half
// its camera samples hit one, and then its radiance, emission, normal and roughness are the means over the samples
// that hit (so a silhouette against the sky is the surface or the sky, never a blend of the surface with the
// tracer's idea of the sky), and its depth and id are those of its first hit. Otherwise it is a miss, and the raster
// draws its sky there.
[[nodiscard]] rendering::TracedFrame tracedFrameFrom(const Framebuffer& fb);

} // namespace avgen::pathtrace
