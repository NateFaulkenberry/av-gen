#include "crowd/crowd_desc.hpp"

#include "entity/action.hpp"

#include <algorithm>

namespace avgen::crowd {

using nlohmann::json;

const char* commandKindName(CommandKind kind) {
    switch (kind) {
    case CommandKind::Goto: return "goto";
    case CommandKind::Wander: return "wander";
    case CommandKind::Hold: return "hold";
    case CommandKind::Formation: return "formation";
    }
    return "?";
}

const char* formationShapeName(FormationShape shape) {
    switch (shape) {
    case FormationShape::Line: return "line";
    case FormationShape::Column: return "column";
    case FormationShape::Wedge: return "wedge";
    case FormationShape::Cluster: return "cluster";
    }
    return "?";
}

namespace {

Result<glm::vec2> vec2Of(const json& v, const char* what) {
    if (!v.is_array() || v.size() < 2 || !v[0].is_number() || !v[v.size() == 3 ? 2 : 1].is_number()) {
        return fail("crowd: {} must be [x, z] or [x, y, z]", what);
    }
    // [x, z], or [x, y, z] with y ignored: a destination is a place on the ground.
    return v.size() == 3 ? glm::vec2(v[0].get<float>(), v[2].get<float>())
                         : glm::vec2(v[0].get<float>(), v[1].get<float>());
}

json vec2Json(glm::vec2 v) { return json::array({v.x, v.y}); }

Result<std::vector<glm::vec2>> pointsOf(const json& j, const char* what) {
    std::vector<glm::vec2> out;
    if (!j.is_array()) {
        return fail("crowd: {} must be an array of points", what);
    }
    for (const json& p : j) {
        auto v = vec2Of(p, what);
        if (!v) {
            return std::unexpected(v.error());
        }
        out.push_back(*v);
    }
    return out;
}

Result<AreaDesc> areaOf(const json& j) {
    AreaDesc a;
    if (!j.is_object() || !j.contains("center")) {
        return fail("crowd: an area needs a center");
    }
    auto c = vec2Of(j.at("center"), "area.center");
    if (!c) {
        return std::unexpected(c.error());
    }
    a.center = *c;
    if (j.contains("halfExtents")) {
        auto h = vec2Of(j.at("halfExtents"), "area.halfExtents");
        if (!h) {
            return std::unexpected(h.error());
        }
        a.halfExtents = glm::max(*h, glm::vec2(0.0f));
    }
    return a;
}

const char* policyName(SlotPolicy p) { return p == SlotPolicy::Index ? "index" : "spread"; }

} // namespace

Result<CrowdDesc> crowdFromJson(const json& j) {
    CrowdDesc d;
    if (!j.is_object()) {
        return fail("crowd: the block must be an object");
    }
    static const char* const kKeys[] = {"surface", "portals", "walls", "groups", "schedule", "pathsPerStep", "threads"};
    for (const auto& [key, value] : j.items()) {
        if (std::find_if(std::begin(kKeys), std::end(kKeys), [&](const char* k) { return key == k; }) ==
            std::end(kKeys)) {
            return fail("crowd: unknown key '{}'", key);
        }
    }
    if (j.contains("surface")) {
        const json& s = j.at("surface");
        static const char* const kSurfaceKeys[] = {"backend", "bounds", "cellSize", "cellHeight", "agentHeight",
                                                   "agentRadius", "agentClimb", "maxSlope", "tileCells", "threads"};
        for (const auto& [key, value] : s.items()) {
            if (std::find_if(std::begin(kSurfaceKeys), std::end(kSurfaceKeys), [&](const char* k) { return key == k; }) ==
                std::end(kSurfaceKeys)) {
                return fail("crowd: surface: unknown key '{}'", key);
            }
        }
        d.surface.backend = s.value("backend", d.surface.backend);
        if (d.surface.backend != "grid" && d.surface.backend != "navmesh") {
            return fail("crowd: surface.backend must be grid or navmesh, not '{}'", d.surface.backend);
        }
        d.surface.bounds = std::max(0.0f, s.value("bounds", 0.0f));
        nav::NavMeshSettings& n = d.surface.navmesh;
        n.cellSize = std::clamp(s.value("cellSize", n.cellSize), 0.05f, 2.0f);
        n.cellHeight = std::clamp(s.value("cellHeight", n.cellHeight), 0.05f, 2.0f);
        n.agentHeight = std::max(0.2f, s.value("agentHeight", n.agentHeight));
        n.agentRadius = std::max(0.05f, s.value("agentRadius", n.agentRadius));
        n.agentClimb = std::max(0.0f, s.value("agentClimb", n.agentClimb));
        n.maxSlopeDegrees = std::clamp(s.value("maxSlope", n.maxSlopeDegrees), 0.0f, 89.0f);
        n.tileCells = std::clamp(s.value("tileCells", n.tileCells), 16, 512);
        n.threads = std::clamp(s.value("threads", n.threads), 1, 64);
    }
    d.pathsPerStep = std::max(1, j.value("pathsPerStep", d.pathsPerStep));
    d.threads = std::clamp(j.value("threads", d.threads), 1, 64);
    for (const json& p : j.value("portals", json::array())) {
        PortalDesc portal;
        auto a = vec2Of(p.value("a", json()), "portals[].a");
        auto b = vec2Of(p.value("b", json()), "portals[].b");
        if (!a || !b) {
            return fail("crowd: a portal needs jambs a and b ([x, z])");
        }
        portal.a = *a;
        portal.b = *b;
        if (glm::length(portal.b - portal.a) < 0.2f) {
            return fail("crowd: a portal's jambs are less than 0.2 m apart");
        }
        portal.approach = std::max(1.0f, p.value("approach", portal.approach));
        portal.slice = std::max(0.5f, p.value("slice", portal.slice));
        portal.holdBack = std::max(0.5f, p.value("holdBack", portal.holdBack));
        d.portals.push_back(portal);
    }
    for (const json& w : j.value("walls", json::array())) {
        WallDesc wall;
        auto pts = pointsOf(w.value("points", json::array()), "walls[].points");
        if (!pts) {
            return std::unexpected(pts.error());
        }
        if (pts->size() < 2) {
            return fail("crowd: a wall needs at least two points");
        }
        wall.points = std::move(*pts);
        wall.thickness = std::max(0.05f, w.value("thickness", wall.thickness));
        wall.height = std::max(0.1f, w.value("height", wall.height));
        wall.base = w.value("base", wall.base);
        d.walls.push_back(std::move(wall));
    }
    for (const json& g : j.value("groups", json::array())) {
        GroupDesc group;
        group.name = g.value("name", std::string{});
        if (group.name.empty()) {
            return fail("crowd: a group needs a name (the animation.crowd its members carry)");
        }
        group.radius = std::max(0.05f, g.value("radius", group.radius));
        if (g.contains("speed")) {
            const json& s = g.at("speed");
            if (!s.is_array() || s.size() != 2) {
                return fail("crowd: group '{}': speed must be [min, max]", group.name);
            }
            group.speedMin = std::max(0.05f, s[0].get<float>());
            group.speedMax = std::max(group.speedMin, s[1].get<float>());
        }
        group.speedBuckets = std::clamp(g.value("speedBuckets", group.speedBuckets), 1, 16);
        group.maxSpeed = std::max(group.speedMax, g.value("maxSpeed", group.maxSpeed));
        group.neighbourDist = std::max(0.5f, g.value("neighbourDist", group.neighbourDist));
        group.maxNeighbours = std::clamp(g.value("maxNeighbours", group.maxNeighbours), 1, 32);
        group.timeHorizon = std::max(0.25f, g.value("timeHorizon", group.timeHorizon));
        group.turnRate = std::max(0.5f, g.value("turnRate", group.turnRate));
        group.seed = g.value("seed", group.seed);
        if (g.contains("gait")) {
            auto gait = entity::gaitFromJson(g.at("gait"));
            if (!gait) {
                return fail("crowd: group '{}': gait: {}", group.name, gait.error().message);
            }
            if (gait->firstStep) {
                return fail("crowd: group '{}': gait: 'firstStep' is for single characters; a crowd's walkers start as their clip starts",
                            group.name);
            }
            group.gait = *gait;
        }
        if (g.contains("clips")) {
            const json& c = g.at("clips");
            group.idleClip = c.value("idle", group.idleClip);
            group.walkClip = c.value("walk", group.walkClip);
            group.runClip = c.value("run", group.runClip);
        }
        if (std::any_of(d.groups.begin(), d.groups.end(), [&](const GroupDesc& o) { return o.name == group.name; })) {
            return fail("crowd: group '{}' is declared twice", group.name);
        }
        d.groups.push_back(std::move(group));
    }
    for (const json& s : j.value("schedule", json::array())) {
        ScheduleEntry e;
        e.at = s.value("at", 0.0);
        e.group = s.value("group", std::string{});
        if (std::none_of(d.groups.begin(), d.groups.end(), [&](const GroupDesc& g) { return g.name == e.group; })) {
            return fail("crowd: schedule entry at {} s names unknown group '{}'", e.at, e.group);
        }
        const std::string cmd = s.value("command", std::string("goto"));
        if (cmd == "goto") {
            e.command = CommandKind::Goto;
        } else if (cmd == "wander") {
            e.command = CommandKind::Wander;
        } else if (cmd == "hold") {
            e.command = CommandKind::Hold;
        } else if (cmd == "formation") {
            e.command = CommandKind::Formation;
        } else {
            return fail("crowd: unknown command '{}' (goto, wander, hold, formation)", cmd);
        }
        if (s.contains("formation")) {
            if (e.command != CommandKind::Formation) {
                return fail("crowd: 'formation' at {} s belongs to the formation command", e.at);
            }
            const json& f = s.at("formation");
            if (!f.is_object()) {
                return fail("crowd: formation must be an object {shape, spacing}");
            }
            const std::string shape = f.value("shape", std::string("line"));
            if (shape == "line") {
                e.shape = FormationShape::Line;
            } else if (shape == "column") {
                e.shape = FormationShape::Column;
            } else if (shape == "wedge") {
                e.shape = FormationShape::Wedge;
            } else if (shape == "cluster") {
                e.shape = FormationShape::Cluster;
            } else {
                return fail("crowd: unknown formation shape '{}' (line, column, wedge, cluster)", shape);
            }
            e.spacing = std::clamp(f.value("spacing", e.spacing), 0.5f, 10.0f);
        }
        if (s.contains("points")) {
            auto pts = pointsOf(s.at("points"), "schedule[].points");
            if (!pts) {
                return std::unexpected(pts.error());
            }
            e.points = std::move(*pts);
        }
        if (s.contains("area")) {
            auto a = areaOf(s.at("area"));
            if (!a) {
                return std::unexpected(a.error());
            }
            e.area = *a;
        }
        if (e.command != CommandKind::Hold && e.points.empty() && !e.area) {
            return fail("crowd: '{}' at {} s needs points or an area", cmd, e.at);
        }
        const std::string policy = s.value("policy", std::string("spread"));
        if (policy != "spread" && policy != "index") {
            return fail("crowd: unknown slot policy '{}' (spread, index)", policy);
        }
        e.policy = policy == "index" ? SlotPolicy::Index : SlotPolicy::Spread;
        e.arriveRadius = std::max(0.05f, s.value("arriveRadius", e.arriveRadius));
        if (s.contains("face")) {
            auto f = vec2Of(s.at("face"), "schedule[].face");
            if (!f) {
                return std::unexpected(f.error());
            }
            e.face = *f;
        }
        e.stagger = std::max(0.0f, s.value("stagger", e.stagger));
        if (s.contains("dwell")) {
            const json& dw = s.at("dwell");
            if (!dw.is_array() || dw.size() != 2) {
                return fail("crowd: dwell must be [min, max] seconds");
            }
            e.dwellMin = std::max(0.0f, dw[0].get<float>());
            e.dwellMax = std::max(e.dwellMin, dw[1].get<float>());
        }
        if (s.contains("clip") && s.contains("clips")) {
            return fail("crowd: schedule entry at {} s has both 'clip' and 'clips'", e.at);
        }
        if (s.contains("clip")) {
            if (!s.at("clip").is_string()) {
                return fail("crowd: schedule[].clip at {} s must be a string (empty releases the member)", e.at);
            }
            e.arrivalClips = std::vector<std::string>{s.at("clip").get<std::string>()};
        } else if (s.contains("clips")) {
            const json& cl = s.at("clips");
            if (!cl.is_array() || cl.empty() ||
                !std::all_of(cl.begin(), cl.end(), [](const json& c) { return c.is_string(); })) {
                return fail("crowd: schedule[].clips at {} s must be a non-empty list of clip names", e.at);
            }
            e.arrivalClips = cl.get<std::vector<std::string>>();
        }
        if (s.contains("layer")) {
            if (!s.at("layer").is_number()) {
                return fail("crowd: schedule[].layer at {} s must be a height in metres", e.at);
            }
            e.layer = s.at("layer").get<float>();
        }
        d.schedule.push_back(std::move(e));
    }
    // A stable order by time; entries at the same second keep their file order.
    std::stable_sort(d.schedule.begin(), d.schedule.end(),
                     [](const ScheduleEntry& a, const ScheduleEntry& b) { return a.at < b.at; });
    return d;
}

json crowdToJson(const CrowdDesc& d) {
    json j = json::object();
    const CrowdDesc defaults;
    const auto surfaceJson = [](const SurfaceDesc& s) {
        const nav::NavMeshSettings& n = s.navmesh;
        return json{{"backend", s.backend}, {"bounds", s.bounds}, {"cellSize", n.cellSize},
                    {"cellHeight", n.cellHeight}, {"agentHeight", n.agentHeight}, {"agentRadius", n.agentRadius},
                    {"agentClimb", n.agentClimb}, {"maxSlope", n.maxSlopeDegrees}, {"tileCells", n.tileCells},
                    {"threads", n.threads}};
    };
    // ADR-3276: navmesh settings chosen while the grid is in use are kept for the day the navmesh is.
    if (json surface = surfaceJson(d.surface); surface != surfaceJson(defaults.surface)) {
        j["surface"] = std::move(surface);
    }
    if (d.pathsPerStep != defaults.pathsPerStep) {
        j["pathsPerStep"] = d.pathsPerStep;
    }
    if (d.threads != defaults.threads) {
        j["threads"] = d.threads;
    }
    if (!d.portals.empty()) {
        json portals = json::array();
        for (const PortalDesc& p : d.portals) {
            portals.push_back({{"a", vec2Json(p.a)}, {"b", vec2Json(p.b)}, {"approach", p.approach}, {"slice", p.slice},
                               {"holdBack", p.holdBack}});
        }
        j["portals"] = portals;
    }
    if (!d.walls.empty()) {
        json walls = json::array();
        for (const WallDesc& w : d.walls) {
            json pts = json::array();
            for (const glm::vec2& p : w.points) {
                pts.push_back(vec2Json(p));
            }
            walls.push_back({{"points", pts}, {"thickness", w.thickness}, {"height", w.height}, {"base", w.base}});
        }
        j["walls"] = walls;
    }
    json groups = json::array();
    for (const GroupDesc& g : d.groups) {
        json o = {{"name", g.name},
                  {"radius", g.radius},
                  {"speed", json::array({g.speedMin, g.speedMax})},
                  {"speedBuckets", g.speedBuckets},
                  {"maxSpeed", g.maxSpeed},
                  {"neighbourDist", g.neighbourDist},
                  {"maxNeighbours", g.maxNeighbours},
                  {"timeHorizon", g.timeHorizon},
                  {"turnRate", g.turnRate},
                  {"seed", g.seed},
                  {"gait", entity::gaitToJson(g.gait)},
                  {"clips", {{"idle", g.idleClip}, {"walk", g.walkClip}, {"run", g.runClip}}}};
        groups.push_back(std::move(o));
    }
    if (!groups.empty()) {
        j["groups"] = groups;
    }
    json schedule = json::array();
    for (const ScheduleEntry& e : d.schedule) {
        json o = {{"at", e.at}, {"group", e.group}, {"command", commandKindName(e.command)}};
        if (!e.points.empty()) {
            json pts = json::array();
            for (const glm::vec2& p : e.points) {
                pts.push_back(vec2Json(p));
            }
            o["points"] = pts;
        }
        if (e.area) {
            o["area"] = {{"center", vec2Json(e.area->center)}, {"halfExtents", vec2Json(e.area->halfExtents)}};
        }
        if (e.command != CommandKind::Hold) {
            o["policy"] = policyName(e.policy);
            o["arriveRadius"] = e.arriveRadius;
        }
        if (e.face) {
            o["face"] = vec2Json(*e.face);
        }
        if (e.stagger > 0.0f) {
            o["stagger"] = e.stagger;
        }
        if (e.command == CommandKind::Wander) {
            o["dwell"] = json::array({e.dwellMin, e.dwellMax});
        }
        if (e.command == CommandKind::Formation) {
            o["formation"] = {{"shape", formationShapeName(e.shape)}, {"spacing", e.spacing}};
        }
        if (e.arrivalClips) {
            if (e.arrivalClips->size() == 1) {
                o["clip"] = e.arrivalClips->front();
            } else {
                o["clips"] = *e.arrivalClips;
            }
        }
        if (e.layer) {
            o["layer"] = *e.layer;
        }
        schedule.push_back(std::move(o));
    }
    if (!schedule.empty()) {
        j["schedule"] = schedule;
    }
    return j;
}

} // namespace avgen::crowd
