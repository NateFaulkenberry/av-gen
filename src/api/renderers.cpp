#include "api/renderers.hpp"

#include "ai/tool_api.hpp"
#include "pathtrace/denoise.hpp"

#include <string>

namespace avgen::api {

namespace {

using nlohmann::json;
namespace schema = ai::schema;

json denoiseJson() {
    if (pathtrace::denoiseAvailable()) {
        return json{{"available", true}, {"backend", "oidn"}, {"version", pathtrace::denoiseVersion()}};
    }
    return json{{"available", false},
                {"reason", "this build has no denoiser (configure with -DAVGEN_PATHTRACE_DENOISE=ON; ADR-353)"}};
}

} // namespace

json rendererList() {
    return json::array({
        json{{"id", "raster"}, {"supported", true}, {"jobs", true}, {"default", true}, {"requires", {"gpu"}}},
        json{{"id", "pathtrace"},
             {"supported", true},
             {"jobs", false},
             {"backend", "embree-cpu"},
             {"requires", json::array()},
             {"denoise", denoiseJson()},
             {"note", "not a render.start/render.capture renderer at this API level: avgen --pathtrace renders it; "
                      "render.coverage reports what it would drop"}},
        json{{"id", "hybrid"},
             {"supported", true},
             {"jobs", true},
             {"backend", "embree-cpu+raster"},
             {"mode", "traced-opaque"},
             {"requires", {"gpu"}},
             {"denoise", denoiseJson()},
             {"note", "offline deliverables only; the live view and the editor's Draft view refuse it"}},
    });
}

json traceSettingsSchema() {
    return schema::object(
        {{"samples", schema::integer("Camera samples per pixel per frame", 1.0, 65536.0)},
         {"bounces", schema::integer("Surface interactions after the first hit (0: direct light only)", 0.0, 64.0)},
         {"seed", schema::integer("The sampler's seed; the image is a pure function of the scene and these", 0.0)},
         {"threads", schema::integer("CPU threads (0: every core)", 0.0, 1024.0)},
         {"denoise", schema::boolean("Denoise the traced surfaces (OIDN) before the raster composites them; needs a "
                                     "build with the denoiser (capability.list renderers[].denoise)")}});
}

// `denoise` is the value the renderer will use: the pure trace's authored one, the hybrid's resolved one (ADR-2490).
json traceSettingsJson(const app::PathTraceSettings& s, bool denoise) {
    return json{{"samples", s.samplesPerPixel},
                {"bounces", s.maxDepth},
                {"seed", s.seed},
                {"threads", s.threads},
                {"denoise", denoise}};
}

json rendererSettings(const app::PathTraceSettings& projectDefaults) {
    const json trace = traceSettingsJson(projectDefaults, projectDefaults.denoise);
    const json hybridTrace = traceSettingsJson(projectDefaults, projectDefaults.hybridDenoise());
    return json::array({
        json{{"id", "raster"},
             {"jobs", true},
             {"settings", nullptr},
             {"defaults", nullptr},
             {"note", "the request's size, rate, tier and history, as every render job"}},
        json{{"id", "pathtrace"},
             {"jobs", false},
             {"settings", traceSettingsSchema()},
             {"defaults", trace},
             {"denoise", denoiseJson()},
             {"note", "avgen --pathtrace; not a job renderer at this API level"}},
        json{{"id", "hybrid"},
             {"jobs", true},
             {"argument", "pathtrace"},
             {"settings", traceSettingsSchema()},
             {"defaults", hybridTrace},
             {"denoise", denoiseJson()},
             {"layers", json{{"traced", json::array({"the opaque surfaces the tracer represents (render.coverage lists what "
                                                          "it drops: the raster does not draw those either)"})},
                             {"raster", json::array({"sky", "fog and volumes", "blended surfaces", "water", "grid",
                                                     "refraction", "particles", "post-processing"})}}},
             {"note", "the defaults are this project's \"pathtrace\" block; a request's `pathtrace` object goes on "
                      "top; denoise defaults on when this build has the denoiser and the block does not say; "
                      "supersampling is off (the trace anti-aliases)"}},
    });
}

} // namespace avgen::api
