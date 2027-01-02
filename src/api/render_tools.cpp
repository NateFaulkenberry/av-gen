// The render and job tools (ADR-2159, Engine API stage S6; 02-session-api.md section 8): `render.capture`,
// `render.start`, `job.status`, `job.wait`, `job.cancel`, `job.list`.
//
// A render tool's body runs on the host thread and does only the cheap, checkable half, in this order, so a refusal
// costs no GPU work at all:
//   1. resolves the output through `PathPolicy::forWrite` (outside every write root: PermissionDenied);
//   2. snapshots the session's in-memory project with `Engine::writeProjectCopy` into the session's scratch
//      directory -- never the user's file, and nothing is saved, so a render right after a `parameter.set` shows it;
//   3. records the job in the session's table and hands it to the host (`Host::submitJob`: Busy when its FIFO is
//      full), then returns `{job}` at once.
// The host loads a fresh Offline engine from the snapshot, takes the machine's GPU lock, creates the device on the
// first job, and steps the RenderJob between pumps. `job.wait` blocks the caller on the table (Session::call serves
// it on the caller's thread); on the host thread it drives the jobs itself.
//
// A capture is a one-frame RenderJob: the deliverable's own render path, the same snapshot, warm-up, pre-roll and
// frame hash as a sequence. `history: play` (the default) renders and discards every frame from 0 to the frame
// first, so a capture of frame N is frame N of a render from 0; `seek` jumps there, which is O(1) but may differ by
// small amounts on stateful content (route envelopes, simulations, temporal history: the probe in ADR-2159).

#include "take/take_format.hpp"
#include "take/take_reader.hpp"
#include "take/take_writer.hpp"
#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/picture_tools.hpp"
#include "api/jobs.hpp"
#include "api/light_steps.hpp"
#include "api/picture_change.hpp"
#include "api/project_places.hpp"
#include "api/renderers.hpp"
#include "api/render_verdict.hpp"
#include "api/session.hpp"
#include "api/schema_types.hpp"
#include "api/trace_coverage.hpp"
#include "api/version.hpp"
#include "api/view_host.hpp"
#include "app/engine.hpp"
#include "app/render_settings.hpp"
#include "assets/small_copies.hpp"
#include "take/take_audio.hpp"
#include "core/hash.hpp"
#include "core/time.hpp"
#include "pathtrace/denoise.hpp"
#include "pathtrace/snapshot.hpp"
#include "scene/camera_move.hpp"
#include "scene/composition.hpp"

#include <memory>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <cctype>
#include <cmath>
#include <thread>
#include <mutex>
#include <map>

#include <unistd.h>

namespace avgen::api {
namespace {

using nlohmann::json;
namespace schema = ai::schema;
namespace fs = std::filesystem;
using ai::ToolErrorCode;
using ai::ToolResult;

std::atomic<std::uint64_t> gSnapshotSerial{1};

json anything(std::string description) { return json{{"description", std::move(description)}}; }

ToolResult noSession(std::string_view tool) {
    return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                               fmt::format("'{}' runs inside a session, and this call has none", tool),
                               "call it through api::Session::call");
}

void add(ai::ToolRegistry& r, std::string name, std::string title, std::string description, json input,
         ai::ToolAnnotations annotations, json output, ai::ToolFn fn) {
    ai::Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = std::move(annotations);
    tool.definition.since = kApiLevel; // new at this level; adding tools is not a breaking change
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

ai::ToolAnnotations renderAnnotations() {
    ai::ToolAnnotations a;
    a.readOnly = false;
    a.mutatesProject = false;
    a.mutatesSession = true; // a job record
    a.expensive = true;
    a.undoable = false;
    a.supportsCancellation = true;
    a.supportsProgress = true;
    a.deterministic = true;
    a.executionClass = ai::ExecutionClass::Job;
    a.permissions = {"gpu", "write"};
    a.requirements = {"composition"};
    return ai::withLive(a, ai::LiveShow::Never, ai::kLiveWhyJob); // ADR-2411
}

ai::ToolAnnotations jobAnnotations(bool readOnly) {
    ai::ToolAnnotations a;
    a.readOnly = readOnly;
    a.mutatesSession = !readOnly;
    a.idempotent = true;
    a.undoable = false;
    return ai::withLive(a, ai::LiveShow::Safe); // ADR-2411: reading or cancelling a job never stalls a frame
}

json provenanceSchema();

json jobRecordSchema(bool withTimedOut) {
    json props{
        {"id", schema::string("The job's id, e.g. job-3")},
        {"tool", schema::string("The tool that started it")},
        {"kind", schema::string("capture or sequence (a render); inspect, preview or validate (a CPU job, ADR-2440)",
                                {"capture", "sequence", "inspect", "preview", "validate"})},
        {"state", schema::string("Where it is in its life",
                                 {"queued", "preparing", "running", "succeeded", "failed", "cancelled"})},
        {"phase", schema::string("What it is doing now, in words (waiting for the GPU lock, loading, "
                                 "playing history, rendering; a hybrid job: \"tracing frame N of M: <stage>\", the "
                                 "stage one of building scene, building acceleration, rendering (with its samples), "
                                 "denoising)")},
        {"progress", schema::number("0..1 over the whole job, history frames included; a hybrid frame being traced "
                                    "counts by its samples (nothing while its scene and BVH build)",
                                    0.0, 1.0)},
        {"framesDone", schema::integer("Frames of the range rendered")},
        {"framesTotal", schema::integer("Frames in the range")},
        {"request", anything("The normalized request: time range, size, fps, format, history, output path")},
        {"provenance", provenanceSchema()},
        {"waitingForLock", schema::boolean("It waits for another process's machine GPU lock (phase \"waiting for the "
                                           "GPU lock\"); job.wait does not count that time against its timeout")},
        {"lockHolder", anything("Who holds the lock while waitingForLock, as the lock says; else null")},
        {"trace", anything("renderer hybrid: {active, stage, frame, samplesDone, samplesTotal, framesTraced}. `active` "
                           "while a frame traces on the CPU (the job keeps the machine's GPU lock for the whole job); "
                           "`stage` building scene | building acceleration | rendering | denoising; `frame` the range "
                           "frame being traced (0-based). Null for a raster job")},
        {"outputs", schema::array(anything("{path, frame?, bytes, sha256}"),
                                  "The files written, partial ones too when it failed or was canceled")},
        {"result", anything("When it ended: frameHashes, sequenceHash, frameHash, lightSteps (how much the brightness of "
                            "the whole frame jumps between frames, of 255: {median, p99, max, over4, largest: [{time, "
                            "step}]}, times in the song; a cut is a large step too, so check the times against your own "
                            "cuts; null for one frame or EXR), lightRepeats (how often the light repeats: {share, perSecond, "
                            "start, end, over: [{start, end}], limit}. `share` is the most of the picture, in percent, that "
                            "brightens and dims twice a second or more in any 2 s, `perSecond` how often; `over` is where the "
                            "share is above `limit`, which reads as flashing however small each step is. Null for less than "
                            "2 s, under 10 frames a second, or EXR), pictureChange (how much of the picture changes, in percent of it: "
                            "{oneFrame: {p99, max, largest: [{time, share}]}, passageSeconds, passages: [{start, end, "
                            "moving}]}. `oneFrame` is what changes at once between two frames, a cut too. `passages` are "
                            "in order of how much moves in them, most first, with changes of the light taken off; camera "
                            "movement counts. They are ranked within this render only: to compare moments, render one "
                            "range that holds them all. Null for one frame or EXR), outputs, size, drawnSize and supersample "
                            "(the size it was drawn at inside: the project's render supersample multiplies both sides), "
                            "timing, lock, warnings, gpuErrors, view {mode, features[]}, camera {source, name?, pose?, move?}, final, previewReasons, "
                            "missing (what a skipped preRoll left out of the picture), fullRender (for a Preview: the call that renders it in "
                            "full, {tool, arguments}; else null), renderer, trace "
                            "(hybrid: {renderer, samples, bounces, seed, threads, denoise, framesTraced, traceSeconds, "
                            "denoiseSeconds, interruptions, drawnPlain: the models whose surface shader the trace "
                            "could not run, by name (their own material was drawn), coverage: render.coverage's {rows, caveats, findings} for "
                            "the first traced frame}; null for raster); null before")},
        {"cancelRequested", schema::boolean("job.cancel was called")},
        {"created", schema::string("UTC, ISO 8601")},
        {"finished", anything("UTC, ISO 8601, or null")},
        {"error", anything("{code, message, recovery, details?} when it failed, else null")}};
    // `result` and `error` are null until the job ends (and `error` for a job that succeeds); the validator reads null as absent,
    // so they are described but not required.
    std::vector<std::string> required{"id", "tool", "kind", "state", "phase", "progress", "outputs"};
    if (withTimedOut) {
        props["timedOut"] = schema::boolean("The wait ended at timeoutMs with the job still unfinished");
        required.push_back("timedOut");
    }
    return schema::object(std::move(props), std::move(required), true);
}

// ADR-2163.
json provenanceSchema() {
    return schema::object(
        {{"engine", anything("api::version(): {engine, revision, branch, buildType, dirty, api, projectFormat, "
                             "sceneFormat}")},
         {"session", anything("{uid, client {kind, name, version}}")},
         {"actor", anything("ADR-2405: {role, delegation?}: who submitted the job (\"person\", \"assistant\", an attached "
                            "role, or \"<client kind>:<client name>\"); null in a context no session made")},
         {"project", anything("A render: {file (null when never saved), revision, sceneRevision, dirty} at submit")},
         {"transaction", anything("{id, label, state: open | committed | rolled-back} when submitted inside an "
                                  "explicit transaction, else null")},
         {"documents", anything("{scene, project}: the content hashes document.get reports, at submit")},
         {"snapshot", anything("{path, sha256, bytes}: the project copy the job loaded (the path lives with the "
                               "session)")},
         {"render", anything("{tier (the effective one), tierSource: project | request, history, view: full | draft, "
                             "camera: {source: shot | viewport | named | pose | move, name?, pose?: {eye, aim, fovDegrees}, move?}, "
                             "renderer, projectTier, projectSize: {width, height}, projectSamples (hybrid)}: what the project asked for "
                             "at submit")}},
        {"engine", "session"}, true); // a CPU job (ADR-2440) has no project snapshot, documents or render block
}

json rendererArgSchema() {
    return schema::string("raster (default): the GPU rasterizer. hybrid: traced-opaque mode -- the CPU path tracer "
                          "draws the opaque surfaces and the raster draws everything else around them (sky, fog, "
                          "blended surfaces, water, particles, post); render.coverage says what the trace drops. A "
                          "hybrid frame takes minutes at production samples; job.status reports its trace stages and "
                          "samples, and job.cancel stops it between sample batches. pathtrace (the tracer alone) is "
                          "refused UNSUPPORTED: it is not a job renderer at this API level (avgen --pathtrace)",
                          {"raster", "hybrid", "pathtrace"});
}

json pathtraceArgSchema() {
    json s = traceSettingsSchema();
    s["description"] = "renderer hybrid only: the trace settings, on top of the project's \"pathtrace\" block "
                       "(render.renderers has the ranges and this project's defaults)";
    return s;
}

json submittedSchema() {
    return schema::object(
        {{"job", schema::string("The job's id: pass it to job.wait, job.status or job.cancel")},
         {"previewReasons", schema::array(json{{"type", "string"}}, "Why it will be a Preview; empty for a Final")},
         {"state", schema::string("queued", {"queued"})},
         {"kind", schema::string("capture or sequence", {"capture", "sequence"})},
         {"frames", schema::integer("Frames it will render (the range is [start, end))")},
         {"start", schema::number("Range start, seconds")},
         {"end", schema::number("Range end, seconds (exclusive)")},
         {"fps", schema::number("Frames per second")},
         {"width", schema::integer("Pixels")},
         {"height", schema::integer("Pixels")},
         {"format", schema::string("png, exr or video", {"png", "exr", "video"})},
         {"history", schema::string("play or seek", {"play", "seek"})},
         {"renderer", schema::string("raster or hybrid", {"raster", "hybrid"})},
         {"pathtrace", anything("renderer hybrid: the trace settings in effect {samples, bounces, seed, threads, "
                                "denoise} (the project's \"pathtrace\" block with the request's on top); else null")},
         {"historyFrames", schema::integer("history: play -- frames rendered and discarded before the range")},
         {"preRoll", schema::boolean("history: seek -- whether the range is pre-rolled (false: skipped on request)")},
         {"path", schema::string("Where the output goes (absolute)")},
         {"view", schema::string("ADR-2206: the view it draws", {"full", "draft"})},
         {"camera", anything("ADR-2206: {source: shot | viewport | named | pose | move, name?, pose?: {eye, aim, fovDegrees}, move?: the camera.move that was given, normalized}")},
         {"final", anything("true: it will show the scene as it is (Final). false: a Preview, for your own look. null: known when "
                            "it is done (preRoll false: it depends on what the scene has)")},
         {"provenance", provenanceSchema()}},
        {"job", "state", "kind", "frames", "path", "provenance"}, true);
}

std::optional<RenderHistory> historyArg(const json& args) {
    const std::string h = args.value("history", std::string("play"));
    if (h == "play") {
        return RenderHistory::Play;
    }
    if (h == "seek") {
        return RenderHistory::Seek;
    }
    return std::nullopt;
}

std::string lowerExtension(const fs::path& p) {
    std::string e = p.extension().string();
    for (char& c : e) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return e;
}

// "a:b" in seconds, b exclusive.
std::optional<std::pair<double, double>> parseRange(const std::string& text) {
    const auto colon = text.find(':');
    if (colon == std::string::npos) {
        return std::nullopt;
    }
    try {
        std::size_t used = 0;
        const double a = std::stod(text.substr(0, colon), &used);
        if (used != colon) {
            return std::nullopt;
        }
        const std::string rest = text.substr(colon + 1);
        const double b = std::stod(rest, &used);
        if (used != rest.size() || !std::isfinite(a) || !std::isfinite(b)) {
            return std::nullopt;
        }
        return std::pair{a, b};
    } catch (...) {
        return std::nullopt;
    }
}

std::uint64_t framesIn(double start, double end, double fps) {
    return static_cast<std::uint64_t>(std::max(1.0, std::ceil((end - start) * fps - 1e-9)));
}

// ADR-2341: `renderer` and `pathtrace`. A hybrid job's trace settings are the project's "pathtrace" block with the
// request's object on top, validated as the block is; a raster job takes no `pathtrace`.
std::optional<ai::ToolError> rendererArgs(const json& args, const app::Engine& engine, RenderRequest& request) {
    const std::string renderer = args.value("renderer", std::string("raster"));
    if (renderer == "raster") {
        request.renderer = Renderer::Raster;
        if (args.contains("pathtrace")) {
            return ai::ToolError{ToolErrorCode::InvalidArguments, "`pathtrace` settings are for renderer \"hybrid\"",
                                 "pass renderer: \"hybrid\", or drop pathtrace", json{{"field", "pathtrace"}}};
        }
        return std::nullopt;
    }
    if (renderer == "pathtrace") {
        return ai::ToolError{ToolErrorCode::Unsupported,
                             "the path tracer alone is not a job renderer at this API level",
                             "render it with avgen --pathtrace, or use renderer: \"hybrid\"",
                             json{{"field", "renderer"}}};
    }
    if (renderer != "hybrid") {
        return ai::ToolError{ToolErrorCode::InvalidArguments,
                             fmt::format("renderer '{}' is not raster or hybrid", renderer),
                             "render.renderers lists the renderers", json{{"field", "renderer"}}};
    }
    request.renderer = Renderer::Hybrid;
    json block = engine.pathTraceSettings().toJson();
    if (args.contains("pathtrace")) {
        for (const auto& [key, value] : args.at("pathtrace").items()) {
            block[key == "samples" || key == "bounces" || key == "seed" || key == "threads" || key == "denoise"
                      ? key
                      : "_unknown_" + key] = value;
        }
    }
    for (const auto& [key, value] : block.items()) {
        if (key.rfind("_unknown_", 0) == 0) {
            return ai::ToolError{ToolErrorCode::InvalidArguments,
                                 fmt::format("pathtrace.{} is not a trace setting", key.substr(9)),
                                 "render.renderers lists them: samples, bounces, seed, threads, denoise",
                                 json{{"field", "pathtrace"}}};
        }
    }
    auto settings = app::PathTraceSettings::fromJson(block);
    if (!settings) {
        return ai::ToolError{ToolErrorCode::InvalidArguments, settings.error().message,
                             "render.renderers has the ranges", json{{"field", "pathtrace"}}};
    }
    // ADR-2490: a hybrid denoises by default when the build can; a written `denoise` (project or request) decides.
    const bool denoise = settings->hybridDenoise();
    if (denoise && !pathtrace::denoiseAvailable()) {
        return ai::ToolError{ToolErrorCode::Unavailable, "this build has no denoiser, so a hybrid job cannot denoise",
                             "pass pathtrace.denoise: false (capability.list renderers[].denoise says why)",
                             json{{"field", "pathtrace.denoise"}}};
    }
    request.trace.samples = settings->samplesPerPixel;
    request.trace.bounces = settings->maxDepth;
    request.trace.seed = settings->seed;
    request.trace.threads = settings->threads;
    request.trace.denoise = denoise;
    return std::nullopt;
}

json traceJson(const RenderRequest& request) {
    if (request.renderer != Renderer::Hybrid) {
        return nullptr;
    }
    return json{{"samples", request.trace.samples},
                {"bounces", request.trace.bounces},
                {"seed", request.trace.seed},
                {"threads", request.trace.threads},
                {"denoise", request.trace.denoise}};
}

// The shared half of both render tools: the size, rate and tier (the project's render block unless the call says
// otherwise), the snapshot, the record and the submission.
// ---- ADR-2206: camera and view on render.capture / render.start ------------------------------------------------

json vec3Number(const char* what) { return typing::vec3(what); }

// ADR-2770: the camera MOVE that belongs to one render.
json cameraMoveSchema() {
    json orbit = schema::object(
        {{"type", schema::string("orbit", {"orbit"})},
         {"pivot", vec3Number("The point the camera circles and looks at, in world meters (e.g. the tree's trunk "
                              "base plus its height to the crown)")},
         {"distance", schema::number("Horizontal radius of the circle, meters", 0.001)},
         {"height", schema::number("How far the eye is above (negative: below) the pivot, meters; default 0")},
         {"startAngleDegrees", schema::number("Where the orbit starts: 0 is on the pivot's +Z side (the default "
                                              "camera's side), 90 on its +X side; default 0")},
         {"degrees", schema::number("How far it turns over the whole render; default 360 (one lap). A render of "
                                    "20 s with 360 is one lap in 20 s and loops seamlessly",
                                    0.0)},
         {"laps", schema::number("Instead of degrees: laps over the whole render (1 = 360 degrees)", 0.0)},
         {"direction", schema::string("counterclockwise (default; seen from above) or clockwise",
                                      {"counterclockwise", "clockwise"})},
         {"fovDegrees", schema::number("Vertical field of view; 0 or absent keeps the film's", 0.0, 179.0)}},
        {"type", "pivot", "distance"});
    json path = schema::object(
        {{"type", schema::string("path", {"path"})},
         {"interpolation", schema::string("smooth (default; a spline through the keys) or linear",
                                          {"smooth", "linear"})},
         {"keys", schema::array(schema::object({{"time", schema::number("Seconds from the render's first frame; keys "
                                                                          "must increase",
                                                                          0.0)},
                                                 {"eye", vec3Number("Where the camera is")},
                                                 {"aim", vec3Number("What it looks at")},
                                                 {"fovDegrees", schema::number("Field of view at this key; 0 or "
                                                                               "absent keeps the film's",
                                                                               0.0, 179.0)}},
                                                {"time", "eye", "aim"}),
                                "At least two; the camera holds the first before it and the last after it")}},
        {"type", "keys"});
    return schema::object(
        {{"move", typing::anyOf({orbit, path},
                                "A camera move for THIS render only: the project, the scene and every parameter stay "
                                "exactly as they are, nothing becomes unsaved, and the move is recorded in the render's "
                                ".avgen-render.json so the clip can be re-rendered exactly. Use it for \"a video of "
                                "the camera circling X\", a fly-by or a push-in -- never change camera parameters "
                                "(camera/orbitSpeed and so on) to make a one-off clip, because that stays in the "
                                "project")}},
        {"move"});
}

json cameraInputSchema() {
    return typing::anyOf(
        {schema::string("shot (the film's director; the default) or viewport (the pose the host's viewport is drawing "
                        "now, held for the whole render)",
                        {"shot", "viewport"}),
         cameraMoveSchema(),
         schema::object({{"name", schema::string("An authored camera (cameraDirection.cameras), by display name or "
                                                 "slug; pinned for the whole render")}},
                        {"name"}),
         schema::object({{"eye", typing::vec3("Where the camera is")},
                         {"aim", typing::vec3("What it looks at")},
                         {"fovDegrees", schema::number("Vertical field of view; 0 or absent keeps the film's", 0.0,
                                                       179.0)}},
                        {"eye", "aim"})},
        "What the render looks through (default shot). A pose or a name is held for every frame of the range; a "
        "`move` (an orbit around a point, or a keyed path) moves through the range and belongs to this render alone");
}

json viewInputSchema() {
    return schema::string("full (default): the final picture; draft: the Draft view (ADR-2200), a fast look, "
                          "always a Preview",
                          {"full", "draft"});
}

// Fills request.camera / cameraSource / view from the arguments; a refusal when they cannot be honoured.
std::optional<ToolResult> cameraAndView(const json& args, ai::ToolContext& ctx, RenderRequest& request) {
    request.view = rendering::viewModeFromName(args.value("view", std::string("full"))).value_or(rendering::ViewMode::Full);
    if (!args.contains("camera")) {
        return std::nullopt;
    }
    const json& c = args.at("camera");
    if (c.is_string()) {
        if (c.get<std::string>() == "shot") {
            return std::nullopt;
        }
        // viewport
        ViewHost* view = ctx.session() != nullptr ? ctx.session()->host().view() : nullptr;
        const std::optional<ViewportPose> pose = view != nullptr ? view->viewportCamera() : std::nullopt;
        if (!pose) {
            return ToolResult::failure(ToolErrorCode::Unavailable, "this host has no viewport to look through",
                                       "give a pose {eye, aim} or an authored camera {name}",
                                       json{{"field", "camera"}});
        }
        request.camera = app::RenderCamera::pose(pose->eye, pose->aim, pose->fovDegrees);
        request.cameraSource = "viewport";
        // ADR-3342: a viewport on the film's camera follows what is being played; take the camera without it. A
        // viewpoint the person moved by hand is theirs to look through and is left as it is.
        if (ctx.engine().playingHeard()) {
            const scene::Camera& live = ctx.engine().scene().camera;
            const glm::vec3 eye(pose->eye[0], pose->eye[1], pose->eye[2]);
            const glm::vec3 aim(pose->aim[0], pose->aim[1], pose->aim[2]);
            if (glm::distance(live.position, eye) < 1e-3f && glm::distance(live.target, aim) < 1e-3f) {
                const scene::Camera& clean = ctx.engine().seenByAgent().scene().camera;
                request.camera = app::RenderCamera::pose(&clean.position.x, &clean.target.x,
                                                         glm::degrees(clean.effectiveFovY()));
            }
        }
        return std::nullopt;
    }
    if (c.contains("move")) {
        auto move = scene::cameraMoveFromJson(c.at("move"));
        if (!move) {
            return ToolResult::failure(ToolErrorCode::InvalidArguments, move.error().message,
                                       "an orbit needs {type: \"orbit\", pivot, distance}; a path needs {type: "
                                       "\"path\", keys: [{time, eye, aim}, ...]}",
                                       json{{"field", "camera.move"}});
        }
        request.camera = app::RenderCamera::moving(std::move(*move));
        request.cameraSource = "move";
        return std::nullopt;
    }
    if (c.contains("name")) {
        const std::string name = c.at("name").get<std::string>();
        const std::vector<std::string> names = ctx.engine().cameraNames();
        // By display name, or by its slug (lower case, runs of anything else as one '-'), as Engine::pinCamera
        // resolves it. An unknown name is refused now, with the names, rather than when the job starts.
        const auto slug = [](std::string_view s) {
            std::string out;
            for (const char ch : s) {
                const auto c = static_cast<unsigned char>(ch);
                if (std::isalnum(c) != 0) {
                    out.push_back(static_cast<char>(std::tolower(c)));
                } else if (!out.empty() && out.back() != '-') {
                    out.push_back('-');
                }
            }
            while (!out.empty() && out.back() == '-') {
                out.pop_back();
            }
            return out;
        };
        const bool known = std::any_of(names.begin(), names.end(), [&](const std::string& n) {
            return n == name || slug(n) == slug(name);
        });
        if (!known) {
            return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("no authored camera '{}'", name),
                                       names.empty() ? std::string("this project has none; use camera: \"shot\" "
                                                                   "or a pose")
                                                     : fmt::format("one of: {}", fmt::join(names, ", ")),
                                       json{{"field", "camera"}});
        }
        request.camera = app::RenderCamera::named(name);
        request.cameraSource = "named";
        return std::nullopt;
    }
    float eye[3];
    float aim[3];
    for (int i = 0; i < 3; ++i) {
        eye[i] = c.at("eye").at(i).get<float>();
        aim[i] = c.at("aim").at(i).get<float>();
    }
    request.camera = app::RenderCamera::pose(eye, aim, c.value("fovDegrees", 0.0f));
    request.cameraSource = "pose";
    return std::nullopt;
}

} // namespace

json renderCameraJson(const RenderRequest& q) {
    json camera{{"source", q.cameraSource}};
    if (q.camera.kind == app::RenderCamera::Kind::Named) {
        camera["name"] = q.camera.name;
    } else if (q.camera.kind == app::RenderCamera::Kind::Move) {
        camera["move"] = scene::cameraMoveToJson(q.camera.move); // ADR-2770: a valid `camera.move` argument as it stands
    } else if (q.camera.kind == app::RenderCamera::Kind::Pose) {
        camera["pose"] = json{{"eye", {q.camera.eye[0], q.camera.eye[1], q.camera.eye[2]}},
                              {"aim", {q.camera.aim[0], q.camera.aim[1], q.camera.aim[2]}},
                              {"fovDegrees", q.camera.fovDegrees}};
    }
    return camera;
}

namespace {

constexpr std::uint64_t kMostAgentFrames = 120;

// What render.capture and render.start say of a result (ADR-3448).
#define AVGEN_FINAL_RENDER_TEXT                                                                                            \
    "The result is Final (`final` true) when it shows the scene as it is: the Full view, the project's quality, the "      \
    "frames before it played, and at least half the project's size each way. Anything less is a Preview, with "            \
    "`previewReasons`: good for your own checks, not for showing the person or for judging a fault. "

// ADR-3448, `sameAs`: fills the arguments the caller left out from the record beside an earlier render.
std::optional<ToolResult> likeRender(json& args, ai::ToolContext& ctx, bool capture) {
    if (!args.contains("sameAs")) {
        return std::nullopt;
    }
    const std::string given = args.at("sameAs").get<std::string>();
    const auto refuse = [&](ToolErrorCode code, std::string message, std::string recovery) {
        return ToolResult::failure(code, std::move(message), std::move(recovery), json{{"field", "sameAs"}});
    };
    const auto file = ctx.paths().forRead(given);
    if (!file) {
        return ToolResult::failure(file.error());
    }
    const json record = renderRecordOf(*file);
    const std::string by = record.is_object() ? record.value("tool", std::string{}) : std::string{};
    if ((by != "render.capture" && by != "render.start") || !record.contains("request") || !record["request"].is_object()) {
        return refuse(ToolErrorCode::NotFound, fmt::format("'{}' has no record of how it was rendered", given),
                      "output.list names the renders that have one; or give the time and the camera yourself");
    }
    const json provenance = record.value("provenance", json::object());
    if (provenance.contains("take")) {
        return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' is a recorded take, which plays its own notes", given),
                      "render it with render.start and `take`");
    }
    const json& was = record["request"];
    const double start = was.value("start", 0.0);
    const double end = was.value("end", start);
    double time = start;
    if (const double fps = was.value("fps", 0.0); capture && fps > 0.0 && record.contains("outputs")) {
        for (const json& o : record["outputs"]) { // one frame of a sequence is its own moment
            if (o.value("path", std::string{}) == file->filename().string() && o.contains("frame") && o["frame"].is_number()) {
                time = start + o["frame"].get<double>() / fps;
            }
        }
    }
    const bool ranged = args.contains("range");
    if (capture && !args.contains("frame") && !args.contains("time")) {
        args["time"] = time;
    } else if (capture) {
        time = args.contains("frame") ? args["frame"].get<double>() / args.value("fps", ctx.engine().renderSettings().fps)
                                      : args["time"].get<double>();
    } else if (!ranged) {
        args["range"] = fmt::format("{}:{}", start, end);
    }
    if (const json camera = was.value("camera", json::object()); !args.contains("camera") && camera.is_object()) {
        if (camera.contains("name")) {
            args["camera"] = json{{"name", camera["name"]}};
        } else if (camera.contains("pose")) {
            args["camera"] = camera["pose"];
        } else if (camera.contains("move") && !capture) {
            if (ranged) {
                return refuse(ToolErrorCode::InvalidArguments, "that clip's camera has a move of its own, which belongs to its whole range",
                              "leave out range");
            }
            args["camera"] = json{{"move", camera["move"]}};
        } else if (camera.contains("move")) {
            const auto move = scene::cameraMoveFromJson(camera["move"]);
            if (!move) {
                return refuse(ToolErrorCode::InvalidArguments, move.error().message, "give the camera yourself");
            }
            const scene::CameraPose pose = scene::evaluateCameraMove(*move, time - start, end - start);
            args["camera"] = json{{"eye", {pose.position.x, pose.position.y, pose.position.z}},
                                  {"aim", {pose.target.x, pose.target.y, pose.target.z}},
                                  {"fovDegrees", pose.fovDegrees}};
        }
    }
    if (!args.contains("renderer") && was.contains("renderer") && was["renderer"].is_string()) {
        args["renderer"] = was["renderer"];
    }
    if (!args.contains("history")) {
        args["history"] = "seek"; // with its pre-roll: a Final without every frame from 0
    }
    // The project's size; a picture of another shape keeps its shape, and is at least that size.
    const double w = was.value("width", 0.0);
    const double h = was.value("height", 0.0);
    const app::RenderSettings& project = ctx.engine().renderSettings();
    if (!args.contains("width") && !args.contains("height") && w > 0.0 && h > 0.0 &&
        std::abs(w / h * project.height / project.width - 1.0) > 0.01) {
        const double scale = std::max({1.0, project.width / w, project.height / h});
        args["width"] = static_cast<std::int64_t>(std::llround(w * scale));
        args["height"] = static_cast<std::int64_t>(std::llround(h * scale));
    }
    return std::nullopt;
}

ToolResult submit(const json& args, ai::ToolContext& ctx, const std::string& tool, RenderRequest request,
                  const fs::path& reported, const std::function<Result<void>(const fs::path&)>& amend = {}) {
    Session* session = ctx.session();
    app::Engine& engine = ctx.engine();
    if (!session->host().canRender()) {
        return ToolResult::failure(ToolErrorCode::Unavailable, "this host cannot render",
                                   "run it in avgen serve or avgen call on a machine with a GPU", json{{"field", "gpu"}});
    }
    const app::RenderSettings& project = engine.renderSettings();
    request.fps = args.value("fps", project.fps);
    std::tie(request.width, request.height) = requestedSize(args, project.width, project.height);
    request.tier = args.value("tier", std::string{});
    request.preRoll = args.value("preRoll", true); // ADR-2235
    if (!(request.fps > 0.0) || request.width == 0 || request.height == 0) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, "fps, width and height must be positive");
    }
    // ADR-3385: a folder of frames is some fifty times the size of a clip of them. Studio's own agents check motion on a
    // clip; a person's render, a short run and frames the person asked for are never refused.
    const bool wanted = args.value("deliverFrames", false);
    const std::uint64_t asked = framesIn(request.startSeconds, request.endSeconds, request.fps);
    if (tool == "render.start" && request.format != RenderFormat::Video && !wanted && asked > kMostAgentFrames &&
        session->client().kind == ClientKind::StudioAgent) {
        return ToolResult::failure(
            ToolErrorCode::InvalidArguments,
            fmt::format("{} frames as pictures is too many for a check (at most {})", asked, kMostAgentFrames),
            "render a clip instead: output \"video\" with a .mp4 path, then look at it with footage.look (`consecutive`, `part`). A clip "
            "loses about a tenth of the finest shimmer, so judge flicker smaller than a pixel on a few PNG frames of the worst "
            "moment. If the person asked for the frames themselves, pass deliverFrames: true",
            json{{"field", "output"}});
    }
    if (auto refused = cameraAndView(args, ctx, request)) {
        return std::move(*refused);
    }
    if (auto refused = rendererArgs(args, engine, request)) {
        return ToolResult::failure(std::move(*refused));
    }
    // ADR-2341 with ADR-2340: traced-opaque mode is refused in any view but Full, so a hybrid Draft render is refused
    // here, with the reason, before any work rather than failing at its first frame.
    if (request.renderer == Renderer::Hybrid && request.view != rendering::ViewMode::Full) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                   "renderer \"hybrid\" draws the deliverable: traced-opaque mode is refused in the "
                                   "Draft view (ADR-2340)",
                                   "drop view: \"draft\", or render it with renderer \"raster\"",
                                   json{{"field", "view"}});
    }
    auto scratch = session->scratchDir();
    if (!scratch) {
        return ToolResult::failure(ToolErrorCode::Internal, scratch.error().message);
    }
    // The in-memory project, as it is now: no save, and the user's file is not touched.
    const std::uint64_t serial = gSnapshotSerial.fetch_add(1, std::memory_order_relaxed);
    const fs::path snapshot = *scratch / fmt::format("snapshot-{}.json", serial);
    if (auto r = engine.writeProjectCopy(snapshot); !r) {
        return ToolResult::failure(ToolErrorCode::Internal,
                                   fmt::format("cannot snapshot the project for the render: {}", r.error().message));
    }
    if (amend) { // ADR-3187: shader.check renders the project with its candidate layer in place
        if (auto r = amend(snapshot); !r) {
            std::error_code ignored;
            fs::remove(snapshot, ignored);
            return ToolResult::failure(ToolErrorCode::Internal,
                                       fmt::format("cannot prepare the project copy for the render: {}", r.error().message));
        }
    }
    request.project = snapshot;
    const std::uint64_t frames = framesIn(request.startSeconds, request.endSeconds, request.fps);
    const auto historyFrames =
        request.history == RenderHistory::Play
            ? static_cast<std::uint64_t>(std::floor(request.startSeconds * request.fps + 1e-6))
            : std::uint64_t{0};
    json normalised{{"start", request.startSeconds},
                    {"end", request.endSeconds},
                    {"fps", request.fps},
                    {"width", request.width},
                    {"height", request.height},
                    {"format", renderFormatName(request.format)},
                    {"history", renderHistoryName(request.history)},
                    {"tier", request.tier.empty() ? json(nullptr) : json(request.tier)},
                    {"view", rendering::viewModeName(request.view)},
                    {"camera", renderCameraJson(request)},
                    {"renderer", rendererName(request.renderer)},
                    {"pathtrace", traceJson(request)},
                    {"path", reported.string()}};
    if (wanted) {
        normalised["deliverFrames"] = true; // the clean-up leaves these alone
    }
    // ADR-2163: what this job renders, fixed now: the documents as document.get hashes them, the revisions, the
    // engine, the session, the effective tier and the snapshot's own hash.
    std::error_code ec;
    const auto snapshotSha = sha256File(snapshot);
    const fs::path projectFile = engine.projectPath();
    const app::ProjectRevisions& revisions = engine.revisions();
    const ClientInfo client = session->client();
    json provenance{
        {"engine", version().toJson()},
        {"session", json{{"uid", session->uid()}, {"client", client.toJson()}}},
        {"actor", ctx.actor()}, // ADR-2405: who submitted it, fixed here like the transaction
        {"project",
         json{{"file", projectFile.empty() ? json(nullptr) : json(projectFile.string())},
              {"revision", revisions.project},
              {"sceneRevision", revisions.scene},
              {"dirty", revisions.dirty()}}},
        {"transaction", nullptr},
        {"documents",
         json{{"scene", engine.composition() != nullptr ? json(documentHash(engine.composition()->toJson()))
                                                        : json(nullptr)},
              {"project", documentHash(engine.projectDocument(projectFile.empty() ? snapshot : projectFile))}}},
        {"snapshot", json{{"path", snapshot.string()},
                          {"sha256", snapshotSha ? json(*snapshotSha) : json(nullptr)},
                          {"bytes", static_cast<std::uint64_t>(fs::file_size(snapshot, ec))}}},
        {"render", json{{"tier", request.tier.empty() ? project.tier : request.tier},
                        {"tierSource", request.tier.empty() ? "project" : "request"},
                        {"projectTier", project.tier}, // ADR-3448
                        {"projectSize", json{{"width", project.width}, {"height", project.height}}},
                        {"history", renderHistoryName(request.history)},
                        {"view", rendering::viewModeName(request.view)},
                        {"camera", renderCameraJson(request)},
                        {"renderer", rendererName(request.renderer)}}}};
    if (request.renderer == Renderer::Hybrid) {
        provenance["render"]["projectSamples"] = engine.pathTraceSettings().samplesPerPixel;
    }
    if (!request.takeDir.empty()) { // ADR-3340: which performance, as it was, and how its sound was moved
        const auto events = sha256File(request.takeDir / take::kEventsFile);
        const auto header = sha256File(request.takeDir / take::kHeaderFile);
        provenance["take"] = json{{"name", request.takeDir.filename().string()},
                                  {"eventsSha256", events ? json(*events) : json(nullptr)},
                                  {"headerSha256", header ? json(*header) : json(nullptr)},
                                  {"offsetMs", request.takeOffsetMs}};
    }
    if (request.rehearsal) {
        provenance["liveFingerprint"] = liveFingerprint(engine); // ADR-3360
    }
    JobTable& table = session->jobs();
    const std::string id = table.create(tool, request.capture ? "capture" : "sequence", normalised, snapshot.string());
    request.jobId = id;
    if (request.capture) {
        // The staging folder is named by the job's number, not its id (which holds the session uid and a '/').
        request.outputDir = *scratch / (id.substr(id.rfind('/') + 1) + "-staging");
    }
    provenance["transaction"] = session->recordJobInTransaction(id);
    table.update(id, [&](JobRecord& r) {
        r.framesTotal = frames;
        r.provenance = provenance;
    });
    if (auto refused = session->host().submitJob(JobSubmission{session->jobTable(), request})) {
        table.discard(id); // the call failed: no job exists
        std::error_code ignored;
        fs::remove(snapshot, ignored);
        return ToolResult::failure(std::move(*refused));
    }
    // ADR-3448: what is known already. A skipped pre-roll is judged when the job has seen the scene at that instant.
    json facts{{"tool", tool}, {"request", normalised}, {"provenance", provenance}};
    if (request.preRoll || request.history == RenderHistory::Play || request.startSeconds <= 0.0) {
        facts["preRoll"] = json::object();
    }
    const RenderVerdict verdict = renderVerdict(facts);
    json out{{"job", id},
             {"state", "queued"},
             {"kind", request.capture ? "capture" : "sequence"},
             {"frames", frames},
             {"start", request.startSeconds},
             {"end", request.endSeconds},
             {"fps", request.fps},
             {"width", request.width},
             {"height", request.height},
             {"format", renderFormatName(request.format)},
             {"history", renderHistoryName(request.history)},
             {"renderer", rendererName(request.renderer)},
             {"pathtrace", traceJson(request)},
             {"historyFrames", historyFrames},
             {"preRoll", request.preRoll},
             {"path", reported.string()},
             {"view", rendering::viewModeName(request.view)},
             {"camera", renderCameraJson(request)},
             {"provenance", std::move(provenance)}};
    putVerdict(out, verdict);
    std::string summary = fmt::format("{} queued: {} frame(s) at {}x{} -> {}", id, frames, request.width, request.height,
                                      reported.string());
    if (const std::string label = verdictLabel(verdict); !label.empty()) {
        summary += "; " + label;
    }
    return ToolResult::ok(std::move(out), std::move(summary));
}

// ADR-3448: what a finished render is, and how to render a Preview in full; empty while it runs and for other jobs.
std::string finishedVerdict(const JobRecord& r) {
    if (r.state != JobState::Succeeded || !r.result.is_object() || !r.result.contains("previewReasons")) {
        return {};
    }
    RenderVerdict v;
    if (r.result["final"].is_boolean()) {
        v.final = r.result["final"].get<bool>();
    }
    v.reasons = r.result["previewReasons"].get<std::vector<std::string>>();
    return verdictLine(v, r.result.value("fullRender", json(nullptr)));
}

ToolResult recordResult(const JobRecord& r) {
    std::string summary = fmt::format("{} {}{}", r.id, jobStateName(r.state),
                                      r.phase != jobStateName(r.state) ? ": " + r.phase : std::string{});
    if (const std::string line = finishedVerdict(r); !line.empty()) {
        summary += "; " + line;
    }
    return ToolResult::ok(r.toJson(), std::move(summary));
}

ToolResult unknownJob(const std::string& id) {
    return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("no job '{}' in this session", id),
                               "job.list reports this session's jobs; output.list finds results from other sessions",
                               json{{"field", "id"}});
}

// ---- ADR-2341: render.coverage -----------------------------------------------------------------------------------

// The frame a render at `seconds` would trace: a fresh Offline engine from a copy of the session's in-memory project,
// sought and updated once as RenderJob positions a frame (the probe.frame pattern, ADR-2159), then the path tracer's
// snapshot of it. CPU only: no device, no lock, nothing written but the copy (removed).
// The answers already computed, per (session, project and scene revision, renderer, fps, time): a second call for the
// same frame of an unchanged project is a lookup, not a project load. Bounded; any thread.
struct CoverageCache {
    std::mutex mutex;
    std::map<std::string, json> answers;
    static constexpr std::size_t kMax = 64;
};
CoverageCache& coverageCache() {
    static CoverageCache cache;
    return cache;
}

ToolResult coverageAt(const json& args, ai::ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    // ADR-2341 (113's review): a private project load is real work. Refused while a show runs, for every client kind
    // (the live policy exempts Studio's own sessions; this does not), as a job is.
    if (Session* session = ctx.session(); session != nullptr && session->host().showRunning()) {
        json details{{"field", "show"}};
        if (const auto remaining = session->host().showRemainingSeconds(); remaining && *remaining > 0.0) {
            details["retryAfterMs"] = static_cast<std::int64_t>(std::ceil(*remaining * 1000.0));
        }
        return ToolResult::failure(ToolErrorCode::Busy,
                                   "render.coverage loads the project into a private engine, which competes with the "
                                   "live show for the machine",
                                   "retry when the show stops", std::move(details));
    }
    if (engine.composition() == nullptr) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition, "this session has no composition to trace",
                                   "create a project with a scene or open one that has a scene");
    }
    const std::string renderer = args.value("renderer", std::string("hybrid"));
    if (renderer != "hybrid" && renderer != "pathtrace") {
        return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                   fmt::format("renderer '{}' has no coverage: it is hybrid or pathtrace", renderer),
                                   "the raster draws everything; render.renderers lists the renderers",
                                   json{{"field", "renderer"}});
    }
    const double fps = args.value("fps", engine.renderSettings().fps);
    if (!(fps > 0.0)) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, "fps must be positive", "", json{{"field", "fps"}});
    }
    const double seconds = args.contains("frame") ? static_cast<double>(args.at("frame").get<std::int64_t>()) / fps
                                                  : args.value("time", 0.0);
    const app::ProjectRevisions& revisions = engine.revisions();
    const std::string key =
        fmt::format("{}|{}|{}|{}|{}|{:.9f}|{:.9f}",
                    ctx.session() != nullptr ? ctx.session()->uid() : fmt::format("{}", static_cast<const void*>(&engine)),
                    revisions.project, revisions.scene, renderer, engine.projectPath().string(), fps, seconds);
    {
        CoverageCache& cache = coverageCache();
        std::lock_guard lock(cache.mutex);
        if (const auto it = cache.answers.find(key); it != cache.answers.end()) {
            json out = it->second;
            out["cached"] = true;
            std::string summary = fmt::format("{} at {:.3f} s: {} row(s) (cached)", renderer,
                                              out["time"].get<double>(), out["rows"].size());
            return ToolResult::ok(std::move(out), std::move(summary));
        }
    }
    fs::path copy;
    if (Session* session = ctx.session()) {
        auto scratch = session->scratchDir();
        if (!scratch) {
            return ToolResult::failure(ToolErrorCode::Internal, scratch.error().message);
        }
        copy = *scratch / fmt::format("coverage-{}.json", gSnapshotSerial.fetch_add(1, std::memory_order_relaxed));
    } else {
        std::error_code ec;
        copy = fs::temp_directory_path(ec) /
               fmt::format("avgen-coverage-{}-{}.json", static_cast<long long>(::getpid()),
                           gSnapshotSerial.fetch_add(1, std::memory_order_relaxed));
    }
    // ADR-3356: the copy is taken here, on the host thread; the engine is built, replayed and read on the offline worker
    // while the caller waits, so the window and the other tools are not held. The engine is only read.
    auto document = std::make_shared<app::Engine::AutosaveSnapshot>(engine.recoveryDocument(copy));
    app::OfflineSpec spec;
    spec.copy = copy;
    spec.seconds = seconds;
    spec.fps = fps;
    const double window = previewReplayWindow(seconds, kExactStillSeconds); // ADR-3352
    spec.replayWindow = window;
    return ctx.look([document, spec, renderer, window, key](app::OfflineEnv& env) mutable -> ToolResult {
        spec.text = app::Engine::snapshotText(std::move(*document));
        *document = {};
        auto fresh = env.views.acquire(spec, env.control);
        if (!fresh) {
            return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                       fmt::format("the project could not be evaluated: {}", fresh.error().message));
        }
        const FrameTime t = env.views.frameTime();
    pathtrace::SnapshotOptions options;
    options.rasterOwnedPassThrough = renderer == "hybrid";
    const pathtrace::Snapshot snapshot = pathtrace::buildSnapshot((*fresh)->scene(), nullptr, t.renderTime, options);
    json coverage = traceCoverageJson(snapshot.capabilities);
    std::size_t notFull = 0;
    for (const json& row : coverage["rows"]) {
        notFull += row["support"] != "full" ? 1 : 0;
    }
    const std::size_t rows = coverage["rows"].size();
    json out{{"renderer", renderer},
             {"time", t.renderTime},
             {"empty", snapshot.empty()},
             {"rows", std::move(coverage["rows"])},
             {"caveats", std::move(coverage["caveats"])},
             {"findings", std::move(coverage["findings"])},
             {"cached", false}};
    if (window > 0.0) {
        out["note"] = kPreviewReplayNote;
    }
    {
        CoverageCache& cache = coverageCache();
        std::lock_guard lock(cache.mutex);
        if (cache.answers.size() >= CoverageCache::kMax) {
            cache.answers.clear();
        }
        cache.answers[key] = out;
    }
    return ToolResult::ok(std::move(out), fmt::format("{} at {:.3f} s: {} row(s), {} not traced as the raster draws "
                                                      "them{}",
                                                      renderer, t.renderTime, rows, notFull,
                                                      snapshot.empty() ? "; nothing the tracer can see" : ""));
    });
}

// ---- ADR-2163: output.list ---------------------------------------------------------------------------------------

bool isManifestName(const std::string& name) {
    return name == kSequenceManifestName ||
           (name.size() > std::string_view(kFileManifestSuffix).size() && name.ends_with(kFileManifestSuffix));
}

void findManifests(const fs::path& dir, int depth, std::vector<fs::path>& out) {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.starts_with(".")) {
            continue;
        }
        if (entry.is_directory(ec)) {
            if (depth > 0 && name != "assets" && name != kReviewPicturesFolder) { // ADR-3371
                findManifests(entry.path(), depth - 1, out);
            }
        } else if (entry.is_regular_file(ec) && isManifestName(name)) {
            out.push_back(entry.path());
        }
    }
}

// The open scene's document hash, from any thread: the host thread hands the document over (or says it is not known during
// a show) and the serialising to text and the hashing happen here. Null: no scene, or not known now.
json openSceneHash(Host* host, const ai::CancelToken& cancel) {
    if (host == nullptr) {
        return nullptr;
    }
    Host::SceneHashAnswer answer;
    if (!host->queue().run([&] { answer = host->sceneHash(); }, cancel)) {
        return nullptr;
    }
    if (answer.document.is_null()) {
        return answer.hash.empty() ? json(nullptr) : json(answer.hash);
    }
    const std::string hash = documentHash(answer.document);
    answer.document = nullptr;
    (void)host->queue().run([&] { host->rememberSceneHash(answer, hash); }, cancel);
    return hash;
}

ToolResult outputsUnder(const fs::path& under, const fs::path& project, const std::string& onlyJob, bool verify, std::size_t limit,
                        const std::function<json()>& sceneHash);

// ADR-3362: the host thread only says which folder and which scene; the walk and the parsing are the caller's.
ToolResult listOutputs(const json& args, ai::ToolContext& ctx) {
    fs::path under;
    if (args.contains("under")) {
        const auto resolved = ctx.paths().forRead(args.at("under").get<std::string>());
        if (!resolved) {
            return ToolResult::failure(resolved.error());
        }
        under = *resolved;
    } else {
        under = ctx.paths().projectFolder();
        if (under.empty()) {
            return ToolResult::failure(ToolErrorCode::FailedPrecondition, "no project is open and no `under` was given",
                                       "pass under: a folder to search, or open a project", json{{"field", "under"}});
        }
    }
    const fs::path project = ctx.paths().projectFolder();
    const std::string onlyJob = args.value("job", std::string{});
    const bool verify = args.value("verify", false);
    const std::size_t limit = static_cast<std::size_t>(std::max<std::int64_t>(1, args.value("limit", std::int64_t{200})));
    if (ctx.session() == nullptr) {
        app::Engine& engine = ctx.engine();
        return outputsUnder(under, project, onlyJob, verify, limit, [&] {
            return engine.composition() != nullptr ? json(documentHash(engine.composition()->toJson())) : json(nullptr);
        });
    }
    auto rest = [under, project, onlyJob, verify, limit, host = &ctx.session()->host(), cancel = ctx.cancel()] {
        return outputsUnder(under, project, onlyJob, verify, limit, [host, &cancel] { return openSceneHash(host, cancel); });
    };
    return ctx.finishElsewhere(rest) ? ToolResult::ok(json::object(), "") : rest();
}

ToolResult outputsUnder(const fs::path& under, const fs::path& project, const std::string& onlyJob, bool verify, std::size_t limit,
                        const std::function<json()>& sceneHash) {
    std::vector<fs::path> manifests;
    std::error_code ec;
    if (fs::is_regular_file(under, ec) && isManifestName(under.filename().string())) {
        manifests.push_back(under);
    } else if (sharedPlace(under)) { // ADR-3457: what lies beside the project file, and the project's own folders
        findManifests(under, 0, manifests);
        for (const fs::path& place : projectPlaces(under)) {
            if (place.filename() != "assets") {
                findManifests(place, 5, manifests);
            }
        }
    } else {
        findManifests(under, 6, manifests);
    }
    std::optional<json> currentScene; // asked for once, and only when a manifest names the scene it was made from
    std::vector<json> found;
    for (const fs::path& m : manifests) {
        std::ifstream in(m);
        const json doc = json::parse(in, nullptr, false);
        if (!doc.is_object() || doc.value("format", std::string{}) != kRenderManifestFormat) {
            continue;
        }
        if (!onlyJob.empty() && doc.value("id", std::string{}) != onlyJob) {
            continue;
        }
        const json provenance = doc.value("provenance", json::object());
        json files = json::array();
        for (const json& o : doc.value("outputs", json::array())) {
            if (!o.is_object() || !o.contains("path") || !o["path"].is_string()) {
                continue;
            }
            const fs::path file = m.parent_path() / o["path"].get<std::string>();
            json f{{"path", file.lexically_normal().string()},
                   {"bytes", o.value("bytes", json(nullptr))},
                   {"sha256", o.value("sha256", json(nullptr))},
                   {"present", fs::is_regular_file(file, ec)}};
            if (o.contains("frame")) {
                f["frame"] = o["frame"];
            }
            if (!f["present"].get<bool>()) {
                // ADR-3385: an older picture may be kept small, and a clip's marked moments as pictures.
                if (const auto small = assets::smallCopiesOf(project, file); !small.empty()) {
                    f["smallCopies"] = small;
                }
            }
            if (verify) {
                bool matches = false;
                if (f["present"].get<bool>() && o.contains("sha256") && o["sha256"].is_string()) {
                    const auto sha = sha256File(file);
                    matches = sha && *sha == o["sha256"].get<std::string>();
                }
                f["matches"] = matches;
            }
            files.push_back(std::move(f));
        }
        const json documents = provenance.value("documents", json::object());
        const json scene = documents.value("scene", json(nullptr));
        json current = false;
        if (!scene.is_null()) {
            if (!currentScene) {
                currentScene = sceneHash();
            }
            current = currentScene->is_null() ? json(nullptr) : json(scene == *currentScene);
        }
        found.push_back(json{{"manifest", m.string()},
                             {"job", doc.value("id", std::string{})},
                             {"tool", doc.value("tool", std::string{})},
                             {"kind", doc.value("kind", std::string{})},
                             {"state", doc.value("state", std::string{})},
                             {"created", doc.value("created", json(nullptr))},
                             {"finished", doc.value("finished", json(nullptr))},
                             {"provenance", provenance},
                             {"current", std::move(current)},
                             {"files", std::move(files)}});
        putVerdict(found.back(), renderVerdict(doc)); // ADR-3448
        if (const auto steps = doc.find("lightSteps"); steps != doc.end() && steps->is_object()) {
            found.back()["lightSteps"] = *steps; // ADR-3206
        }
        if (const auto repeats = doc.find("lightRepeats"); repeats != doc.end() && repeats->is_object()) {
            found.back()["lightRepeats"] = *repeats;
        }
        if (const auto change = doc.find("pictureChange"); change != doc.end() && change->is_object()) {
            found.back()["pictureChange"] = *change; // ADR-3209
        }
    }
    // Newest first: by when the manifest was written (the job's end; finer than the records' whole seconds), then by
    // path for a stable order.
    const auto written = [](const json& e) {
        std::error_code e2;
        return fs::last_write_time(fs::path(e["manifest"].get<std::string>()), e2);
    };
    std::sort(found.begin(), found.end(), [&](const json& a, const json& b) {
        const auto ta = written(a);
        const auto tb = written(b);
        return ta != tb ? ta > tb : a["manifest"].get<std::string>() < b["manifest"].get<std::string>();
    });
    const bool truncated = found.size() > limit;
    if (truncated) {
        found.resize(limit);
    }
    const std::size_t n = found.size();
    return ToolResult::ok(json{{"outputs", std::move(found)}, {"truncated", truncated}},
                          fmt::format("{} render output(s) under {}", n, under.string()));
}

} // namespace

ToolResult submitRenderJob(const json& args, ai::ToolContext& ctx, const std::string& tool, RenderRequest request,
                           const fs::path& reported, const std::function<Result<void>(const fs::path&)>& amend) {
    if (ctx.session() == nullptr) {
        return noSession(tool);
    }
    return submit(args, ctx, tool, std::move(request), reported, amend);
}

CallResult jobWaitResult(const JobRecord& record, bool timedOut) {
    CallResult out;
    out.success = true;
    out.result = record.toJson();
    out.result["timedOut"] = timedOut;
    out.summary = timedOut ? fmt::format("{} still {} after the wait: {}", record.id, jobStateName(record.state),
                                         record.phase)
                           : fmt::format("{} {}", record.id, jobStateName(record.state));
    if (const std::string line = finishedVerdict(record); !line.empty()) {
        out.summary += "; " + line;
    }
    // ADR-3206: a long film's frame hashes make the answer too large to send; the summary still arrives.
    if (record.result.is_object()) {
        if (const std::string line = lightStepsLine(record.result.value("lightSteps", json(nullptr))); !line.empty()) {
            out.summary += "; " + line;
        }
        if (const std::string line = lightRepeatsLine(record.result.value("lightRepeats", json(nullptr))); !line.empty()) {
            out.summary += "; " + line;
        }
        if (const std::string line = pictureChangeLine(record.result.value("pictureChange", json(nullptr))); !line.empty()) {
            out.summary += "; " + line; // ADR-3209
        }
    }
    out.job = record.id;
    return out;
}

void registerRenderTools(ai::ToolRegistry& registry) {
    add(registry, "render.capture", "Capture a frame",
        "Render one frame of the project as it is in this session -- unsaved edits included; nothing is saved -- to a "
        "PNG (or EXR, by the path's extension), through the same offline render path a sequence uses, so the frame "
        "hash equals that frame's hash in a render.start sequence. Give `frame` (at `fps`) or `time` (seconds); "
        "neither is time 0. `history: play` (the default) first renders and discards every frame from 0, so the frame "
        "has the history a play-through had (cost grows with the time); `seek` jumps there, which is fast but may "
        "differ slightly on stateful content (envelopes, simulations). More than 10 minutes in, a still that is not "
        "asked for with `history: play` is drawn from the last 60 seconds only, and the result's warnings say so: its "
        "particles are not the exact ones; render.start is exact at any time. Returns a job id at once: job.wait for the "
        "result (frame hash, file sha256, timing). The size, rate and tier default to the project's render settings. "
        "`renderer: \"hybrid\"` traces the opaque surfaces on the CPU (render.renderers, render.coverage). `camera` "
        "looks through a fixed pose or an authored camera for this frame only; the project is not changed. "
        AVGEN_FINAL_RENDER_TEXT "To render a picture or a moment of a clip again in full, as the scene is now, pass `sameAs`. Finished "
        "stills of one shot need not each play the frames before them: render the shot once with render.start "
        "(`history: seek`) and take the moments from that clip.",
        schema::object({{"frame", schema::integer("The frame index at `fps` (frame / fps seconds)", 0.0)},
                        {"time", schema::number("Seconds; used when `frame` is not given", 0.0)},
                        {"fps", schema::number("Frames per second (default: the project's render fps)", 0.001)},
                        {"width", schema::integer("Pixels (default: the project's render width; give a width alone and the height follows the project's aspect)", 1.0, 16384.0)},
                        {"height", schema::integer("Pixels (default: the project's render height; a height alone sets the width the same way)", 1.0, 16384.0)},
                        {"sameAs", schema::string("A render of this project (its picture, clip or folder of frames): the same moment, "
                                                  "camera and renderer, at the project's own size and quality with the frames "
                                                  "before it played. Give `time` too for a moment of a clip, in the song's seconds; "
                                                  "`path` is where the new picture goes")},
                        {"path", schema::string("The image to write, .png or .exr; relative to the project folder; "
                                                "inside a write root")},
                        {"tier", schema::string("Quality tier (default: the project's, normally offline)",
                                                {"preview", "realtime", "high", "offline"})},
                        {"history", schema::string("play (default up to 10 minutes in): render from 0 and keep the last frame; "
                                                   "seek: jump to the frame",
                                                   {"play", "seek"})},
                        {"camera", cameraInputSchema()},
                        {"view", viewInputSchema()},
                        {"renderer", rendererArgSchema()},
                        {"pathtrace", pathtraceArgSchema()},
                        {"preRoll", schema::boolean("history: seek -- play the frames before it that its particles and "
                                                    "frame history need (default true). false is quicker, for your own look: "
                                                    "where the scene has any, the result is a Preview and names them")}},
                       {"path"}),
        renderAnnotations(), submittedSchema(),
        [](const json& given, ai::ToolContext& ctx) -> ToolResult {
            if (ctx.session() == nullptr) {
                return noSession("render.capture");
            }
            json args = given;
            if (auto refused = likeRender(args, ctx, true)) {
                return std::move(*refused);
            }
            const std::string target = args.at("path").get<std::string>();
            auto path = ctx.paths().forWrite(target);
            if (!path) {
                return ToolResult::failure(path.error());
            }
            if (auto refused = reviewerPictureRefusal(ctx, *path)) { // ADR-3371
                return ToolResult::failure(std::move(*refused));
            }
            const std::string ext = lowerExtension(*path);
            if (ext != ".png" && ext != ".exr") {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           fmt::format("'{}' is not a .png or .exr path", target),
                                           "name the image file, e.g. renders/a.png", json{{"field", "path"}});
            }
            const auto history = historyArg(args);
            if (!history) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "history is play or seek");
            }
            RenderRequest request;
            request.capture = true;
            request.file = *path;
            request.format = ext == ".exr" ? RenderFormat::Exr : RenderFormat::Png;
            request.history = *history;
            const double fps = args.value("fps", ctx.engine().renderSettings().fps);
            if (!(fps > 0.0)) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "fps must be positive");
            }
            const double t = args.contains("frame") ? static_cast<double>(args.at("frame").get<std::int64_t>()) / fps
                                                    : args.value("time", 0.0);
            request.startSeconds = t;
            request.endSeconds = t + 1.0 / fps; // one frame: [t, t + 1/fps)
            // ADR-3352: hours into a live project neither every frame from 0 nor an exact seek is a still's price.
            if (t > kExactStillSeconds && !args.contains("history")) {
                request.history = RenderHistory::Seek;
            }
            if (request.history == RenderHistory::Seek) {
                request.replayWindowSeconds = previewReplayWindow(t, kExactStillSeconds);
            }
            return submit(args, ctx, "render.capture", std::move(request), *path);
        });

    add(registry, "rehearsal.run", "Rehearse a live scene",
        "Play made-up notes into a private copy of the project as it is now and say what each one did, through the same "
        "code live playing uses (velocity, mappings, route smoothing). Run it on a live scene before calling it done: a "
        "scene whose knobs look right at full strength can show nothing when played. `sweep: true` presses every mapped "
        "key once (velocity 64, 150 ms) and names dead keys, weak keys (under 40% of full), neighbors that move the "
        "same targets, and second keys that nothing answers while another is held. Keys and knobs are followed through "
        "calculated signals, macros, gates and route depths; one that works that way and showed nothing this time is in "
        "`notJudged`, not among the dead: play it at another moment before you change anything. Or give `notes` (and `knobs`) to "
        "play a phrase; where the project's colors follow the chord, `harmony` lists each chord it heard and the colors it gave. The answer also lists targets nothing moved, and draws the strongest moment with the notes and "
        "without them, saying what share of the picture differs. The keys play over sound (made up, or a file of the "
        "project's), and are judged by what they add to it; routes from sound and the beat are not judged themselves, "
        "and it cannot say how real playing feels. `phrase: \"ordinary\"` plays the whole project as a person would "
        "and names keys that answer only when hit hard or held. `motion` names values that stop dead at speed and says whether "
        "anything still moves afterwards. It also draws: `bright` (the share near white at the loudest moment and with "
        "every key held, each against no keys), `flashing` (brightness jumps at 30 fps over 4 s round the loudest moment), "
        "`hidden` (keys that move something the picture hardly shows; `notJudged` names the rest), and `clip.contactSheet`, "
        "one image of those 4 s to look at. `loudest.values` are what the keys had set then: set them and use "
        "performance.profile_scene to see what that moment costs. The open project, its history and every device are left "
        "alone. It takes about a minute at most: on a heavy project some keys or pictures are left out and named "
        "(`partial`, `notDrawn`), so read those before saying it was rehearsed. It needs a few GB of free memory, one runs at a time, and a show stops it. Returns a job id at once: "
        "job.wait for the result's `rehearsal`.",
        schema::object({{"sweep", schema::boolean("Press every mapped key, one at a time (ignores `notes`)")},
                        {"velocity", schema::integer("The sweep's velocity (default 64)", 1.0, 127.0)},
                        {"length", schema::number("The sweep's note length in seconds (default 0.15)", 0.01, 0.8)},
                        {"notes", schema::array(schema::object({{"note", schema::integer("The MIDI note", 0.0, 127.0)},
                                                                {"velocity", schema::integer("Default 64", 1.0, 127.0)},
                                                                {"at", schema::number("Seconds from the start (default: a second after the last)", 0.0)},
                                                                {"length", schema::number("Seconds held (default 0.15)", 0.01)}},
                                                               {"note"}),
                                                "The phrase to play")},
                        {"knobs", schema::array(schema::object({{"number", schema::integer("The controller", 0.0, 127.0)},
                                                                {"value", schema::integer("Its value", 0.0, 127.0)},
                                                                {"at", schema::number("Seconds from the start", 0.0)}},
                                                               {"number", "value"}),
                                                "Knobs to turn")},
                        {"phrase", schema::string("Built-in playing from the project's own mappings, instead of "
                                                  "`notes`: every key soft, hard and held, rolled chords, the sustain "
                                                  "pedal, every knob and wheel moved up and down",
                                                  {"ordinary"})},
                        {"sound", anything("What plays under the keys: \"synthetic\" (default: a made-up loop of "
                                               "kick, bass, hats, a chord and a rising tone) or {\"file\": path} for a "
                                               "sound file in the project's folder. Never a device or a recorded take")},
                        {"maxSeconds", schema::number("About how long it may take (default 60). What there was no time "
                                                      "for is named in `partial` and `notDrawn`",
                                                      10.0, 600.0)},
                        {"details", schema::boolean("Every route's peak and every note, not only the summary")},
                        {"capture", schema::boolean("Draw the pair of pictures (default true)")},
                        {"width", schema::integer("The pictures' width (default 960)", 64.0, 3840.0)},
                        {"path", schema::string("The picture with the notes, .png (default rehearsals/strongest.png); "
                                                "the one without goes beside it")}},
                       {}),
        renderAnnotations(), submittedSchema(),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            if (ctx.session() == nullptr) {
                return noSession("rehearsal.run");
            }
            // One at a time: a rehearsal is a second copy of the project. The token lives as long as its job does.
            static std::mutex mutex;
            static std::weak_ptr<std::atomic<bool>> running;
            const std::lock_guard lock(mutex);
            if (running.lock() != nullptr) { // a stopped one still holds its copy until its load is over
                return ToolResult::failure(ToolErrorCode::Busy, "a rehearsal is already running",
                                           "job.wait for it, or job.cancel it", json{{"field", "job"}});
            }
            const std::string given = args.value("path", std::string("rehearsals/strongest.png"));
            auto path = ctx.paths().forWrite(given);
            if (!path) {
                return ToolResult::failure(path.error());
            }
            if (lowerExtension(*path) != ".png") {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a .png path", given),
                                           "name the image file, e.g. rehearsals/a.png", json{{"field", "path"}});
            }
            json play = args;
            if (args.contains("sound") && args.at("sound").is_object()) {
                const json& sound = args.at("sound");
                const std::string name = sound.value("file", std::string{});
                const auto refuse = [&](const char* why) {
                    return ToolResult::failure(ToolErrorCode::PermissionDenied, fmt::format("'{}' {}", name, why),
                                               "name a sound file in the project's folder, or use \"synthetic\"",
                                               json{{"field", "sound"}});
                };
                const std::string folder = ctx.paths().projectFolder().string();
                auto file = ctx.paths().forRead(name);
                if (!file) {
                    return ToolResult::failure(file.error());
                }
                std::error_code ec;
                const fs::path real = fs::weakly_canonical(*file, ec);
                const fs::path within = folder.empty() ? fs::path{}
                                                       : real.lexically_relative(fs::weakly_canonical(folder, ec));
                if (name.empty() || within.empty() || *within.begin() == "..") {
                    return refuse("is not in the project's folder");
                }
                if (take::isTakeAudio(real) || take::isTakeAudio(*file)) {
                    return refuse("is a take's recording, which may hold a voice and is not read");
                }
                play["sound"] = json{{"file", real.string()}};
            }
            if (args.value("sweep", false)) {
                play["sweep"] = json{{"velocity", args.value("velocity", 64)}, {"length", args.value("length", 0.15)}};
            } else if (args.value("phrase", std::string{}) != "ordinary" && args.value("notes", json::array()).empty() &&
                       args.value("knobs", json::array()).empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "there is nothing to play",
                                           "give `notes` or `knobs`, `phrase: \"ordinary\"`, or `sweep: true`", json{{"field", "notes"}});
            }
            RenderRequest request;
            request.capture = true;
            request.file = *path;
            request.format = RenderFormat::Png;
            request.endSeconds = 1.0 / 60.0; // the job picks its own moment
            request.rehearsal = std::make_shared<const json>(std::move(play));
            request.stop = std::make_shared<std::atomic<bool>>(false);
            request.note = std::make_shared<JobNote>();
            running = request.stop;
            json size = args;
            size["fps"] = 60.0;
            if (!size.contains("width")) {
                size["width"] = 960;
            }
            size.erase("height");
            return submit(size, ctx, "rehearsal.run", std::move(request), *path);
        });

    add(registry, "render.start", "Render a sequence",
        "Render a range of the project as it is in this session (unsaved edits included; nothing is saved) to a PNG "
        "or EXR sequence in a folder (frame_000000.png, numbered from the range's first frame) or to a video file. "
        "`range` is \"start:end\" in seconds, end exclusive, as --range is. Every frame is hashed in order as it is "
        "read back, before any encoder, so a video and a PNG sequence of one range report the same frame hashes. "
        "`history` as render.capture: play (the default) renders and discards the frames before a range that does "
        "not start at 0. Returns a job id at once; job.wait for the result, job.cancel to stop (the frames written so "
        "far are kept and listed). The result's `lightSteps` measures flicker: a cut counts as a large step, so check its "
        "times against your own cuts. `lightRepeats` says how much of the picture brightens and dims several times a second, "
        "and where that reads as flashing (it is in the warnings then). `pictureChange` says how much of the picture one frame changes at once, and ranks "
        "the passages of this render, and only of this render, by how much moves in them. `renderer: \"hybrid\"` traces the opaque surfaces of every frame on the CPU "
        "(render.renderers, render.coverage). For a video of the camera moving -- circling something, a fly-by -- pass "
        "`camera: {move: {...}}`: the move belongs to this render alone and the project is left exactly as it is "
        "(nothing changes, nothing becomes unsaved), so do not set camera parameters for a one-off clip. "
        AVGEN_FINAL_RENDER_TEXT "To render a clip again in full, as the scene is now, pass `sameAs`.",
        schema::object({{"range", schema::string("\"start:end\" in seconds, end exclusive, e.g. \"0:4\"; with `take` it may "
                                                 "be left out, for the whole performance")},
                        {"take", schema::string("The name of a recorded take of this project, to render the "
                                                "performance with its sound; times count from where it begins")},
                        {"offsetMs", schema::number("With take: move its sound this much earlier, for an instrument "
                                                    "whose sound arrived after its notes")},
                        {"fps", schema::number("Frames per second (default: the project's render fps)", 0.001)},
                        {"width", schema::integer("Pixels (default: the project's render width; give a width alone and the height follows the project's aspect)", 1.0, 16384.0)},
                        {"height", schema::integer("Pixels (default: the project's render height; a height alone sets the width the same way)", 1.0, 16384.0)},
                        {"output", schema::string("png or exr (a folder of frames) or video (a file)",
                                                  {"png", "exr", "video"})},
                        {"deliverFrames", schema::boolean("The person asked for the frames themselves: Studio's agents may then "
                                                          "render more than 120, and the clean-up leaves them alone. For a "
                                                          "check of motion render a video and use footage.look")},
                        {"sameAs", schema::string("A render of this project: the same range, camera and renderer, at the project's own "
                                                  "size and quality with the frames before it played. `output` and `path` say what to "
                                                  "write")},
                        {"path", schema::string("The folder (png, exr) or movie file (video, .mp4 or .mov); relative "
                                                "to the project folder; inside a write root")},
                        {"tier", schema::string("Quality tier (default: the project's, normally offline)",
                                                {"preview", "realtime", "high", "offline"})},
                        {"history", schema::string("play (default) or seek, for a range that starts after 0",
                                                   {"play", "seek"})},
                        {"camera", cameraInputSchema()},
                        {"view", viewInputSchema()},
                        {"renderer", rendererArgSchema()},
                        {"pathtrace", pathtraceArgSchema()},
                        {"preRoll", schema::boolean("history: seek -- play the frames before the range that its "
                                                    "particles and frame history need (default true). false is quicker, for your own "
                                                    "look: where the scene has any, the result is a Preview and names them")}},
                       {"output", "path"}),
        renderAnnotations(), submittedSchema(),
        [](const json& asked, ai::ToolContext& ctx) -> ToolResult {
            if (ctx.session() == nullptr) {
                return noSession("render.start");
            }
            json args = asked;
            if (auto refused = likeRender(args, ctx, false)) {
                return std::move(*refused);
            }
            const std::string given = args.at("path").get<std::string>();
            auto path = ctx.paths().forWrite(given);
            if (!path) {
                return ToolResult::failure(path.error());
            }
            std::filesystem::path takeDir;
            std::optional<std::pair<double, double>> range;
            if (args.contains("take")) { // ADR-3340: the job reads the take's sound; the caller never does
                const std::string name = args.at("take").get<std::string>();
                const fs::path project = ctx.engine().projectPath();
                if (project.empty() || !take::validTakeName(name)) {
                    return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("no take called '{}'", name));
                }
                takeDir = project.parent_path() / "takes" / name;
                const auto taken = take::loadTake(takeDir);
                if (!taken) {
                    return ToolResult::failure(ToolErrorCode::NotFound,
                                               fmt::format("take '{}': {}", name, taken.error().message));
                }
                const double seconds =
                    taken->header.seconds() - taken->header.setup.value("startAt", 0.0);
                range = std::pair{0.0, seconds};
            }
            if (args.contains("range")) {
                const auto wanted = parseRange(args.at("range").get<std::string>());
                range = wanted && (!range || wanted->first < range->second)
                            ? std::optional(std::pair{wanted->first,
                                                      range ? std::min(wanted->second, range->second) : wanted->second})
                            : std::nullopt;
            }
            if (!range || range->first < 0.0 || range->second <= range->first) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           fmt::format("range '{}' is not \"start:end\" with 0 <= start < end",
                                                       args.value("range", std::string{})),
                                           "e.g. \"0:4\" for the first four seconds", json{{"field", "range"}});
            }
            const auto history = historyArg(args);
            if (!history) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "history is play or seek");
            }
            const std::string output = args.at("output").get<std::string>();
            RenderRequest request;
            request.history = *history;
            request.startSeconds = range->first;
            request.endSeconds = range->second;
            request.takeDir = takeDir;
            request.takeOffsetMs = args.value("offsetMs", 0.0);
            if (!takeDir.empty()) {
                request.history = RenderHistory::Play;
            }
            if (output == "video") {
                const std::string ext = lowerExtension(*path);
                if (ext != ".mp4" && ext != ".mov") {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               fmt::format("'{}' is not a .mp4 or .mov path", given),
                                               "name the movie file, e.g. renders/seq.mp4", json{{"field", "path"}});
                }
                request.format = RenderFormat::Video;
                request.file = *path;
                request.outputDir = path->parent_path();
            } else {
                std::error_code ec;
                if (fs::exists(*path, ec) && !fs::is_directory(*path, ec)) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               fmt::format("'{}' is a file; a {} sequence goes in a folder", given, output),
                                               "name a folder, e.g. renders/seq/", json{{"field", "path"}});
                }
                request.format = output == "exr" ? RenderFormat::Exr : RenderFormat::Png;
                request.outputDir = *path;
            }
            return submit(args, ctx, "render.start", std::move(request), *path);
        });

    add(registry, "job.status", "Job status",
        "One job's record: its state (queued, preparing, running, succeeded, failed, cancelled), what it is doing now, "
        "its progress, the files written so far and, once it has ended, its result -- per-frame hashes, the sequence "
        "hash, each file's sha256, timing (cold or warm device, pipelines created), whether it waited for the "
        "machine's GPU lock and for how long, and the warnings it logged.",
        schema::object({{"id", schema::string("The job id a render tool returned")}}, {"id"}), jobAnnotations(true),
        jobRecordSchema(false),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            Session* session = ctx.session();
            if (session == nullptr) {
                return noSession("job.status");
            }
            const std::string id = args.at("id").get<std::string>();
            const auto r = session->jobs().get(id);
            return r ? recordResult(*r) : unknownJob(id);
        });

    add(registry, "job.wait", "Wait for a job",
        "Block until the job ends or `timeoutMs` passes (default 30000), then return its record, with `timedOut` "
        "true when it is still running. Time the job spends waiting for another process's machine GPU lock (phase "
        "\"waiting for the GPU lock\", `waitingForLock` true) does not count against `timeoutMs`: that wait has its own "
        "limit, AVGEN_GPU_LOCK_TIMEOUT, after which the job fails BUSY. It blocks only this caller: the session keeps "
        "answering other clients' calls and the job keeps rendering. A failed or canceled job is a successful wait "
        "whose record says so.",
        schema::object({{"id", schema::string("The job id a render tool returned")},
                        {"timeoutMs", schema::integer("How long to wait, milliseconds (default 30000)", 0.0)}},
                       {"id"}),
        jobAnnotations(true), jobRecordSchema(true),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            // Reached only on the host thread (a one-shot client): Session::call serves every other caller on its
            // own thread. Here the waiting thread is the one that runs the jobs, so it drives them while it waits.
            Session* session = ctx.session();
            if (session == nullptr) {
                return noSession("job.wait");
            }
            const std::string id = args.at("id").get<std::string>();
            const auto timeout = std::chrono::milliseconds(std::max<std::int64_t>(0, args.value("timeoutMs", std::int64_t{30'000})));
            // ADR-2180: time spent waiting for another process's GPU lock does not use up the timeout.
            std::chrono::steady_clock::duration remaining = timeout;
            auto last = std::chrono::steady_clock::now();
            while (true) {
                const auto r = session->jobs().get(id);
                if (!r) {
                    return unknownJob(id);
                }
                const auto tick = std::chrono::steady_clock::now();
                if (!r->waitingForLock) {
                    remaining -= tick - last;
                }
                last = tick;
                const bool finished = jobFinished(r->state);
                if (finished || remaining <= std::chrono::steady_clock::duration::zero() || ctx.cancelled()) {
                    CallResult w = jobWaitResult(*r, !finished);
                    return ToolResult::ok(std::move(w.result), w.summary);
                }
                const bool more = session->host().stepJobs();
                const auto now = session->jobs().get(id);
                const bool tracing = now && now->trace.is_object() && now->trace.value("active", false);
                if (!more || tracing || (now && now->phase.rfind("waiting for the GPU lock", 0) == 0)) {
                    (void)session->jobs().wait(id, std::chrono::milliseconds{200}, nullptr, /*exemptLockWait=*/false);
                }
            }
        });

    add(registry, "job.cancel", "Cancel a job",
        "Stop a job: a queued one never starts; a running one stops after the frame it is on, keeping (and listing) "
        "the frames already written -- a hybrid job's trace stops between sample batches and its frame is not "
        "written. Canceling a job that has ended changes nothing and says so.",
        schema::object({{"id", schema::string("The job id a render tool returned")}}, {"id"}), jobAnnotations(false),
        jobRecordSchema(false),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            Session* session = ctx.session();
            if (session == nullptr) {
                return noSession("job.cancel");
            }
            const std::string id = args.at("id").get<std::string>();
            if (!session->jobs().get(id)) {
                return unknownJob(id);
            }
            (void)session->jobs().requestCancel(id);
            return recordResult(*session->jobs().get(id));
        });

    ai::ToolAnnotations outputs = jobAnnotations(true);
    outputs.permissions = {"read"};
    add(registry, "output.list", "List render outputs",
        "Find render results on disk, from this session or any earlier one: every job that wrote anything leaves an "
        "avgen-render manifest beside its output (<folder>/avgen-render.json for a sequence, "
        "<file>.avgen-render.json for a capture or a video) with the job's id, request, provenance, outputs and "
        "hashes. Searches `under` (default: the open project's folder) up to six folders deep, skipping assets/, "
        "dot folders and visual-review/ (a reviewer's own pictures; name that folder in `under` to list them). `current` says whether the output shows the scene as it is now (its provenance's scene hash "
        "equals document.get's). `verify` re-hashes each file (`matches`); without it only the manifests are read. Studio's clean-up "
        "removes older results: a file that is gone (`present` false) may have `smallCopies`, small JPEGs kept in its place.",
        schema::object({{"under", schema::string("A folder (or one manifest) to search; default the project folder")},
                        {"job", schema::string("Only this job id")},
                        {"verify", schema::boolean("Re-hash every file against its manifest (reads every output)")},
                        {"limit", schema::integer("Maximum results (default 200)", 1, 10000)}}),
        outputs,
        schema::object(
            {{"outputs", schema::array(schema::object({{"manifest", schema::string("The manifest, absolute")},
                                                       {"job", schema::string("The job's id")},
                                                       {"tool", schema::string("render.capture or render.start")},
                                                       {"kind", schema::string("capture or sequence")},
                                                       {"state", schema::string("How the job ended")},
                                                       {"created", anything("UTC, ISO 8601")},
                                                       {"finished", anything("UTC, ISO 8601")},
                                                       {"provenance", anything("As the job record's")},
                                                       {"current", anything("true or false: made from the scene as it is now. null: not known "
                                                                             "(no scene is open, or it was edited during the show that is running)")},
                                                       {"final", anything("true: Final, it shows its scene as a full render does. false: "
                                                                           "a Preview. null: an older record does not say")},
                                                       {"previewReasons", schema::array(json{{"type", "string"}},
                                                                                        "Why it is a Preview; empty otherwise")},
                                                       {"files", schema::array(anything("{path, frame?, bytes, sha256, "
                                                                                        "present, matches?, smallCopies?}"),
                                                                               "Its files")},
                                                       {"lightSteps", anything("As the job's result; absent when it has none")},
                                                       {"lightRepeats", anything("As the job's result; absent when it has none")},
                                                       {"pictureChange", anything("As the job's result; absent when it has none")}},
                                                      {"manifest", "job", "state", "current", "files"}, true),
                                       "Newest first")},
             {"truncated", schema::boolean("More were found than `limit`")}},
            {"outputs", "truncated"}),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult { return listOutputs(args, ctx); });

    add(registry, "job.list", "List jobs",
        "This session's jobs, newest first: by default each as a short line (id, tool, kind, state, phase, progress, "
        "times, how many files it wrote, and its error's message); `detail: true` gives each as job.status reports it, its "
        "first 20 files with `outputCount` (job.status gives them all). "
        "A page holds at most `limit` jobs and what fits one reply: when `nextOffset` is a number, pass it as `offset` "
        "for the next page. job.status gives one job whole.",
        schema::object({{"limit", schema::integer("Most jobs in the page (default 20)", 1, 500)},
                        {"offset", schema::integer("Skip this many of the newest (a previous page's nextOffset)", 0)},
                        {"detail", schema::boolean("Each job as job.status reports it (default false)")},
                        {"state", schema::string("Only jobs in this state",
                                                 {"queued", "preparing", "running", "succeeded", "failed", "cancelled"})}}),
        jobAnnotations(true),
        schema::object({{"jobs", schema::array(schema::object({{"id", schema::string("The job's id")},
                                                               {"tool", schema::string("The tool that started it")},
                                                               {"kind", schema::string("capture, sequence, inspect, preview "
                                                                                       "or validate")},
                                                               {"state", schema::string("Where it is in its life")},
                                                               {"created", schema::string("UTC, ISO 8601")}},
                                                              {"id", "tool", "kind", "state"}, true),
                                               "Newest first: short lines, or job.status records with `detail`")},
                        {"total", schema::integer("The session's jobs (in `state`, when given)")},
                        {"notFinished", schema::integer("Of those, queued, preparing or running")},
                        {"offset", schema::integer("Where this page starts")},
                        {"nextOffset", anything("Pass as `offset` for the next page; null when this is the last")}},
                       {"jobs", "total", "notFinished", "offset"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            Session* session = ctx.session();
            if (session == nullptr) {
                return noSession("job.list");
            }
            const bool detail = args.value("detail", false);
            const std::string state = args.value("state", std::string{});
            const auto limit = static_cast<std::size_t>(std::clamp(args.value("limit", 20.0), 1.0, 500.0));
            const std::size_t offset = args.value("offset", 0.0) > 0.0 ? static_cast<std::size_t>(args.value("offset", 0.0)) : 0;
            std::vector<JobRecord> records = session->jobs().list();
            std::reverse(records.begin(), records.end()); // newest first
            std::erase_if(records, [&](const JobRecord& r) { return !state.empty() && jobStateName(r.state) != state; });
            std::size_t running = 0;
            for (const JobRecord& r : records) {
                running += jobFinished(r.state) ? 0 : 1;
            }
            json jobs = json::array();
            std::size_t used = 0;
            std::size_t i = offset;
            for (; i < records.size() && jobs.size() < limit; ++i) {
                json j = records[i].toJson();
                if (detail) {
                    // A sequence writes a file a frame: its first 20 here, all of them in job.status.
                    const std::size_t count = j.at("outputs").is_array() ? j.at("outputs").size() : 0;
                    j["outputCount"] = count;
                    const auto cut = [](json& holder) {
                        if (const auto it = holder.find("outputs"); it != holder.end() && it->is_array() && it->size() > 20) {
                            it->erase(it->begin() + 20, it->end());
                        }
                    };
                    cut(j);
                    if (const auto result = j.find("result"); result != j.end() && result->is_object()) {
                        cut(*result);
                    }
                } else {
                    j = json{{"id", j.at("id")},
                             {"tool", j.at("tool")},
                             {"kind", j.at("kind")},
                             {"state", j.at("state")},
                             {"phase", j.at("phase")},
                             {"progress", j.at("progress")},
                             {"created", j.at("created")},
                             {"finished", j.at("finished")},
                             {"outputCount", j.at("outputs").is_array() ? j.at("outputs").size() : 0},
                             {"error", j.at("error").is_object() ? j.at("error").value("message", json(nullptr)) : json(nullptr)}};
                }
                const std::size_t size = j.dump().size() + 1;
                if (!jobs.empty() && used + size > 16'000) {
                    break; // the rest on the next page: an answer over Claude Code's limit is never handed over
                }
                used += size;
                jobs.push_back(std::move(j));
            }
            const std::size_t sent = jobs.size();
            const json next = i < records.size() ? json(i) : json(nullptr);
            return ToolResult::ok(json{{"jobs", std::move(jobs)},
                                       {"total", records.size()},
                                       {"notFinished", running},
                                       {"offset", offset},
                                       {"nextOffset", next}},
                                  next.is_null() ? fmt::format("{} job(s), {} not finished", records.size(), running)
                                                 : fmt::format("{} of {} job(s) from {}, {} not finished; more from offset {}",
                                                               sent, records.size(), offset, running, next.get<std::size_t>()));
        });

    // ---- ADR-2341: the renderers ---------------------------------------------------------------------------------
    ai::ToolAnnotations renderersRead = jobAnnotations(true);
    renderersRead.mutatesSession = false;
    add(registry, "render.renderers", "List renderers and their settings",
        "The renderers this build has and what each takes: raster (the default, no settings of its own), pathtrace "
        "(the CPU path tracer; listed, rendered by avgen --pathtrace, not a job renderer here) and hybrid "
        "(traced-opaque: the path tracer draws the opaque surfaces and the raster everything else). For each, its "
        "settings as a JSON Schema with ranges (samples 1-65536, bounces 0-64, seed, threads, denoise), this "
        "project's defaults (its \"pathtrace\" block), whether this build can denoise, and for hybrid which layers "
        "each half draws. render.start and render.capture take these as `pathtrace` with `renderer: \"hybrid\"`.",
        schema::object({}), renderersRead,
        schema::object({{"renderers", schema::array(anything("{id, jobs, settings (JSON Schema or null), defaults, "
                                                             "denoise?, layers?, argument?, note}"),
                                                    "raster, pathtrace, hybrid")}},
                       {"renderers"}, true),
        [](const json& /*args*/, ai::ToolContext& ctx) -> ToolResult {
            json list = rendererSettings(ctx.engine().pathTraceSettings());
            const std::size_t n = list.size();
            return ToolResult::ok(json{{"renderers", std::move(list)}}, fmt::format("{} renderer(s)", n));
        });

    ai::ToolAnnotations coverageRead = jobAnnotations(true);
    coverageRead.mutatesSession = false;
    coverageRead.expensive = true; // it loads the project into a private engine, as probe.frame with a time does
    coverageRead.requirements = {"composition"};
    // A job-class read, as document.validate: the live policy refuses it during a show (and its handler refuses it for
    // Studio's own sessions too).
    coverageRead.executionClass = ai::ExecutionClass::Job;
    coverageRead = ai::withLive(coverageRead, ai::LiveShow::Never, ai::kLiveWhyJob);
    add(registry, "render.coverage", "What a trace would drop",
        "Before a hybrid (or path-traced) render: what the path tracer does with each feature of THIS project's frame "
        "at `time` (or `frame` at `fps`). Each row is a feature the frame contains, with its support -- full (traced as "
        "the raster draws it), degraded (a documented approximation), unsupported (not drawn, and why), composited "
        "(hybrid: not traced, the raster draws it around the traced frame) -- and, for the ones that are not full, a "
        "finding code (trace.degraded, trace.unsupported, trace.composited; trace.caveat for the tracer's own "
        "caveats, true of every trace), as docs/api/errors.md lists them. A hybrid job's result carries the same "
        "rows for its first frame (result.trace.coverage). CPU only: a private engine evaluates the frame; nothing "
        "renders and the GPU lock is not taken. Refused BUSY (with retryAfterMs when known) while a show runs. The "
        "answer is kept per project and scene revision, renderer, fps and time: asking again for an unchanged "
        "project is a lookup (`cached`).",
        schema::object({{"time", schema::number("Seconds (default 0)", 0.0)},
                        {"frame", schema::integer("The frame index at `fps`; used instead of time", 0.0)},
                        {"fps", schema::number("Frames per second for `frame` (default: the project's render fps)",
                                               0.001)},
                        {"renderer", schema::string("hybrid (default; blended surfaces, water, grid and refraction "
                                                    "are composited) or pathtrace (the tracer alone)",
                                                    {"hybrid", "pathtrace"})}}),
        coverageRead,
        schema::object(
            {{"renderer", schema::string("hybrid or pathtrace", {"hybrid", "pathtrace"})},
             {"time", schema::number("The frame's time, seconds")},
             {"empty", schema::boolean("The frame has no geometry the tracer can see (a job would fail there)")},
             {"rows", schema::array(anything("{feature, support: full | degraded | unsupported | composited, detail, "
                                             "count, code (null when full)}"),
                                    "Every feature the frame contains, as the tracer disposes of it")},
             {"caveats", schema::array(schema::string("A property of the tracer, true of every trace"),
                                       "The tracer's caveats")},
             {"findings", schema::array(anything("{severity, code, feature, message, count}"),
                                        "The rows that are not full, and the caveats, under their finding codes")},
             {"note", schema::string("Said when the frame is more than 10 minutes in and was worked out from the last 60 seconds")},
             {"cached", schema::boolean("The answer was kept from an earlier call for the same revisions and time")}},
            {"renderer", "time", "empty", "rows", "caveats", "findings", "cached"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult { return coverageAt(args, ctx); });
}

} // namespace avgen::api
