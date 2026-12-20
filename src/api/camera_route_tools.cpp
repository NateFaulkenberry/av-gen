// camera.check_route and camera.set_path: building a long camera move and knowing it is clear.
//
// The camera's move is the keys on `camera/position` and `camera/target`, however they got there (a baked shot, keys
// by hand, camera.set_path). `camera.set_path` writes those keys from a list of points; `camera.check_route` reads
// them back at any instants and tests the eye against the scene's boxes and ground, so a route can be built, checked
// and mended with no render in between.

#include "api/camera_route_tools.hpp"

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "params/timeline.hpp"
#include "scene/camera_path.hpp"
#include "scene/camera_route.hpp"
#include "scene/camera_route_scene.hpp"
#include "scene/composition.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;
namespace path = scene::camerapath;
namespace route = scene::route;

namespace {

constexpr const char* kPosition = "camera/position";
constexpr const char* kTarget = "camera/target";
constexpr float kCameraModeFree = 1.0f;

void add(ai::ToolRegistry& r, std::string name, std::string title, std::string description, json input,
         ai::ToolAnnotations annotations, json output, ai::ToolFn fn) {
    ai::Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = std::move(annotations);
    tool.definition.since = kApiLevel;
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

json anything(std::string description) { return json{{"description", std::move(description)}}; }

ai::ToolResult invalid(std::string message, std::string recovery, std::string field = {}) {
    return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments, std::move(message), std::move(recovery),
                                   field.empty() ? json::object() : json{{"field", std::move(field)}});
}

json vec(const glm::vec3& v) {
    const auto r = [](float x) { return std::round(x * 100.0f) / 100.0f; };
    return json::array({r(v.x), r(v.y), r(v.z)});
}

std::optional<glm::vec3> readVec(const json& j) {
    if (!j.is_array() || j.size() != 3) {
        return std::nullopt;
    }
    for (const json& c : j) {
        if (!c.is_number()) {
            return std::nullopt;
        }
    }
    return glm::vec3(j[0].get<float>(), j[1].get<float>(), j[2].get<float>());
}

// A camera parameter at `seconds`, as the timeline plays it: the base value with each enabled track applied in order.
// Modulation routes and a follow rig are not part of this: it is the keyed move.
glm::vec3 evaluateAt(const app::Engine& engine, const params::IParameter& param, const std::string& path, double seconds,
                     double beats) {
    float value[3] = {param.baseComponent(0), param.baseComponent(1), param.baseComponent(2)};
    const params::Timeline& timeline = engine.timeline();
    if (!timeline.enabled) {
        return {value[0], value[1], value[2]};
    }
    const params::TimelineClock clock{seconds, beats};
    for (const params::Track& track : timeline.tracks()) {
        if (!track.enabled || track.target != path) {
            continue;
        }
        const params::KeyValue v = track.evaluate(clock.at(track.timeBase));
        if (track.component >= 0) {
            if (track.component < 3) {
                value[track.component] = params::applyTrackMode(track.mode, value[track.component], v[0]);
            }
            continue;
        }
        for (int c = 0; c < 3; ++c) {
            value[c] = params::applyTrackMode(track.mode, value[c], v[static_cast<std::size_t>(c)]);
        }
    }
    return {value[0], value[1], value[2]};
}

bool cameraTrackExists(const app::Engine& engine) {
    for (const params::Track& t : engine.timeline().tracks()) {
        if (t.enabled && t.target == kPosition) {
            return true;
        }
    }
    return false;
}

std::string whatName(const route::ObstacleSet& set, route::ProblemKind kind, std::uint32_t group) {
    return kind == route::ProblemKind::Ground ? std::string("ground") : set.groups[group];
}

ai::ToolAnnotations readAnn() {
    ai::ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.deterministic = true;
    a.requiresMainThread = true;
    return ai::withLive(a, ai::LiveShow::Paused, "it walks every instance of the scene, which stalls the live frame");
}

ai::ToolAnnotations editAnn() {
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.undoable = true;
    a.requiresMainThread = true;
    a.executionClass = ai::ExecutionClass::Rebind;
    return ai::withLive(a, ai::LiveShow::Never, "it changes the camera the audience is watching");
}

} // namespace

void registerCameraRouteTools(ai::ToolRegistry& registry) {
    add(registry, "camera.check_route", "Check the camera's route is clear",
        "Fly the camera along its keyed move (the keys on camera/position, however they were made) between `from` and "
        "`to` and report where it comes within `radius` metres of a model, a scatter instance or the ground. "
        "Problems come as times: one per thing touched, in time order, with what it is, the closest the eye got (negative "
        "is inside) and where. `minClearance` is the least room the whole route had, so a route with no problems still "
        "says how tight it was. Models and scatter instances are tested as oriented boxes, so a tree's crown counts as "
        "much as its trunk: name foliage-only layers in `ignore` to fly through them. The same scene and route always "
        "give the same answer. Mend a problem by moving a camera.set_path point or raising `radius` and checking again.",
        schema::object(
            {{"from", schema::number("Start second (default 0)", 0)},
             {"to", schema::number("End second (default: the end of the camera's keys)", 0)},
             {"radius", schema::number("Clearance wanted around the eye, metres (default 0.3)", 0, 50)},
             {"ignore", schema::array(schema::string("A node or scatter layer name from scene.get_summary"),
                                      "Names whose boxes are not tested (foliage, mist cards)")},
             {"maxProblems", schema::integer("The most problems to list (default 10)", 1, 50)}}),
        readAnn(),
        schema::object(
            {{"from", anything("Seconds checked from")},
             {"to", anything("Seconds checked to")},
             {"clear", schema::boolean("True when nothing came within the radius")},
             {"problemCount", anything("How many things the route touched")},
             {"problems", anything("[{time, until, kind: obstacle|ground, what, instance?, distance, at}] -- the first "
                                   "maxProblems, by time")},
             {"minClearance", anything("{metres, time, kind, what, instance?, at}: the least room, or null when nothing "
                                       "was within 5 m of the whole route")},
             {"tested", anything("{boxes, layers, samples}")},
             {"notes", anything("Things the check did not cover or assumed")}},
            {"from", "to", "clear", "problemCount", "problems", "tested"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            app::Engine& engine = ctx.engine();
            scene::Composition* comp = engine.composition();
            if (comp == nullptr) {
                return ai::ToolResult::failure(ai::ToolErrorCode::Unavailable, "this scene has no composition to check against",
                                               "open a project with a scene first");
            }
            params::IParameter* position = engine.params().find(kPosition);
            if (position == nullptr) {
                return ai::ToolResult::failure(ai::ToolErrorCode::Unavailable, "this scene exposes no camera position",
                                               "parameter.search with 'camera' lists what it does expose");
            }
            engine.settle(); // the scene's flattened instances are what is drawn now
            json notes = json::array();
            const params::IParameter* mode = engine.params().find("camera/mode");
            const bool keyed = cameraTrackExists(engine);
            if (mode != nullptr && mode->baseComponent(0) != kCameraModeFree) {
                notes.push_back("the camera is not in free mode, so the camera/position keys are not what is drawn; "
                                "camera.set_path switches it to free");
            }
            double from = args.value("from", 0.0);
            double to = args.contains("to") ? args.at("to").get<double>() : engine.timeline().durationSeconds();
            if (!(to > from)) {
                return invalid(keyed ? "to must be after from" : "the camera has no keyed move to check",
                               keyed ? "give a range with to > from" : "camera.set_path builds one from points", "to");
            }
            if (!keyed) {
                notes.push_back("no keys on camera/position: the camera stands at its base position for the whole range");
            }
            std::vector<std::string> ignore;
            for (const json& n : args.value("ignore", json::array())) {
                ignore.push_back(n.get<std::string>());
            }
            const route::ObstacleSet set = scene::collectRouteObstacles(*comp, ignore);

            route::RouteOptions opt;
            opt.from = from;
            opt.to = to;
            opt.radius = args.value("radius", 0.3f);
            opt.maxProblems = static_cast<std::size_t>(std::clamp(args.value("maxProblems", 10), 1, 50));
            const double bpm = static_cast<double>(engine.latestFrame().tempoBpm);
            const auto eye = [&](double t) { return evaluateAt(engine, *position, kPosition, t, t * bpm / 60.0); };
            const world::TerrainQuery terrain = comp->terrainQuery();
            route::SurfaceFn surface;
            if (terrain.valid()) {
                surface = [&terrain](float x, float z) { return terrain.surfaceAt(glm::vec2(x, z)); };
            } else {
                notes.push_back("the scene has no terrain, so only models and scatter were tested");
            }
            const route::Report rep = route::checkRoute(set, surface, eye, opt);
            if (rep.tooLong) {
                return invalid("the range is too long to check at once", "check it in pieces with from and to", "to");
            }
            for (const std::string& s : set.skipped) {
                notes.push_back(s);
            }
            json problems = json::array();
            for (const route::Problem& p : rep.problems) {
                json j{{"time", std::round(p.time * 100.0) / 100.0},
                       {"until", std::round(p.until * 100.0) / 100.0},
                       {"kind", p.kind == route::ProblemKind::Ground ? "ground" : "obstacle"},
                       {"what", whatName(set, p.kind, p.group)},
                       {"distance", std::round(p.distance * 100.0f) / 100.0f},
                       {"at", vec(p.at)}};
                if (p.kind == route::ProblemKind::Obstacle) {
                    j["instance"] = p.instance;
                }
                problems.push_back(std::move(j));
            }
            json out;
            out["from"] = from;
            out["to"] = to;
            out["clear"] = rep.problemCount == 0;
            out["problemCount"] = rep.problemCount;
            out["problems"] = std::move(problems);
            if (rep.minimum.found) {
                json m{{"metres", std::round(rep.minimum.metres * 100.0f) / 100.0f},
                       {"time", std::round(rep.minimum.time * 100.0) / 100.0},
                       {"kind", rep.minimum.kind == route::ProblemKind::Ground ? "ground" : "obstacle"},
                       {"what", whatName(set, rep.minimum.kind, rep.minimum.group)},
                       {"at", vec(rep.minimum.at)}};
                if (rep.minimum.kind == route::ProblemKind::Obstacle) {
                    m["instance"] = rep.minimum.instance;
                }
                out["minClearance"] = std::move(m);
            } else {
                out["minClearance"] = nullptr;
            }
            out["tested"] = json{{"boxes", set.items.size()}, {"layers", set.groups.size()}, {"samples", rep.samples}};
            if (!notes.empty()) {
                out["notes"] = std::move(notes);
            }
            return ai::ToolResult::ok(std::move(out),
                                      rep.problemCount == 0 ? fmt::format("route clear ({} to {} s)", from, to)
                                                            : fmt::format("{} problem(s) on the route", rep.problemCount));
        });

    add(registry, "camera.set_path", "Author a camera path from points",
        "Build the camera's move from control points and write it as ordinary keys on camera/position and camera/target, "
        "so every other tool and render sees a keyed camera. The path is a smooth curve through the points. Each point "
        "has a `position`; optionally a `time` (when the camera arrives), a `hold` (seconds standing still there) and a "
        "`lookAt`. Points without a time are reached at the cruise `speed` (metres per second), evenly along the path "
        "(`constantSpeed`, the default) or one control span per equal share of time (constantSpeed false). `ease` ramps "
        "the speed at the path's ends and at holds. The camera looks where it travels: the aim is `lookAheadMetres` "
        "further along the path (default 8), until a point's `lookAt` turns it to that spot. This replaces any keys the "
        "camera had on position and target, switches the camera to free mode, and is refused while a cinematic sequence "
        "owns the camera. Check the result with camera.check_route.",
        schema::object(
            {{"points", schema::array(
                            schema::object({{"position", schema::array(schema::number("metres"), "Eye position", 3, 3)},
                                            {"time", schema::number("Seconds at which the camera arrives here", 0)},
                                            {"hold", schema::number("Seconds standing still here", 0, 600)},
                                            {"lookAt", schema::array(schema::number("metres"), "Look at this point while passing", 3, 3)}},
                                           {"position"}),
                            "Control points, in order", 2, 200)},
             {"startTime", schema::number("Seconds at which the first point is reached (default 0)", 0)},
             {"speed", schema::number("Cruise speed, metres per second (default 5)", 0.01, 500)},
             {"constantSpeed", schema::boolean("Even speed along the path (default true)")},
             {"ease", schema::string("Speed ramps at the ends and at holds (default none)", {"none", "in", "out", "inout"})},
             {"easeSeconds", schema::number("Length of a ramp (default 2)", 0, 60)},
             {"lookAheadMetres", schema::number("How far down the path the camera looks (default 8)", 0, 500)},
             {"keyIntervalSeconds", schema::number("Spacing of the keys written (default 0.2)", 0.02, 10)}},
            {"points"}),
        editAnn(),
        schema::object({{"keys", anything("Keys written on each of position and target")},
                        {"startTime", anything("Seconds the move starts")},
                        {"endTime", anything("Seconds the move ends")},
                        {"lengthMetres", anything("Path length")},
                        {"stops", anything("[{point, arrive, depart}] per control point, in seconds")},
                        {"replacedKeys", anything("Keys that were on position and target before")},
                        {"modeChangedTo", anything("free, when the camera was switched there")}},
                       {"keys", "startTime", "endTime", "lengthMetres", "stops"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            app::Engine& engine = ctx.engine();
            params::IParameter* position = engine.params().find(kPosition);
            params::IParameter* target = engine.params().find(kTarget);
            if (position == nullptr || target == nullptr) {
                return ai::ToolResult::failure(ai::ToolErrorCode::Unavailable, "this scene exposes no camera pose",
                                               "parameter.search with 'camera' lists what it does expose");
            }
            const auto& owned = engine.sequenceTargets();
            if (std::find(owned.begin(), owned.end(), kPosition) != owned.end() ||
                std::find(owned.begin(), owned.end(), kTarget) != owned.end()) {
                return ai::ToolResult::failure(ai::ToolErrorCode::Conflict,
                                               "the installed cinematic sequence owns the camera's position and target",
                                               "edit the sequence's shots, or remove the sequence, before writing a path");
            }
            std::vector<path::PathPoint> points;
            const json& list = args.at("points");
            for (std::size_t i = 0; i < list.size(); ++i) {
                const json& j = list[i];
                path::PathPoint p;
                const auto pos = j.contains("position") ? readVec(j.at("position")) : std::nullopt;
                if (!pos) {
                    return invalid("a position needs three numbers", "give [x, y, z] in metres", fmt::format("points[{}].position", i));
                }
                p.position = *pos;
                if (j.contains("time")) {
                    p.time = j.at("time").get<double>();
                }
                if (j.contains("hold")) {
                    p.hold = j.at("hold").get<double>();
                }
                if (j.contains("lookAt")) {
                    const auto at = readVec(j.at("lookAt"));
                    if (!at) {
                        return invalid("a lookAt needs three numbers", "give [x, y, z] in metres", fmt::format("points[{}].lookAt", i));
                    }
                    p.lookAt = *at;
                }
                points.push_back(p);
            }
            path::PathSettings s;
            s.startTime = args.value("startTime", 0.0);
            s.speed = args.value("speed", s.speed);
            s.constantSpeed = args.value("constantSpeed", true);
            s.easeSeconds = args.value("easeSeconds", s.easeSeconds);
            s.lookAheadMetres = args.value("lookAheadMetres", s.lookAheadMetres);
            s.keyIntervalSeconds = args.value("keyIntervalSeconds", s.keyIntervalSeconds);
            if (args.contains("ease")) {
                const auto ease = path::easeFromName(args.at("ease").get<std::string>());
                if (!ease) {
                    return invalid("ease is none, in, out or inout", "pick one of those", "ease");
                }
                s.ease = *ease;
            }
            auto built = path::buildPath(points, s);
            if (!built.path) {
                return invalid(built.error, "correct that input and call again", built.field);
            }
            const path::Path& p = *built.path;

            // The camera plays position and target keys only in free mode.
            json out;
            params::IParameter* mode = engine.params().find("camera/mode");
            if (mode != nullptr && mode->baseComponent(0) != kCameraModeFree) {
                mode->setBaseComponent(0, kCameraModeFree);
                out["modeChangedTo"] = "free";
                ctx.changes().note("camera/mode", "-> free");
            }
            // Replace whatever the camera had on position and target.
            std::size_t replaced = 0;
            auto& tracks = engine.timeline().tracks();
            for (std::size_t i = tracks.size(); i-- > 0;) {
                if (tracks[i].target == kPosition || tracks[i].target == kTarget) {
                    replaced += tracks[i].keys.size();
                    engine.timeline().removeTrack(i);
                }
            }
            const auto write = [&](const char* name, params::IParameter* param, bool useTarget) {
                params::Track track;
                track.target = name;
                track.component = -1;
                track.timeBase = params::TimeBase::Seconds;
                track.param = param;
                for (const path::PathKey& k : p.keys) {
                    params::Key key;
                    key.time = k.time;
                    const glm::vec3& v = useTarget ? k.target : k.position;
                    key.value = {v.x, v.y, v.z, 0.0f};
                    key.interp = params::KeyInterp::Linear;
                    track.keys.push_back(key);
                }
                engine.timeline().addTrack(std::move(track));
            };
            write(kPosition, position, false);
            write(kTarget, target, true);
            if (auto r = engine.timeline().bind(engine.params()); !r) {
                return ai::ToolResult::failure(ai::ToolErrorCode::Conflict, "the new keys did not bind to the camera",
                                               "check camera.get shows a camera position");
            }
            ctx.changes().note(kPosition, fmt::format("path of {} keys, {:.1f} to {:.1f} s", p.keys.size(), p.startTime, p.endTime));
            ctx.changes().note(kTarget, "path aim");
            json stops = json::array();
            for (std::size_t i = 0; i < p.stops.size(); ++i) {
                stops.push_back(json{{"point", i},
                                     {"arrive", std::round(p.stops[i].arrive * 100.0) / 100.0},
                                     {"depart", std::round(p.stops[i].depart * 100.0) / 100.0}});
            }
            out["keys"] = p.keys.size();
            out["startTime"] = p.startTime;
            out["endTime"] = p.endTime;
            out["lengthMetres"] = std::round(p.lengthMetres * 10.0) / 10.0;
            out["stops"] = std::move(stops);
            out["replacedKeys"] = replaced;
            return ai::ToolResult::ok(std::move(out), fmt::format("camera path: {} keys, {:.1f} s, {:.0f} m", p.keys.size(),
                                                                  p.endTime - p.startTime, p.lengthMetres));
        });
}

} // namespace avgen::api
