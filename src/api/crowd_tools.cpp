// ADR-2225 (piece E): the navigation and crowd domains -- `nav.*` and `crowd.*` Session tools over the scene's
// `crowd` block. A tool never pushes a command into the simulation: the crowd at any second is a pure function of
// (that second, the block, the surface), so every edit here changes the block (document data) and the crowd is
// installed again from it. Per-group parameters (`crowds/<group>/speedScale`, `gather`, `density`, ...) are ordinary
// parameters: parameter.set, timeline tracks and modulation routes drive them, so there is no crowd.set_params.

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/schema_types.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "crowd/crowd_desc.hpp"
#include "crowd/crowd_world.hpp"
#include "nav/nav_surface.hpp"
#include "scene/composition.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;

namespace {

constexpr const char* kWhyBlock = "edits the crowd block, which installs the crowd and its navigation mesh again";
constexpr const char* kWhyBuild = "a navigation mesh build is a long job, and the crowd is installed again afterwards";
constexpr const char* kWhyScratch = "simulates the crowd forward on a copy, which can take seconds on the main thread";

ai::ToolAnnotations readAnn() {
    ai::ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.requiresMainThread = true;
    a.requirements = {"composition"};
    return ai::withLive(a, ai::LiveShow::Safe);
}

ai::ToolAnnotations editAnn() {
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.idempotent = true;
    a.undoable = true;
    a.requiresMainThread = true;
    a.requirements = {"composition"};
    a.executionClass = ai::ExecutionClass::Structural;
    return ai::withLive(a, ai::LiveShow::Never, kWhyBlock);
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

json anything(std::string description) { return json{{"description", std::move(description)}}; }

json anyObject() { return schema::object(json::object(), {}, true); }

ai::ToolResult noComposition() {
    return ai::ToolResult::failure(ai::ToolErrorCode::FailedPrecondition,
                                   "this session has no composition with a crowd block to read or edit",
                                   "create a project with a scene, or open one that has a scene");
}

ai::ToolResult invalid(std::string message, std::string recovery, std::string field = {}) {
    return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments, std::move(message), std::move(recovery),
                                   field.empty() ? json::object() : json{{"field", std::move(field)}});
}

json vec2Json(glm::vec2 v) { return json::array({v.x, v.y}); }

bool readVec2(const json& j, glm::vec2& out) {
    if (!j.is_array() || j.size() != 2 || !j[0].is_number() || !j[1].is_number()) {
        return false;
    }
    out = glm::vec2(j[0].get<float>(), j[1].get<float>());
    return true;
}

json statsJson(const scene::Composition& comp) {
    const auto& s = comp.navInstallStats();
    return json{{"signatureMs", s.signatureMs}, {"gatherMs", s.gatherMs}, {"buildOrLoadMs", s.buildOrLoadMs},
                {"viaSignature", s.viaSignature}, {"kept", s.kept}};
}

json navState(const scene::Composition& comp) {
    const crowd::CrowdDesc& d = comp.crowdDesc();
    const nav::INavSurface* surface = comp.crowdSurface();
    json out{{"requested", d.surface.backend},
             {"active", surface != nullptr ? json(nav::navBackendName(surface->backend())) : json(nullptr)},
             {"valid", surface != nullptr},
             {"bounds", d.surface.bounds},
             {"walls", d.walls.size()},
             {"portals", d.portals.size()},
             {"install", statsJson(comp)}};
    out["contentKey"] = surface != nullptr ? fmt::format("{:016x}", surface->contentKey()) : std::string{};
    return out;
}

// The block as JSON, with the arrays an edit appends to present.
json blockJson(const scene::Composition& comp) {
    json j = crowd::crowdToJson(comp.crowdDesc());
    if (!j.is_object()) {
        j = json::object();
    }
    for (const char* key : {"walls", "portals", "groups", "schedule"}) {
        if (!j.contains(key) || !j[key].is_array()) {
            j[key] = json::array();
        }
    }
    return j;
}

// Validate the edited block exactly as a scene load does, install it, and rebind the engine's parameters.
std::optional<ai::ToolResult> commit(ai::ToolContext& ctx, scene::Composition& comp, const json& block,
                                     const std::string& what) {
    auto desc = crowd::crowdFromJson(block);
    if (!desc) {
        return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments, desc.error().message,
                                       "the crowd block is unchanged; crowd.get_state shows it and docs/crowd-lab/README.md describes it",
                                       json{{"field", "crowd"}});
    }
    comp.setCrowdDesc(std::move(*desc));
    ctx.engine().rebind();
    ctx.changes().note("crowd", what);
    return std::nullopt;
}

json blockSummary(const scene::Composition& comp) {
    const crowd::CrowdDesc& d = comp.crowdDesc();
    return json{{"groups", d.groups.size()}, {"walls", d.walls.size()}, {"portals", d.portals.size()},
                {"schedule", d.schedule.size()}, {"agents", comp.navigatedCrowd().size()}};
}

ai::ToolResult edited(scene::Composition& comp, std::string summary, json extra = json::object()) {
    json out = blockSummary(comp);
    out["navigation"] = navState(comp);
    for (auto it = extra.begin(); it != extra.end(); ++it) {
        out[it.key()] = it.value();
    }
    return ai::ToolResult::ok(std::move(out), std::move(summary));
}

// Index 0..size means replace (or append at size); absent means append.
std::optional<ai::ToolResult> pickIndex(const json& args, std::size_t size, std::size_t& index, bool mustExist) {
    index = size;
    if (!args.contains("index")) {
        if (mustExist) {
            return invalid("this edit names an index", "pass the index crowd.get_state or nav.get_state reports", "index");
        }
        return std::nullopt;
    }
    const long long i = args.at("index").get<long long>();
    if (i < 0 || static_cast<std::size_t>(i) > size || (mustExist && static_cast<std::size_t>(i) >= size)) {
        return ai::ToolResult::failure(ai::ToolErrorCode::OutOfRange, fmt::format("index {} is outside 0..{}", i, size),
                                       "index counts from 0 in the order the block lists them", json{{"field", "index"}});
    }
    index = static_cast<std::size_t>(i);
    return std::nullopt;
}

json withoutIndex(json args) {
    args.erase("index");
    return args;
}

} // namespace

void registerNavTools(ai::ToolRegistry& registry) {
    const json vec2 = schema::array(schema::number("metres"), "XZ position", 2, 2);

    add(registry, "nav.get_state", "Read the navigation surface",
        "What the crowd walks on: the backend the scene asked for and the one installed, whether it is walkable, the "
        "authored walls and portals (by index, for nav.set_wall / nav.remove_wall / nav.set_portal / "
        "nav.remove_portal), and what the last install cost.",
        schema::object(json::object()), readAnn(),
        schema::object({{"navigation", anything("{requested, active, valid, bounds, walls, portals, install, contentKey}")},
                        {"walls", anything("The block's walls, by index")},
                        {"portals", anything("The block's portals, by index")}},
                       {"navigation", "walls", "portals"}, true),
        [](const json&, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            const json block = blockJson(*comp);
            return ai::ToolResult::ok(json{{"navigation", navState(*comp)},
                                           {"walls", block.at("walls")},
                                           {"portals", block.at("portals")}},
                                      fmt::format("{} wall(s), {} portal(s), surface {}", comp->crowdDesc().walls.size(),
                                                  comp->crowdDesc().portals.size(),
                                                  comp->crowdSurface() != nullptr ? "valid" : "none"));
        });

    add(registry, "nav.build", "Build the navigation mesh again",
        "Install the crowd again and, with fresh true, throw away the navigation mesh and its cache so it is built from "
        "the scene's geometry now (a scene whose static geometry changed since the mesh was cached). Reports what the "
        "build cost. A mesh build is a long job: it is never run during a show. The mesh is made from the project and is "
        "no part of it, so a build leaves no undo step.",
        schema::object({{"fresh", schema::boolean("Ignore the cached mesh and the signature shortcut (default true)")}}),
        [] {
            ai::ToolAnnotations a = editAnn();
            a.executionClass = ai::ExecutionClass::Job;
            a.mutatesProject = false; // the mesh is made from the project and no part of it
            a.readOnly = true;
            a.undoable = false;
            return ai::withLive(a, ai::LiveShow::Never, kWhyBuild);
        }(),
        schema::object({{"navigation", anything("The surface after the build")}, {"wallMs", schema::number("Wall time, ms")}},
                       {"navigation", "wallMs"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            const auto t0 = std::chrono::steady_clock::now();
            comp->rebuildNavigation(args.value("fresh", true));
            ctx.engine().rebind();
            comp = ctx.engine().composition();
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ctx.changes().note("crowd", "navigation installed again");
            return ai::ToolResult::ok(json{{"navigation", navState(*comp)}, {"wallMs", ms}},
                                      fmt::format("navigation installed in {:.0f} ms", ms));
        });

    add(registry, "nav.set_surface", "Choose the navigation backend",
        "Set the crowd block's surface: backend grid (the terrain's grid) or navmesh (a Recast mesh built from the "
        "scene's static geometry, cached), the XZ half-size of geometry a navmesh takes (0 = all), and the navmesh "
        "settings. Only the keys given change.",
        schema::object({{"backend", schema::string("The surface", {"grid", "navmesh"})},
                        {"bounds", schema::number("navmesh: only geometry within this XZ half-size of the origin", 0.0)},
                        {"cellSize", schema::number("navmesh voxel size, metres", 0.0)},
                        {"cellHeight", schema::number("navmesh voxel height, metres", 0.0)},
                        {"agentHeight", schema::number("metres", 0.0)},
                        {"agentRadius", schema::number("metres", 0.0)},
                        {"agentClimb", schema::number("metres", 0.0)},
                        {"maxSlope", schema::number("degrees", 0.0)},
                        {"tileCells", schema::integer("cells per tile side", 1)},
                        {"threads", schema::integer("build threads", 1)}}),
        editAnn(), anyObject(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            json block = blockJson(*comp);
            json surface = block.contains("surface") && block["surface"].is_object() ? block["surface"] : json::object();
            for (const char* key : {"backend", "bounds", "cellSize", "cellHeight", "agentHeight", "agentRadius",
                                    "agentClimb", "maxSlope", "tileCells", "threads"}) {
                if (args.contains(key)) {
                    surface[key] = args[key];
                }
            }
            block["surface"] = surface;
            if (auto failed = commit(ctx, *comp, block, "surface edited")) {
                return std::move(*failed);
            }
            comp = ctx.engine().composition(); // an edit runs in a transaction that may rebuild it
            return edited(*comp, fmt::format("surface {}", comp->crowdDesc().surface.backend));
        });

    add(registry, "nav.set_wall", "Add or replace an authored wall",
        "A wall is a polyline (XZ points, at least 2) with a thickness that the navigation surface sees as a chain of "
        "solids. No index appends; an index replaces that wall (fields not given keep their values).",
        schema::object({{"index", schema::integer("Replace this wall; omit to append", 0)},
                        {"points", schema::array(vec2, "The polyline, XZ", 2)},
                        {"thickness", schema::number("Metres", 0.0)},
                        {"height", schema::number("Metres", 0.0)},
                        {"base", schema::number("World y of its foot")}}),
        editAnn(), anyObject(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            json block = blockJson(*comp);
            json& walls = block["walls"];
            std::size_t index = 0;
            if (auto bad = pickIndex(args, walls.size(), index, false)) {
                return std::move(*bad);
            }
            json wall = index < walls.size() ? walls[index] : json::object();
            wall.update(withoutIndex(args));
            if (!wall.contains("points")) {
                return invalid("a wall needs points", "pass points: [[x, z], [x, z], ...]", "points");
            }
            if (index < walls.size()) {
                walls[index] = wall;
            } else {
                walls.push_back(wall);
            }
            if (auto failed = commit(ctx, *comp, block, fmt::format("wall {} set", index))) {
                return std::move(*failed);
            }
            comp = ctx.engine().composition(); // an edit runs in a transaction that may rebuild it
            return edited(*comp, fmt::format("wall {} set", index), json{{"index", index}});
        });

    add(registry, "nav.remove_wall", "Remove an authored wall", "Remove the wall at an index nav.get_state reports.",
        schema::object({{"index", schema::integer("The wall", 0)}}, {"index"}), editAnn(), anyObject(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            json block = blockJson(*comp);
            std::size_t index = 0;
            if (auto bad = pickIndex(args, block["walls"].size(), index, true)) {
                return std::move(*bad);
            }
            block["walls"].erase(block["walls"].begin() + static_cast<std::ptrdiff_t>(index));
            if (auto failed = commit(ctx, *comp, block, fmt::format("wall {} removed", index))) {
                return std::move(*failed);
            }
            comp = ctx.engine().composition(); // an edit runs in a transaction that may rebuild it
            return edited(*comp, fmt::format("wall {} removed", index));
        });

    add(registry, "nav.set_portal", "Add or replace a portal",
        "A portal is a doorway the crowd takes turns through: two jambs (XZ), the metres either side within which agents "
        "are managed, the seconds one direction keeps the door, and the metres from the door a held agent waits. No "
        "index appends; an index replaces that portal (fields not given keep their values).",
        schema::object({{"index", schema::integer("Replace this portal; omit to append", 0)},
                        {"a", vec2}, {"b", vec2},
                        {"approach", schema::number("Metres either side", 0.0)},
                        {"slice", schema::number("Seconds a direction keeps the door", 0.0)},
                        {"holdBack", schema::number("Metres from the door a held agent waits", 0.0)}}),
        editAnn(), anyObject(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            json block = blockJson(*comp);
            json& portals = block["portals"];
            std::size_t index = 0;
            if (auto bad = pickIndex(args, portals.size(), index, false)) {
                return std::move(*bad);
            }
            json portal = index < portals.size() ? portals[index] : json::object();
            portal.update(withoutIndex(args));
            if (!portal.contains("a") || !portal.contains("b")) {
                return invalid("a portal needs both jambs", "pass a: [x, z] and b: [x, z]", "a");
            }
            if (index < portals.size()) {
                portals[index] = portal;
            } else {
                portals.push_back(portal);
            }
            if (auto failed = commit(ctx, *comp, block, fmt::format("portal {} set", index))) {
                return std::move(*failed);
            }
            comp = ctx.engine().composition(); // an edit runs in a transaction that may rebuild it
            return edited(*comp, fmt::format("portal {} set", index), json{{"index", index}});
        });

    add(registry, "nav.remove_portal", "Remove a portal", "Remove the portal at an index nav.get_state reports.",
        schema::object({{"index", schema::integer("The portal", 0)}}, {"index"}), editAnn(), anyObject(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            json block = blockJson(*comp);
            std::size_t index = 0;
            if (auto bad = pickIndex(args, block["portals"].size(), index, true)) {
                return std::move(*bad);
            }
            block["portals"].erase(block["portals"].begin() + static_cast<std::ptrdiff_t>(index));
            if (auto failed = commit(ctx, *comp, block, fmt::format("portal {} removed", index))) {
                return std::move(*failed);
            }
            comp = ctx.engine().composition(); // an edit runs in a transaction that may rebuild it
            return edited(*comp, fmt::format("portal {} removed", index));
        });

    add(registry, "nav.query_path", "Ask the surface for a route",
        "The route the crowd's surface would give from one XZ point to another: the status (ok, already_there, "
        "unreachable, ...), the waypoints after the start, where the route really ends, its length and what it cost. "
        "Changes nothing.",
        schema::object({{"from", vec2}, {"to", vec2},
                        {"tolerance", schema::number("How near the goal counts as arriving (default 0.35)", 0.0)}},
                       {"from", "to"}),
        readAnn(),
        schema::object({{"status", schema::string("Why the route is or is not there")},
                        {"ok", schema::boolean("A route exists (or the start is the goal)")},
                        {"points", anything("Waypoints after the start, XZ")},
                        {"goal", anything("Where the route really ends, XZ")},
                        {"length", schema::number("Metres")},
                        {"expansions", schema::integer("What it cost, in the backend's own unit")}},
                       {"status", "ok", "points", "goal", "length", "expansions"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            glm::vec2 from{0.0f};
            glm::vec2 to{0.0f};
            if (!readVec2(args.at("from"), from)) {
                return invalid("from is [x, z]", "two numbers, metres", "from");
            }
            if (!readVec2(args.at("to"), to)) {
                return invalid("to is [x, z]", "two numbers, metres", "to");
            }
            const nav::INavSurface* surface = comp->crowdSurface();
            if (surface == nullptr) {
                return ai::ToolResult::failure(ai::ToolErrorCode::FailedPrecondition,
                                               "the crowd has no walkable surface installed",
                                               "define a group (crowd.set_group) and give a node membership "
                                               "(crowd.assign_nodes); nav.get_state says what is installed");
            }
            const nav::NavPath path = surface->findPath(from, to, args.value("tolerance", 0.35f));
            json points = json::array();
            for (const glm::vec2& p : path.points) {
                points.push_back(vec2Json(p));
            }
            return ai::ToolResult::ok(json{{"status", nav::navStatusName(path.status)}, {"ok", path.ok()},
                                           {"points", std::move(points)}, {"goal", vec2Json(path.goal)},
                                           {"length", path.length}, {"expansions", path.expansions}},
                                      fmt::format("{}: {:.1f} m", nav::navStatusName(path.status), path.length));
        });
}


namespace {

const char* const kParamLeaves[] = {"look", "sway", "lag", "lookTarget", "speedScale", "gather", "density"};

json agentRows(const crowd::CrowdWorld& world, std::size_t limit) {
    json rows = json::array();
    const crowd::CrowdState& st = world.state();
    for (std::size_t i = 0; i < world.size() && rows.size() < limit; ++i) {
        const crowd::AgentInit& a = world.agents()[i];
        json row{{"node", a.node},
                 {"group", world.desc().groups[static_cast<std::size_t>(a.group)].name},
                 {"position", vec2Json(st.pos[i])},
                 {"mode", crowd::agentModeName(st.mode[i])},
                 {"goal", vec2Json(st.goal[i])},
                 {"speed", glm::length(st.vel[i])}};
        rows.push_back(std::move(row));
    }
    return rows;
}

json crowdStateJson(const scene::Composition& comp, const crowd::CrowdWorld& world, std::size_t limit, double seconds) {
    const json block = blockJson(comp);
    json groups = json::array();
    for (const json& g : block.at("groups")) {
        const std::string name = g.value("name", std::string{});
        json members = json::array();
        for (const crowd::AgentInit& a : world.agents()) {
            if (world.desc().groups[static_cast<std::size_t>(a.group)].name == name) {
                members.push_back(a.node);
            }
        }
        json paths = json::array();
        for (const char* leaf : kParamLeaves) {
            paths.push_back("crowds/" + name + "/" + leaf);
        }
        json row = g;
        row["members"] = std::move(members);
        row["parameters"] = std::move(paths);
        groups.push_back(std::move(row));
    }
    json schedule = json::array();
    int i = 0;
    for (const json& e : block.at("schedule")) {
        json row = e;
        row["index"] = i++;
        schedule.push_back(std::move(row));
    }
    return json{{"seconds", seconds},
                {"step", world.step()},
                {"groups", std::move(groups)},
                {"schedule", std::move(schedule)},
                {"agents", agentRows(world, limit)},
                {"agentCount", world.size()},
                {"navigation", navState(comp)}};
}

json stateOutputSchema() {
    return schema::object({{"seconds", schema::number("The timeline second the agents are at")},
                           {"step", schema::integer("The 1/60 step")},
                           {"groups", anything("The block's groups, each with members (nodes) and parameters (paths for parameter.set)")},
                           {"schedule", anything("The block's schedule, by index (crowd.unschedule), sorted by time")},
                           {"agents", anything("Per agent: node, group, position, mode, goal, speed (up to limit)")},
                           {"agentCount", schema::integer("Agents in the crowd")},
                           {"navigation", anything("As nav.get_state")}},
                          {"seconds", "groups", "schedule", "agents", "agentCount"}, true);
}

} // namespace

void registerCrowdTools(ai::ToolRegistry& registry) {
    const json limitProp = schema::integer("Most agents listed (default 20)", 0, 5000);

    add(registry, "crowd.get_state", "Read the navigated crowd",
        "The crowd block as the scene says it (groups with their member nodes and the parameter paths that drive them, "
        "the schedule by index) and where the agents are at the playhead now. Per-group parameters "
        "(crowds/<group>/speedScale, gather, density, look, sway, lag, lookTarget) are set with parameter.set, a "
        "timeline track or a modulation route.",
        schema::object({{"limit", limitProp}}), readAnn(), stateOutputSchema(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            const crowd::CrowdWorld& world = comp->navigatedCrowd();
            const double now = ctx.engine().positionSeconds();
            return ai::ToolResult::ok(crowdStateJson(*comp, world, args.value("limit", std::size_t{20}), now),
                                      fmt::format("{} agent(s) in {} group(s)", world.size(), comp->crowdDesc().groups.size()));
        });

    add(registry, "crowd.get_state_at", "Read the crowd at a timeline second",
        "The same report, with the agents where the simulation puts them at `time` (a pure function of the block, the "
        "parameters and the surface, so a seek and a play agree). It simulates a copy forward, which can take seconds for "
        "a long way and a big crowd; the playing crowd is untouched.",
        schema::object({{"time", schema::number("Timeline seconds", 0.0)}, {"limit", limitProp}}, {"time"}),
        [] {
            ai::ToolAnnotations a = readAnn();
            return ai::withLive(a, ai::LiveShow::Paused, kWhyScratch);
        }(),
        stateOutputSchema(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            const double t = args.at("time").get<double>();
            if (!(t >= 0.0)) {
                return invalid("time is timeline seconds, 0 or later", "pass a time at or after 0", "time");
            }
            crowd::CrowdWorld scratch = comp->navigatedCrowd();
            scratch.advanceTo(t);
            return ai::ToolResult::ok(crowdStateJson(*comp, scratch, args.value("limit", std::size_t{20}), t),
                                      fmt::format("crowd at {:.2f} s, step {}", t, scratch.step()));
        });

    add(registry, "crowd.set_group", "Add or change a crowd group",
        "Create a navigated group by name, or change the keys given of an existing one. Its members are the nodes "
        "whose animation.crowd names it (crowd.assign_nodes). Registers the group's parameters (crowds/<name>/...) once a "
        "node is a member.",
        schema::object({{"name", schema::string("The group; also the listening crowd's name (ADR-2117)")},
                        {"radius", schema::number("Body radius, metres", 0.05)},
                        {"speed", schema::array(schema::number("m/s", 0.0), "Cruise speed range [min, max], m/s", 2, 2)},
                        {"speedBuckets", schema::integer("Distinct cruise speeds (pose sharing)", 1, 16)},
                        {"maxSpeed", schema::number("What avoidance may use, m/s", 0.0)},
                        {"neighbourDist", schema::number("Metres", 0.5)},
                        {"maxNeighbours", schema::integer("Avoidance neighbours", 1, 32)},
                        {"timeHorizon", schema::number("Seconds", 0.25)},
                        {"turnRate", schema::number("rad/s", 0.5)},
                        {"seed", schema::integer("Seeds the group's draws", 0)},
                        {"clips", json{{"type", "object"}, {"description", "{idle, walk, run}: the clip names"}}},
                        {"gait", json{{"type", "object"}, {"description", "The gait settings, as the block spells them"}}}},
                       {"name"}),
        editAnn(), anyObject(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            const std::string name = args.at("name").get<std::string>();
            if (name.empty()) {
                return invalid("a group needs a name", "pass name", "name");
            }
            json block = blockJson(*comp);
            json* group = nullptr;
            for (json& g : block["groups"]) {
                if (g.value("name", std::string{}) == name) {
                    group = &g;
                }
            }
            const bool created = group == nullptr;
            if (created) {
                block["groups"].push_back(json{{"name", name}});
                group = &block["groups"].back();
            }
            for (auto it = args.begin(); it != args.end(); ++it) {
                (*group)[it.key()] = it.value();
            }
            if (auto failed = commit(ctx, *comp, block, fmt::format("group {} {}", name, created ? "added" : "changed"))) {
                return std::move(*failed);
            }
            comp = ctx.engine().composition(); // an edit runs in a transaction that may rebuild it
            return edited(*comp, fmt::format("group {} {}", name, created ? "added" : "changed"), json{{"created", created}});
        });

    add(registry, "crowd.remove_group", "Remove a crowd group",
        "Remove the group and the schedule entries that command it. Nodes keep their animation.crowd name (they listen "
        "as a crowd but no longer walk).",
        schema::object({{"name", schema::string("The group")}}, {"name"}), editAnn(), anyObject(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            const std::string name = args.at("name").get<std::string>();
            json block = blockJson(*comp);
            json& groups = block["groups"];
            const auto it = std::find_if(groups.begin(), groups.end(),
                                         [&](const json& g) { return g.value("name", std::string{}) == name; });
            if (it == groups.end()) {
                return ai::ToolResult::failure(ai::ToolErrorCode::NotFound, fmt::format("no group called '{}'", name),
                                               "crowd.get_state lists the groups", json{{"field", "name"}});
            }
            groups.erase(it);
            json kept = json::array();
            std::size_t dropped = 0;
            for (const json& e : block["schedule"]) {
                if (e.value("group", std::string{}) == name) {
                    ++dropped;
                } else {
                    kept.push_back(e);
                }
            }
            block["schedule"] = std::move(kept);
            if (auto failed = commit(ctx, *comp, block, fmt::format("group {} removed", name))) {
                return std::move(*failed);
            }
            comp = ctx.engine().composition(); // an edit runs in a transaction that may rebuild it
            return edited(*comp, fmt::format("group {} removed, {} command(s) with it", name, dropped),
                          json{{"droppedCommands", dropped}});
        });

    add(registry, "crowd.assign_nodes", "Put nodes in a crowd group",
        "Set animation.crowd of each named node to the group (or, with remove true, clear it for nodes that are in "
        "it). Members walk in scene order. The group must exist (crowd.set_group).",
        schema::object({{"group", schema::string("The group")},
                        {"nodes", schema::array(schema::string("node"), "Node names", 1)},
                        {"remove", schema::boolean("Take the nodes out of the group instead (default false)")}},
                       {"group", "nodes"}),
        editAnn(), anyObject(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            const std::string group = args.at("group").get<std::string>();
            const bool remove = args.value("remove", false);
            const auto& groups = comp->crowdDesc().groups;
            if (!remove && std::none_of(groups.begin(), groups.end(), [&](const crowd::GroupDesc& g) { return g.name == group; })) {
                return ai::ToolResult::failure(ai::ToolErrorCode::NotFound, fmt::format("no group called '{}'", group),
                                               "create it with crowd.set_group first", json{{"field", "group"}});
            }
            std::vector<std::string> names;
            for (const json& n : args.at("nodes")) {
                const std::string name = n.get<std::string>();
                const scene::CompositionNode* node = comp->findNode(name);
                if (node == nullptr) {
                    return ai::ToolResult::failure(ai::ToolErrorCode::NotFound, fmt::format("no node called '{}'", name),
                                                   "scene.find_nodes lists the nodes", json{{"field", "nodes"}});
                }
                if (remove && node->animation.crowd != group) {
                    return invalid(fmt::format("'{}' is not in group '{}'", name, group), "crowd.get_state lists the members", "nodes");
                }
                names.push_back(name);
            }
            for (const std::string& name : names) {
                comp->setNodeCrowd(name, remove ? std::string{} : group);
            }
            if (auto failed = commit(ctx, *comp, blockJson(*comp), fmt::format("{} node(s) {} {}", names.size(), remove ? "left" : "joined", group))) {
                return std::move(*failed);
            }
            comp = ctx.engine().composition(); // an edit runs in a transaction that may rebuild it
            return edited(*comp, fmt::format("{} node(s) {} {}", names.size(), remove ? "left" : "joined", group),
                          json{{"nodes", names}});
        });

    add(registry, "crowd.schedule", "Schedule a crowd command",
        "Add a command keyed by time: at `at` seconds the group goes to a destination, wanders an area, holds, or walks "
        "as a formation. `entry` is one schedule entry as the crowd block spells it ({at, group, command: goto | wander | "
        "hold | formation, points | area, policy, arriveRadius, face, stagger, dwell, formation, clip | clips, layer}); the block is "
        "validated as a scene load does. Commands are document data, not live calls: the crowd at any second is a "
        "function of them, so a seek and a play agree.",
        schema::object({{"entry", json{{"type", "object"}, {"description", "The schedule entry"}}}}, {"entry"}),
        editAnn(), anyObject(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            const json& entry = args.at("entry");
            if (!entry.is_object() || !entry.contains("group") || !entry.at("group").is_string()) {
                return invalid("an entry names its group", "entry: {at, group, command, ...}", "entry.group");
            }
            json block = blockJson(*comp);
            block["schedule"].push_back(entry);
            if (auto failed = commit(ctx, *comp, block, "command scheduled")) {
                return std::move(*failed);
            }
            comp = ctx.engine().composition(); // an edit runs in a transaction that may rebuild it
            return edited(*comp, fmt::format("command scheduled, {} in all", comp->crowdDesc().schedule.size()));
        });

    add(registry, "crowd.unschedule", "Remove a scheduled command",
        "Remove the entry at an index crowd.get_state reports (the schedule is sorted by time).",
        schema::object({{"index", schema::integer("The entry", 0)}}, {"index"}), editAnn(), anyObject(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return noComposition();
            }
            json block = blockJson(*comp);
            std::size_t index = 0;
            if (auto bad = pickIndex(args, block["schedule"].size(), index, true)) {
                return std::move(*bad);
            }
            block["schedule"].erase(block["schedule"].begin() + static_cast<std::ptrdiff_t>(index));
            if (auto failed = commit(ctx, *comp, block, fmt::format("command {} removed", index))) {
                return std::move(*failed);
            }
            comp = ctx.engine().composition(); // an edit runs in a transaction that may rebuild it
            return edited(*comp, fmt::format("command {} removed", index));
        });
}

} // namespace avgen::api
