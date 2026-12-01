#pragma once

// ADR-2341: a path-tracer capability report (pathtrace/snapshot.hpp) as the API publishes it -- render.coverage's
// answer and a hybrid job's `result.trace.coverage`, one shape for both:
//
//   {rows:     [{feature, support: full | degraded | unsupported | composited, detail, count, code}],
//    caveats:  ["..."],
//    findings: [{severity, code, feature, message, count}]}
//
// `rows` is every entry the snapshot noted for THIS frame (`code` null for a full one); `findings` is the rows that are
// not full, plus the renderer's caveats, each under its finding code (trace.degraded, trace.unsupported,
// trace.composited, trace.caveat; api/warning_codes.hpp, published in docs/api/errors.md).

#include "pathtrace/snapshot.hpp"

#include <nlohmann/json.hpp>

namespace avgen::api {

[[nodiscard]] nlohmann::json traceCoverageJson(const pathtrace::CapabilityReport& report);

} // namespace avgen::api
