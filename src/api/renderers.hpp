#pragma once

// ADR-2341: the renderers this build has, as the API publishes them -- capability.list's `renderers`, render.renderers'
// settings schemas, and the `pathtrace` settings object render.start and render.capture take with
// `renderer: "hybrid"`. One table, so the three cannot disagree.
//
//   raster     the GPU rasteriser: every job before ADR-2341, and the default
//   pathtrace  the CPU path tracer alone (Embree; ADR-350..366). Listed, not a job renderer yet: `avgen --pathtrace`
//   hybrid     traced-opaque mode (ADR-2254..2259): the path tracer draws the opaque surfaces, the raster everything
//              else around them (sky, fog, blended surfaces, water, particles, post). Offline deliverables only: the
//              live view and the editor's Draft view refuse it (ADR-2255, ADR-2340), which an API job never is

#include "app/render_settings.hpp"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <utility>

namespace avgen::api {

// capability.list's `renderers`: what this build can render with, and where (supported: this build has it; whether
// this session can run GPU work is session.info's answer, as for every tool).
[[nodiscard]] nlohmann::json rendererList();

// The JSON Schema of the `pathtrace` settings object (samples, bounces, seed, threads, denoise), with ranges.
[[nodiscard]] nlohmann::json traceSettingsSchema();

// The settings object a project's "pathtrace" block (ADR-366) gives, in the schema's keys, with `denoise` the value the
// renderer in question uses (the hybrid's resolves an unwritten one, ADR-2490).
[[nodiscard]] nlohmann::json traceSettingsJson(const app::PathTraceSettings& settings, bool denoise);

// render.renderers: each renderer with its settings schema and this project's defaults.
[[nodiscard]] nlohmann::json rendererSettings(const app::PathTraceSettings& projectDefaults);

// The pixel size a render.capture / render.start call asks for, given the project's own: both given are used as they
// are; one given, the other follows the project's aspect (so a width alone never stretches the picture); neither given,
// the project's size.
[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> requestedSize(const nlohmann::json& args, std::uint32_t projectWidth,
                                                                    std::uint32_t projectHeight);

} // namespace avgen::api
