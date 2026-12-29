// ADR-2152: the scene document's typing table (`schemas/avgen-scene.schema.json`).
//
// One entry per key of `kSceneKeys`, `kEnvironmentKeys`, `kSkyKeys`, `kAuthoredLightKeys` and the
// light rig's two lists. Each was typed by reading what `Composition::fromJsonImpl` (or the reader it
// hands the block to) does with the key; a block the Engine API PoC does not need is
// `x-avgen-untyped`. The `post` block's entries are generated from `scene::postFileKeys()`.
//
// "Valid" means the engine reads the value as written, without refusing it or warning about it. A
// value the parser silently ignores (a three-element colour written with four) is outside the type
// even though the file still loads.

#include "api/schema_types.hpp"

#include "scene/composition.hpp"
#include "scene/importance.hpp"
#include "scene/light_rig.hpp"
#include "scene/post_settings.hpp"
#include "scene/procedural.hpp"
#include "scene/scene_types.hpp"

#include "contact/rules.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace avgen::api {
namespace {

using namespace typing;

template <typename E, typename NameFn>
json namesOf(std::span<const E> values, NameFn name) {
    std::vector<std::string> out;
    for (const E v : values) {
        out.emplace_back(name(v));
    }
    return oneOfNames(out);
}

std::vector<std::string> keysOf(std::span<const std::string_view> keys) {
    return {keys.begin(), keys.end()};
}

json lightTypes() { return namesOf(scene::allLightTypes(), scene::lightTypeName); }
json lightRoles() { return namesOf(scene::allLightRoles(), scene::lightRoleName); }

json lightRigValue(std::string_view where) {
    return anyOf({string("a light rig file, relative to the scene file"), ref("lightRig")},
                 std::string("A light rig (ADR-033): a file path or the rig itself") + std::string(where));
}

void add(std::vector<TypingEntry>& out, std::string pointer, json fragment, bool writtenBack = true,
         std::string note = {}) {
    out.push_back({std::move(pointer), std::move(fragment), writtenBack, std::move(note)});
}

// ---- what answers a contact (contact::rulesFromJson, ADR-3238) ---------------------------------------------

json contactNames(const char* docs) {
    return described(anyOf({string(), arrayOf(string())}), docs);
}

json contactsBlock() {
    json responses = json::object();
    json budgets = json::object();
    for (const contact::ResponseDesc& d : contact::responseKinds()) {
        json fields = json::object();
        for (const contact::FieldDesc& f : d.fields) {
            switch (f.kind) {
            case contact::FieldKind::Number: fields[f.name] = range(number(f.docs), f.least, f.most); break;
            case contact::FieldKind::Color: fields[f.name] = numbers(3, f.docs); break;
            case contact::FieldKind::Choice: fields[f.name] = oneOfNames(std::vector<std::string>(f.choices.begin(), f.choices.end()), f.docs); break;
            case contact::FieldKind::Text: fields[f.name] = string(f.docs); break;
            }
        }
        responses[d.name] = described(object(fields, "refuse"), d.docs);
        if (d.featured > 0) {
            budgets[d.name] = object({{"featured", atLeast(integer("at once, for characters"), 0)}, {"crowd", atLeast(integer("at once, for crowds"), 0)}}, "refuse");
        }
    }
    json surface = object({{"name", string("The surface's name, as rules use it")},
                           {"match", object({{"material", contactNames("A word of the material's name")},
                                             {"node", contactNames("A word of the node's name")},
                                             {"tag", contactNames("A tag of the node")}},
                                            "refuse")}},
                          "refuse", {"name", "match"});
    json when = object({{"kind", contactNames("foot, hand, body, object, landing")},
                        {"with", contactNames("ground, water, plant, character, object")},
                        {"surface", contactNames("What it is made of")},
                        {"entity", contactNames("Who touches; 'visitor*' is every name that begins so")},
                        {"other", contactNames("What is touched, by node")},
                        {"minIntensity", range(number("only as hard as this"), 0, 1)}},
                       "refuse");
    json rule = object({{"name", string("The rule's name")},
                        {"when", when},
                        {"do", arrayOf(object(responses, "refuse"), "One response each")},
                        {"enabled", boolean("false keeps the rule and stops it")}},
                       "refuse", {"name", "do"});
    json change = object({{"rule", string("The rule it changes")},
                          {"shot", string("A shot of the sequence; or from and to")},
                          {"from", atLeast(number("seconds"), 0)},
                          {"to", atLeast(number("seconds"), 0)},
                          {"entity", string("Only for this one")},
                          {"enabled", boolean("On or off there")},
                          {"set", untyped("{\"glow.radius\": 2}: a response and a setting of it")}},
                         "refuse", {"rule"});
    return described(object({{"surfaces", arrayOf(surface, "The first whose match fits names what is touched")},
                             {"rules", arrayOf(rule)},
                             {"overrides", arrayOf(change, "Later ones win")},
                             {"crowd", contactNames("Characters that count as a crowd; a crowd group's people always do")},
                             {"budgets", object(budgets, "refuse")},
                             {"sound", object({{"on", boolean("false silences every contact sound")},
                                               {"level", range(number("dB, all of them down from their place"), contact::kSoundLevelLeast, 0)}},
                                              "refuse")}},
                            "refuse"),
                     "ADR-3238: what answers a contact. Contacts are noted without it; plants bend without it.");
}

// ---- the navigated crowd (crowd::crowdFromJson) ----------------------------------------------------------

json crowdBlock() {
    const json xz = numbers(2, "[x, z] in metres");
    const json area = object({{"center", xz}, {"halfExtents", numbers(2, "Half the area's size, [x, z]")}}, "drop", {"center"});
    json surface = object({{"backend", oneOfNames(std::vector<std::string>{"grid", "navmesh"},
                                                  "grid: the terrain's NavGrid; navmesh: built from the scene's static geometry (ADR-2221)")},
                           {"bounds", atLeast(number("navmesh: only geometry within this XZ half-size of the origin; 0 = all"), 0)},
                           {"cellSize", range(number("navmesh voxel size"), 0.05, 2)},
                           {"cellHeight", range(number(), 0.05, 2)},
                           {"agentHeight", atLeast(number(), 0.2)},
                           {"agentRadius", atLeast(number(), 0.05)},
                           {"agentClimb", atLeast(number(), 0)},
                           {"maxSlope", range(number("degrees"), 0, 89)},
                           {"tileCells", range(integer(), 16, 512)},
                           {"threads", range(integer(), 1, 64)}},
                          "warn");
    json portal = object({{"a", xz}, {"b", xz},
                          {"approach", atLeast(number("metres either side within which agents are managed"), 1)},
                          {"slice", atLeast(number("seconds one direction may keep the door"), 0.5)},
                          {"holdBack", atLeast(number("metres from the door a held agent waits"), 0.5)}},
                         "drop", {"a", "b"});
    json wall = object({{"points", described({{"type", "array"}, {"items", xz}, {"minItems", 2}}, "The polyline, [x, z] points")},
                        {"thickness", atLeast(number(), 0.05)},
                        {"height", atLeast(number(), 0.1)},
                        {"base", number("world y of the wall's foot")}},
                       "drop", {"points"});
    json group = object({{"name", string("The animation.crowd its member nodes carry")},
                         {"radius", atLeast(number(), 0.05)},
                         {"speed", numbers(2, "Cruise speed range [min, max], m/s")},
                         {"speedBuckets", range(integer(), 1, 16)},
                         {"maxSpeed", number("what avoidance may use to get out of the way")},
                         {"neighbourDist", atLeast(number(), 0.5)},
                         {"maxNeighbours", range(integer(), 1, 32)},
                         {"timeHorizon", atLeast(number(), 0.25)},
                         {"turnRate", atLeast(number("rad/s"), 0.5)},
                         {"seed", integer()},
                         {"gait", untyped("entity::gaitFromJson")},
                         {"clips", object({{"idle", string()}, {"walk", string()}, {"run", string()}}, "drop")}},
                        "drop", {"name"});
    json entry = object({{"at", atLeast(number("timeline seconds"), 0)},
                         {"group", string("A group declared above")},
                         {"command", oneOfNames(std::vector<std::string>{"goto", "wander", "hold", "formation"})},
                         {"points", arrayOf(xz, "Destination points, [x, z]")},
                         {"area", area},
                         {"policy", oneOfNames(std::vector<std::string>{"spread", "index"})},
                         {"arriveRadius", atLeast(number(), 0.05)},
                         {"face", xz},
                         {"stagger", atLeast(number("seconds over which departures are spread"), 0)},
                         {"dwell", numbers(2, "wander: seconds at each point, [min, max]")},
                         {"clip", string("what members do at the destination: a clip name; empty releases them to cues")},
                         {"clips", arrayOf(string("a clip name"), "what members do at the destination: one drawn per member (seeded)")},
                         {"layer", number("the walkable layer (a height, metres) the destination is on; unset: the surface's default")},
                         {"formation", object({{"shape", oneOfNames(std::vector<std::string>{"line", "column", "wedge", "cluster"})},
                                               {"spacing", range(number("metres between slots"), 0.5, 10)}},
                                              "drop")}},
                        "drop", {"group"});
    json block = object({{"surface", surface},
                         {"portals", arrayOf(portal)},
                         {"walls", arrayOf(wall)},
                         {"groups", arrayOf(group)},
                         {"schedule", arrayOf(entry, "Time-keyed commands; kept in time order, entries at one second in file order")},
                         {"pathsPerStep", atLeast(integer("path queries served per step: a count, never a time budget"), 1)},
                         {"threads", range(integer("avoidance threads; any value gives the same bits"), 1, 64)}},
                        "warn");
    return described(std::move(block),
                     "ADR-2225: the navigated crowd. Groups' members are the nodes whose animation.crowd names the group; "
                     "commands are document data keyed by time, so a seek equals a play.");
}

// ---- the document root (kSceneKeys) ----------------------------------------------------------------

void rootEntries(std::vector<TypingEntry>& e) {
    add(e, "/format", constant(scene::Composition::kFormatName));
    add(e, "/version", described(constant(scene::Composition::kFormatVersion), "Any other version is refused."));
    add(e, "/name", string("Defaults to the file's stem."));
    add(e, "/camera", ref("camera"));
    add(e, "/cameraDirection", untyped("The scene's camera rig and shots (CameraDirection::fromJson)."));
    add(e, "/lightRig", lightRigValue("; the environment's wins when both name one"), false,
        "written back as environment.lightRig, which the parser also reads");
    add(e, "/lights", arrayOf(ref("light"), "Authored lights (ADR-278); each registers lights/<id>/* parameters."),
        false, "an empty list is written as absent, which means the same");
    add(e, "/navBodyRadius", range(number("Metres; 0 keeps the navigator's default."), 0, 40));
    add(e, "/navCellSize", range(number("Metres; 0 disables pathfinding."), 0, 64));
    add(e, "/navWadeDepth", range(number("Metres; 0 stops walkers at the water."), 0, 8));
    add(e, "/wind", described(object({}, "drop"), "The weather (ADR-055); its keys are not typed yet."));
    e.back().fragment["x-avgen-untyped"] = true;
    add(e, "/post", ref("post"));
    add(e, "/environment", ref("environment"));
    add(e, "/composition", untyped("The 2D composition layer (CompositionData::fromJson)."));
    add(e, "/heroes", untyped("Hero points (world::HeroPoint)."), false,
        "an empty list is written as absent, which means the same");
    add(e, "/effects",
        untyped("Authored world effects (ADR-702). A `volume` effect is a box holding a grid, with its own colour, glow and "
                "shadow beside the scene's fog (ADR-3176): `parameters.grid` names a field that reads a grid "
                "(`parameters.temperatureGrid` an optional second), and the box, density, colour, glow and self shadow are "
                "its other parameters."));
    add(e, "/entityProfiles", string("An entity profile file, relative to the scene file."));
    add(e, "/entities", untyped("Entities (entity::entitiesFromJson)."), false,
        "an empty list is written as absent, which means the same");
    add(e, "/fields", untyped("Spatial fields (entity::fieldsFromJson)."));
    add(e, "/staging", untyped("Staging (stage::stagingFromJson)."));
    add(e, "/graph", untyped("A procedural graph file or document."));
    add(e, "/grids", untyped());
    add(e, "/materialPrograms", untyped());
    add(e, "/nodes", arrayOf(ref("node"), "The scene's objects, in order."));
    add(e, "/worldEvents", untyped());
    add(e, "/ecosystem", untyped("ADR-1200."));
    add(e, "/astral", untyped("ADR-1221."));
    add(e, "/clouds", untyped("ADR-1289."));
    add(e, "/attractorWorld", untyped("ADR-1850."));
    add(e, "/flight", untyped("ADR-1956."));
    add(e, "/meshWire", untyped("ADR-1862."));
    add(e, "/corruption", untyped("ADR-1873."));
    add(e, "/lunarWorld", untyped("ADR-1882."));
    add(e, "/portal", untyped("ADR-1879."));
    add(e, "/portals", untyped("ADR-1895; needs `portal`."));
    add(e, "/looks", untyped("ADR-1886: named parameter looks by portal crossing."));
    // ---- 115 (ADR-2225): the navigated crowd, typed from what `crowd::crowdFromJson` reads and refuses.
    add(e, "/crowd", crowdBlock());
    add(e, "/contacts", contactsBlock());
}

// ---- environment (kEnvironmentKeys) and its sky (kSkyKeys) ------------------------------------------

void environmentEntries(std::vector<TypingEntry>& e) {
    const auto env = [&](const char* key, json fragment, bool writtenBack = true, std::string note = {}) {
        add(e, std::string("/environment/") + key, std::move(fragment), writtenBack, std::move(note));
    };
    env("map", string("An HDR environment map, relative to the scene file."));
    env("lightRig", lightRigValue(""));
    env("intensity", number("Image-based lighting strength."));
    env("stylized", boolean());
    for (const char* key : {"rotation", "skyIntensity", "skyBloom", "ecologyLight", "ecologyLightRange",
                            "ecologyGlowCell", "ecologyPoolReach", "ecologyPoolFaintest", "fogHeightAmount",
                            "styledAmbientFloor", "waterSurface"}) {
        env(key, number());
    }
    env("fogSky", range(number("Clamped to 0..1."), 0, 1));
    env("fogSkyDistance", atLeast(number("Metres; 0 is automatic."), 0));
    env("fogSkyBeyond", atLeast(number(), 0));
    env("dayNight", untyped("The day/night cycle (ADR-343)."));
    env("skyTint", vec3("ADR-2103."));
    for (const char* key : {"skybox", "proceduralSkyBackground", "lightFromEnvironment", "fallbackAmbient",
                            "ambientOcclusion", "contactShadows", "depthPrepass", "glossyReflections"}) {
        env(key, boolean());
    }
    for (const char* key : {"fogColor", "background", "styledSkyAmbient", "styledGroundAmbient"}) {
        env(key, vec3("Linear RGB; any other shape is ignored."));
    }
    for (const char* key : {"fogSpectral", "waterDownwelling"}) {
        env(key, vec3());
    }
    for (const char* key : {"volumeDensity", "fogHeight", "fogHeightFalloff", "fogUpperDensity", "fogHeightCurve",
                            "fogGroundFollow", "fogPooling", "horizonDensity", "volumeShadowStrength",
                            "volumeScattering", "volumeAbsorption", "volumeAnisotropy", "volumeLocalLights",
                            "volumeNoise", "volumeNoiseScale", "volumeNoiseSpeed", "volumeEmission",
                            "volumeMaxDistance", "shadowCasterReach", "aoFadeStart", "aoFadeEnd",
                            "aoRadius", "horizonFill"}) {
        env(key, number());
    }
    env("shadowRange",
        number("How far from the camera the sun's or moon's shadows reach, in metres. Leave it unset (0): the engine picks a "
               "reach that keeps far shadows sharp enough. Set it only when the whole subject is farther away than the "
               "shadows reach. A longer reach makes every shadow coarser."));
    env("shadowSplitLambda",
        number("How the shadow zones share the distance: 1 gives the near ones the most detail, 0 makes them equally long. "
               "Leave it unset: the engine's own split suits most views. Lower it a little when the shadows of small things "
               "in the middle distance are missing or fade in as the camera comes closer; near shadows get softer."));
    env("tileDynamics", untyped("ADR-1953."));
    env("volumetricLight",
        described(object({{"enabled", boolean()},
                          {"distance", range(number("Metres the froxel grid carries the air; clamped to 1..20000."), 1,
                                             20000)},
                          {"intensity", atLeast(number("Multiplies the light the air scatters."), 0)},
                          {"region",
                           described(object({{"shape", oneOfNames(std::vector<std::string>{"none", "box", "ellipsoid"})},
                                             {"center", vec3("World metres.")},
                                             {"halfExtent", vec3("Half the box's size, or the ellipsoid's semi-axes.")},
                                             {"edge", atLeast(number("Metres over which the air fades out inward from "
                                                                     "the boundary; 0 is a hard edge."),
                                                              0)}},
                                            "warn-drop"),
                                     "A local volume: the environment's air exists only inside it (volumetrics B3).")},
                          {"cloudDepth",
                           boolean("The air behind a cloud is not drawn over it; off by default (volumetrics E-V2).")}},
                         "warn-drop"),
                  "Volumetric lighting (ADR-2210): the froxel grid lights the environment's own air."));
    env("bands", untyped("Reflection bands (ADR-1151)."));
    env("vortex", untyped("The pre-ADR-387 vortex, read and converted into an effect."), false,
        "migrated to an effect instance in `effects` (ADR-441); not written back here");
    env("shadowCascades",
        atLeast(integer("The least number of shadow zones for the sun or moon, 1 to 4. The view is split by distance into "
                        "zones, each with its own shadow map, finest near the camera. Leave it unset (0): the quality level "
                        "picks the number, and a lower number here changes nothing. Ask for more only for a large view; each "
                        "zone costs about half a millisecond. With too few, small shadows are missing far away and fade in "
                        "as the camera comes closer. More than 4 is read as 4."),
                0));
    env("shadowResolution",
        anyOf({constant(0), range(integer(), 256, 8192)}, "0 = the quality tier, or 256..8192 texels (ADR-1867)."));
    env("volumeSteps", integer("Clamped to 4..256."));
    env("volumeShadowSteps", integer("Clamped to 0..16."));
    env("volumeJitter", range(number("Clamped to 0..1."), 0, 1));
    env("volumeDensityField", string("A field name."));
    env("volumeColorField", string("A field name."));
    env("sky", ref("sky"));

    const auto sky = [&](const char* key, json fragment) {
        add(e, std::string("/environment/sky/") + key, std::move(fragment));
    };
    for (const char* key : {"enabled", "background", "useKeyLight"}) {
        sky(key, boolean());
    }
    for (const char* key : {"zenithColor", "horizonColor", "groundColor", "sunColor", "sunDirection"}) {
        sky(key, vec3("Any other shape is ignored."));
    }
    for (const char* key : {"haze", "sunIntensity", "sunSize", "sunGlow", "intensity"}) {
        sky(key, number());
    }
    sky("cirrus", untyped("ADR-1864."));
}

// ---- authored lights (kAuthoredLightKeys) and the light rig (rigFileKeys, rigLightKeys) -------------

void lightEntries(std::vector<TypingEntry>& e) {
    const auto light = [&](const char* key, json fragment) {
        add(e, std::string("/lights/*/") + key, std::move(fragment));
    };
    light("name", string("Required and non-empty: the light's identity in reports and parameter paths."));
    light("id", string("The parameter-path id, when it has stopped matching the name (after a rename)."));
    light("type", lightTypes());
    light("role", lightRoles());
    light("node", string("A node this light rides on."));
    for (const char* key : {"position", "direction", "up", "color"}) {
        light(key, vec3());
    }
    light("intensity", atLeast(number(), 0));
    for (const char* key : {"temperature", "tint", "range", "width", "height", "radius", "shadowStrength",
                            "shadowBias", "softness", "volumetric", "flicker", "flickerRate"}) {
        light(key, number());
    }
    light("innerCone", number("Degrees."));
    light("outerCone", number("Degrees."));
    light("angularRadius", number("Degrees, 0-45: a directional light's angular radius (the sun's or the moon's size) as "
                                  "the path tracer sees it, so its shadows soften with distance; 0 (the default) is a "
                                  "perfect direction. The raster ignores it."));
    for (const char* key : {"castsShadow", "contactShadow", "diffuseOnly", "specularOnly", "enabled",
                            "volumetricShadow"}) {
        light(key, boolean());
    }

    const auto rig = [&](const char* key, json fragment) {
        add(e, std::string("/lightRig/") + key, std::move(fragment));
    };
    rig("format", constant("avgen-lightrig"));
    {
        json version = integer("A version newer than 1 is refused.");
        version["maximum"] = 1;
        rig("version", std::move(version));
    }
    rig("name", string());
    rig("description", string());
    rig("keyIntensity", number());
    rig("ambientIntensity", number());
    rig("ambientColor", vec3());
    rig("ambientTemperature", number());
    rig("lights", arrayOf(ref("rigLight")));

    const auto rl = [&](const char* key, json fragment) {
        add(e, std::string("/lightRig/lights/*/") + key, std::move(fragment));
    };
    rl("name", string());
    rl("type", lightTypes());
    rl("role", lightRoles());
    rl("azimuth", number("Degrees from the camera's view direction about the subject's up axis."));
    rl("elevation", number("Degrees above the horizon."));
    rl("distance", number("Subject radii."));
    rl("size", number("Subject radii."));
    rl("cone", number("Spot cone, degrees."));
    for (const char* key : {"intensity", "temperature", "tint", "aspect", "shadowStrength", "softness", "volumetric"}) {
        rl(key, number());
    }
    rl("color", vec3());
    for (const char* key : {"castsShadow", "contactShadow", "followCamera"}) {
        rl(key, boolean());
    }
}

// ---- post (generated from scene::postFileKeys) --------------------------------------------------------

std::vector<std::string> postKeys() {
    std::vector<std::string> out;
    for (const scene::PostFileKey& k : scene::postFileKeys()) {
        out.emplace_back(k.key);
    }
    return out;
}

void postEntries(std::vector<TypingEntry>& e) {
    for (const scene::PostFileKey& k : scene::postFileKeys()) {
        json fragment;
        switch (k.type) {
        case scene::PostKeyType::Number: fragment = number(); break;
        case scene::PostKeyType::Boolean: fragment = boolean(); break;
        case scene::PostKeyType::Vec3: fragment = vec3(); break;
        case scene::PostKeyType::Vec2: fragment = numbers(2); break;
        case scene::PostKeyType::UnsignedInteger: fragment = atLeast(integer(), 0); break;
        }
        add(e, "/post/" + std::string(k.key), std::move(fragment));
    }
}

// ---- the keys ADR-2151 found a save does not keep, below any key list --------------------------------

void detailEntries(std::vector<TypingEntry>& e) {
    add(e, "/nodes/*/<unknown>", untyped(), false,
        "a node key the parser does not read is dropped on save (only `_` keys are kept): nodes have no key list "
        "yet (ADR-2151, reported)");
    add(e, "/nodes/*/world/biomes", untyped(), false,
        "an empty list is written as absent, and a world read without the key gets the default biomes "
        "(src/world/world_map.cpp worldMapToJson; ADR-2151, reported)");
}

// ---- authored $defs --------------------------------------------------------------------------------

json cameraDef() {
    return object({{"distance", number("Orbit distance; 0 or less fits the bounds.")},
                   {"height", number()},
                   {"orbitSpeed", number()},
                   {"orbitPivotWeight", range(number("Clamped to 0..1 (ADR-1123)."), 0, 1)},
                   {"orbitPivot", vec3()},
                   {"mode", range(integer("0..3; clamped."), 0, 3)},
                   {"journey", untyped("ADR-1042.")},
                   {"spline", string("A spline node the camera rides.")},
                   {"position", vec3()},
                   {"target", vec3()},
                   {"fov", number("Degrees.")},
                   {"near", atLeast(number("ADR-1058; 0 is automatic."), 0)},
                   {"far", atLeast(number("ADR-1280; 0 is automatic."), 0)}},
                  "drop");
}

json materialDef() {
    // The reader's keys (procedural `material`, and a node's `material` on terrain and orb nodes).
    // Optics (readMaterialOptics), toon and wire are named and left untyped.
    return object({{"baseColor", vec3()},
                   {"emissiveColor", vec3()},
                   {"opacity", number()},
                   {"emissiveIntensity", number()},
                   {"roughness", number()},
                   {"metallic", number()},
                   {"doubleSided", boolean("Procedural only.")},
                   {"unlit", boolean("Procedural only.")},
                   {"alphaCutoff", number("Procedural only.")},
                   {"baseColorTexture", string("Procedural only.")},
                   {"program", string()},
                   {"alphaMode", oneOfNames(std::vector<std::string>{"opaque", "mask", "blend"})},
                   {"thinFilm", untyped()},
                   {"anisotropy", untyped()},
                   {"refraction", untyped()},
                   {"toon", untyped("ADR-1071.")},
                   {"wire", untyped("ADR-1073.")}},
                  "drop");
}

// How a model, or a scatter of one, sways in the scene wind (wind::motionFromJson). The scene's `wind` must be on.
json motionDef() {
    return described(
        object({{"preset", described(oneOfNames(std::vector<std::string>{"tree"}),
                                     "Start from a whole tree's sway: a slow lean of about 4% of its height at unit "
                                     "wind, soft limit 12%. The keys beside it override it. Saved as the numbers.")},
                {"windSensitivity", atLeast(number("How much of the wind it catches; 0 (the default) stands still."), 0)},
                {"tipAmplitude", atLeast(number("Tip travel at unit wind, as a fraction of its height."), 0)},
                {"gustResponse", atLeast(number("How much of a gust it takes on top of the steady flow."), 0)},
                {"stiffness", number("Greater than 0. Bends less and rings faster.")},
                {"mass", number("Greater than 0. Weight at the tip: rings slower. With stiffness it sets the sway's rate.")},
                {"damping", atLeast(number("How fast it settles: low keeps ringing, 1 stops at once."), 0)},
                {"bendLimit", atLeast(number("Most the tip may travel, as a fraction of its height."), 0)},
                {"bendCurve", number("Where along its height it bends: 1 the whole stem, 3 mostly the tip.")},
                {"amplitudeVariance", range(number("How much one copy's sway differs from the next (+- fraction)."), 0, 1)},
                {"givesWay", atLeast(number("How far it leans from a body passing through it: 1 (the default) as far as a plant of its height would, 0 not at all."), 0)},
                {"simulate", untyped("Scatters only: which plants near the camera are simulated rather than evaluated.")}},
               "drop"),
        "Sway in the scene wind: the whole model bends about its root, every mesh of it together; copies apart sway "
        "out of step. On a gltf or group node, or in a procedural block (a scatter of a model). Live as "
        "nodes/<name>/sway/<key> on a node.");
}

// A hero tree's limbs moving on their own (Composition's LimbWindSettings).
json limbsDef() {
    return json{{"type", "object"},
                {"additionalProperties", false},
                {"properties",
                 {{"strength", atLeast(number("How hard the wind drives the limbs; 0 stands still. Default 1."), 0)},
                  {"maxBend", atLeast(number("Degrees one joint may bend; a chain of joints compounds it. Default 4."), 0)}}},
                {"description",
                 "A skinned tree model (an armature over trunk and limbs, branches and foliage weighted to their limb) "
                 "whose bones the scene wind drives through spring physics instead of a clip: limbs move on their own "
                 "and carry what hangs from them. Joint names containing trunk, limb or branch set the tier; otherwise "
                 "the hierarchy does. Live as nodes/<name>/limbs/strength and limbs/maxBend. An unknown key is "
                 "refused."}};
}

json kindsExcept(std::initializer_list<scene::NodeKind> typed) {
    std::vector<std::string> names;
    for (const scene::NodeKind k : scene::allNodeKinds()) {
        if (std::find(typed.begin(), typed.end(), k) == typed.end()) {
            names.emplace_back(scene::nodeKindName(k));
        }
    }
    return oneOfNames(names);
}

// A gltf node's `materialTextures` (Composition's materialTexturesFromJson): glTF material name -> its maps. An unknown key
// in a set is refused by the reader, so the set is closed here too.
json gltfMaterialTextures() {
    json file{{"type", "object"},
              {"additionalProperties", false},
              {"properties", {{"asset", string("An 8-bit PNG, JPEG or TGA in the project, relative to the scene file or an asset:// id")}}},
              {"required", json::array({"asset"})}};
    json set{{"type", "object"},
             {"additionalProperties", false},
             {"properties",
              {{"baseColor", described(file, "Colour, sRGB")},
               {"normal", described(file, "Tangent-space normal map")},
               {"orm", described(file, "Packed: R occlusion, G roughness, B metallic. Not with occlusion, roughness or metallic")},
               {"occlusion", described(file, "Single-channel; packed with roughness and metallic at load (one size)")},
               {"roughness", described(file, "Single-channel")},
               {"metallic", described(file, "Single-channel")},
               {"emissive", described(file, "Emission colour, sRGB")},
               {"height", described(file, "Height map, white high and black low: the surface is drawn with parallax (ADR-3147)")},
               {"heightDepth", range(number("Metres from the height map's white to its black; default 0.02 when a height map is set"),
                                     0, scene::kMaxHeightDepth)},
               {"uvScale", anyOf({range(number(), 0, 1024), numbers(2)}, "Tiles per UV unit: a number or [u, v], above 0, at most 1024")},
               {"normalConvention", oneOfNames(std::vector<std::string>{"opengl", "directx"}, "directx flips the green channel on load")}}}};
    return described({{"type", "object"}, {"additionalProperties", std::move(set)}},
                     "glTF material name -> the image files that replace its maps (ADR-3110). Written by material.set_textures.");
}

// A terrain node's `materialTextures` (ADR-3120, ADR-3150): the sets are "ground" and "rock". Closed, as the reader is.
json terrainMaterialTextures() {
    json file{{"type", "object"},
              {"additionalProperties", false},
              {"properties", {{"asset", string("An 8-bit PNG, JPEG or TGA in the project, relative to the scene file or an asset:// id")}}},
              {"required", json::array({"asset"})}};
    json common{{"baseColor", described(file, "Colour, sRGB, triplanar in world space")},
                {"normal", described(file, "Tangent-space normal map")},
                {"orm", described(file, "Packed: R occlusion, G roughness, B metallic")},
                {"height", described(file, "Height map, white high and black low; needs baseColor (it rides in the colour "
                                           "map). Rock meets ground by height, and the ground is drawn with depth up close")},
                {"heightDepth", range(number("Metres from the height map's white to its black; default 0.02"), 0,
                                      scene::kMaxHeightDepth)},
                {"normalConvention", oneOfNames(std::vector<std::string>{"opengl", "directx"}, "directx flips the green channel on load")},
                {"tileMetres", range(number("One tile's size in metres; default 4"), 0.1, 1000)},
                {"antiTiling", range(number("How strongly repetition is hidden; default 0.6, 0 a plain repeat"), 0, 1)}};
    json rock = common;
    rock["slope"] = described(numbers(2), "[low, high] steepness over which ground gives way to rock; default [0.28, 0.5], "
                                          "0 <= low < high <= 4");
    rock["cover"] = range(number("How much rock shows through flat ground where its height map stands above the "
                                 "ground's; default 0 (slopes only)"),
                          0, 1);
    rock["blendSoftness"] = range(number("How soft the edge where rock meets ground is; default 0.15"), 0.01, 1);
    const auto set = [](json properties) {
        return json{{"type", "object"}, {"additionalProperties", false}, {"properties", std::move(properties)}};
    };
    return described({{"type", "object"},
                      {"additionalProperties", false},
                      {"properties", {{"ground", set(std::move(common))}, {"rock", set(std::move(rock))}}}},
                     "The ground drawn from tileable maps: \"ground\" everywhere, \"rock\" by slope and, with height "
                     "maps, by height. At most 4 maps across both, height maps not counted. Written by "
                     "material.set_textures.");
}

json nodeDef() {
    using scene::NodeKind;
    // Keys every kind reads. Typed where the PoC needs them; the rest are named and untyped.
    json common = {
        {"name", string("Sanitised (`.`, `/` and space become `_`) and made unique.")},
        {"kind", namesOf(scene::allNodeKinds(), scene::nodeKindName)},
        {"asset", string("A path relative to the scene file, or an asset:// id.")},
        {"parent", string("Another node's name.")},
        {"position", vec3()},
        {"rotation", vec3("Euler degrees. Written back as Euler degrees from a quaternion (ADR-2151).")},
        {"scale", vec3()},
        {"visible", boolean()},
        {"locked", boolean()},
        {"castsShadow", boolean("ADR-1547.")},
        {"tint", vec3("Declaring one registers nodes/<name>/tint (ADR-1044).")},
        {"emissiveBoost", number()},
        {"roughnessScale", number()},
        {"opacity", range(number(), 0, 1)},
        {"importance", namesOf(scene::allImportances(), scene::importanceName)},
        {"temporalSlot", range(integer("ADR-1934."), 0, 16)},
        {"tags", arrayOf(string(), "Non-empty strings.")},
        {"program", string("ADR-1572.")},
        {"material", ref("material")},
        {"journey", untyped("ADR-1042: {distance}.")},
        {"bob", string("A cloud formation's name (ADR-2112).")},
        {"energy", untyped()},
        {"wind", untyped()},
        {"canopySource", untyped()},
        {"canopyFrom", untyped()},
        {"vortexAttractor", untyped()},
        {"vortexReach", untyped()},
        {"float", untyped()},
        {"procedural", ref("procedural")},
    };
    json gltf = {{"kind", constant("gltf")},
                 {"lod",
                  json{{"type", "object"},
                       {"additionalProperties", false},
                       {"properties",
                        {{"enabled", boolean()},
                         {"thinning", boolean()},
                         {"hysteresis", number()},
                         {"maxScreenError", number()},
                         {"ratios", arrayOf(number())}}},
                       {"description", "ADR-351; an unknown key is refused."}}},
                 {"motion", ref("motion")},
                 {"limbs", limbsDef()},
                 {"animation", untyped("ADR-086: a skinned character's opening state.")},
                 {"morph",
                  described({{"type", "object"}, {"additionalProperties", number()}},
                            "Morph target name -> weight: overrides the clip's weight for every target of that name "
                            "in the model (names as the file gives them, e.g. Blender's shape keys). Each registers "
                            "nodes/<name>/morph/<target>, so a route can move it.")},
                 {"waterMaterials", untyped("ADR-2020: glTF material name -> water.")},
                 {"materialTextures", gltfMaterialTextures()}};
    json group = {{"kind", constant("group")}, {"motion", ref("motion")}};
    json procedural = {{"kind", constant("procedural")}, {"materialTextures", gltfMaterialTextures()}};
    // A terrain's `world` block is the geography. Only the keys a painted or Houdini-made height needs are typed
    // here; layers, features, biomes and the rest stay the world file's own.
    json terrain = {{"kind", constant("terrain")},
                    {"world",
                     object({{"name", string()},
                             {"seed", atLeast(integer("Unsigned"), 0)},
                             {"size", anyOf({atLeast(number(), 1e-6), numbers(2)},
                                            "Metres the world covers, centred on the node's origin: a number or [x, z]")},
                             {"erosion", range(number(), 0, 1)},
                             {"moistureReach", number()},
                             {"lowlandMoisture", range(number(), 0, 1)},
                             {"baseHeight", number("Metres added to every height; with a height image, the world height of black")},
                             {"seaLevel", number("Metres; the global water plane")},
                             {"heightImage",
                              string("A greyscale image in the project (16-bit PNG, or EXR: its R channel) read as the "
                                     "ground over the whole `size`, row 0 at -Z and column 0 at -X. 0..1 spans "
                                     "`imageHeight` metres above `baseHeight`. Terrain heights, materials, ecology, the "
                                     "camera floor and the fog all follow it. A file that cannot be read refuses the load")},
                             {"imageHeight", range(number("Metres the image's 0..1 spans"), 0.001, 100000)},
                             {"imageBlend", range(number("0 ignores the image, 1 replaces the noise layers with it"), 0, 1)},
                             {"layers", untyped("Noise layers; at imageBlend 1 they no longer shape the ground.")},
                             {"features", untyped("Rivers, lakes, clearings, hills: still applied over a height image.")},
                             {"biomes", untyped()}},
                            "drop")},
                    {"materialTextures", terrainMaterialTextures()}};
    json typedKinds = json::array({
        json{{"properties", gltf}, {"description", "gltf: a glTF asset."}},
        json{{"properties", group}, {"description", "group: an empty transform that parents other nodes."}},
        json{{"properties", procedural}, {"description", "procedural: geometry from the `procedural` block."}},
        json{{"properties", terrain},
             {"x-avgen-untyped", true},
             {"description", "terrain: the ground, from the `world` block (typed here: the keys a height image needs), its "
                             "`materialTextures` (typed) and the node's other blocks (`terrain`, `ecology`, `water`, ...), "
                             "which are not typed."}},
        json{{"properties", {{"kind", kindsExcept({NodeKind::Gltf, NodeKind::Group, NodeKind::Procedural, NodeKind::Terrain})}}},
             {"x-avgen-untyped", true},
             {"description", "Every other kind: its own blocks (world, terrain, scatter, particles, ...) are not typed."}},
    });
    json node = object(std::move(common), "drop", {"kind"});
    node["anyOf"] = std::move(typedKinds);
    node["description"] = "A scene node. A key the parser does not read is dropped on save; `_` keys are kept.";
    return node;
}

// Settings of the kinds that are not typed. The reader takes every kind's settings whichever kind it is and a save
// writes them all, so the typed kind names them too: a key left out here is one an edit is refused for.
json withOtherKinds(json own, const json& others) {
    own.update(others);
    return own;
}

json otherSourceKeys() {
    return {{"asset", string()},
            {"meshBudget", integer()},
            {"tubeRadius", number()},
            {"tubeTaper", number()},
            {"tubeSides", integer()},
            {"tubeSegments", integer()},
            {"tubeTwist", number()},
            {"tubeCaps", boolean()},
            {"curve", untyped()},
            {"generated", untyped()},
            {"generatedPart", integer()},
            {"radius", number()},
            {"height", number()},
            {"radialSegments", integer()},
            {"heightSegments", integer()},
            {"caps", boolean()},
            {"segments", integer()},
            {"rings", integer()},
            {"majorRadius", number()},
            {"minorRadius", number()},
            {"majorSegments", integer()},
            {"minorSegments", integer()},
            {"pointSize", number()},
            {"reference", string()},
            {"fiberLength", number()},
            {"fiberWidth", number()},
            {"fiberTaper", number()},
            {"fiberSegments", integer()},
            {"fiberMinPixels", number()},
            {"text", string()},
            {"textSize", number()},
            {"textDepth", number()},
            {"textTracking", number()},
            {"textAlign", integer()},
            {"textVAlign", integer()},
            {"font", untyped()}};
}

json otherDistributionKeys() {
    using scene::DistributionPlane;
    using scene::OrientationMode;
    std::vector<std::string> planes;
    for (const DistributionPlane p : {DistributionPlane::XZ, DistributionPlane::XY, DistributionPlane::YZ}) {
        planes.emplace_back(scene::distributionPlaneName(p));
    }
    std::vector<std::string> orientations;
    for (const OrientationMode m :
         {OrientationMode::None, OrientationMode::Outward, OrientationMode::Inward, OrientationMode::Tangent}) {
        orientations.emplace_back(scene::orientationModeName(m));
    }
    return {{"start", vec3()},
            {"end", vec3()},
            {"orientAlong", boolean()},
            {"spacing", number()},
            {"gridCount", described({{"type", "array"}, {"items", integer()}, {"minItems", 3}, {"maxItems", 3}}, {})},
            {"gridSpacing", vec3()},
            {"radius", number()},
            {"startAngle", number()},
            {"endAngle", number()},
            {"plane", oneOfNames(planes)},
            {"center", vec3()},
            {"orientation", oneOfNames(orientations)},
            {"radiusGrowth", number()},
            {"turns", number()},
            {"spiralHeight", number()},
            {"spiralAngle", number()},
            {"spline", string()},
            {"splineStart", number()},
            {"splineEnd", number()},
            {"alignToSpline", boolean()},
            {"roll", number()},
            {"splineOffset", vec3()},
            {"generator", untyped()},
            {"points", untyped()}};
}

json proceduralDef() {
    using scene::DistributionKind;
    using scene::PrimitiveKind;
    std::vector<std::string> otherSources;
    for (const PrimitiveKind k : scene::allPrimitiveKinds()) {
        if (k != PrimitiveKind::Box) {
            otherSources.emplace_back(scene::primitiveKindName(k));
        }
    }
    std::vector<std::string> otherDistributions;
    for (const DistributionKind k : scene::allDistributionKinds()) {
        if (k != DistributionKind::Single) {
            otherDistributions.emplace_back(scene::distributionKindName(k));
        }
    }
    json source = anyOf(
        {json{{"type", "object"},
              {"properties",
               withOtherKinds({{"kind", constant(scene::primitiveKindName(PrimitiveKind::Box))},
                               {"size", vec3("Metres.")},
                               {"subdivisions", integer()},
                               {"bevel", number()},
                               {"bevelSegments", integer()}},
                              otherSourceKeys())},
              {"required", {"kind"}},
              {"description", "box: uses size, subdivisions, bevel and bevelSegments. The other keys belong to other "
                              "kinds; a saved scene carries them and a box ignores them."}},
         json{{"type", "object"},
              {"properties", {{"kind", oneOfNames(otherSources)}}},
              {"x-avgen-untyped", true},
              {"description", "Every other primitive kind, untyped."}}},
        "What is placed (SourceSpec).");
    json distribution = anyOf(
        {json{{"type", "object"},
              {"properties",
               withOtherKinds({{"kind", constant(scene::distributionKindName(DistributionKind::Single))},
                               {"count", integer()}},
                              otherDistributionKeys())},
              {"required", {"kind"}},
              {"description", "single: one copy. The other keys belong to other kinds; a saved scene carries them and "
                              "a single copy ignores them."}},
         json{{"type", "object"},
              {"properties", {{"kind", oneOfNames(otherDistributions)}}},
              {"x-avgen-untyped", true},
              {"description", "Every other distribution kind, untyped."}}},
        "Where copies go (Distribution).");
    json props = {{"source", std::move(source)},
                  {"distribution", std::move(distribution)},
                  {"material", ref("material")},
                  {"name", string()},
                  {"partOf", string()},
                  {"visible", boolean()},
                  {"castsShadow", boolean()},
                  {"emissiveField", string()},
                  {"emissiveFieldAmount", number()},
                  {"normalStep", atLeast(number("Metres."), 0)},
                  {"motion", ref("motion")}};
    for (const char* key : {"flatFarRungs", "slabs", "slabFarPixels", "slabSidePixels", "slabEdgeOn",
                            "slabDebugFaces", "sourceTransform", "distributionTransform", "extraLane", "variation",
                            "deformers", "ops", "effectors", "lod", "partMaterials", "materialVariation",
                            "hierarchy", "grammar"}) {
        props[key] = untyped();
    }
    return described(object(std::move(props), "drop"),
                     "Procedural geometry (ProceduralGeometry::fromJson): a source, a distribution and a material. "
                     "Typed for a box placed once; every other source and distribution kind is untyped.");
}

} // namespace

json sceneNodeDefs() {
    return {{"node", nodeDef()}, {"procedural", proceduralDef()}, {"material", materialDef()}, {"motion", motionDef()}};
}

DocumentTyping sceneTyping() {
    DocumentTyping t;
    t.tableFile = "src/api/schema_types_scene.cpp";
    t.keyLists = {
        {"", "", keysOf(scene::sceneFileKeys()), "kSceneKeys in src/scene/composition.cpp",
         object({}, "warn", {"format", "version"})},
        {"/environment", "environment", keysOf(scene::sceneEnvironmentKeys()),
         "kEnvironmentKeys in src/scene/composition.cpp", object({}, "warn-drop")},
        {"/environment/sky", "sky", keysOf(scene::sceneSkyKeys()), "kSkyKeys in src/scene/composition.cpp",
         object({}, "warn-drop")},
        {"/lights/*", "light", keysOf(scene::sceneLightKeys()), "kAuthoredLightKeys in src/scene/composition.cpp",
         object({}, "warn-drop", {"name"})},
        {"/lightRig", "lightRig", keysOf(scene::rigFileKeys()), "kRigKeys in src/scene/light_rig.cpp",
         object({}, "warn-drop", {"lights"})},
        {"/lightRig/lights/*", "rigLight", keysOf(scene::rigLightKeys()), "kRigLightKeys in src/scene/light_rig.cpp",
         object({}, "warn-drop")},
        {"/post", "post", postKeys(), "scene::postFileKeys() in src/scene/post_settings.cpp",
         described(object({}, "warn"), "Post-processing base values (ADR-059); kept verbatim and written back.")},
    };
    rootEntries(t.entries);
    environmentEntries(t.entries);
    lightEntries(t.entries);
    postEntries(t.entries);
    detailEntries(t.entries);
    t.defs = sceneNodeDefs();
    t.defs["camera"] = cameraDef();
    return t;
}

} // namespace avgen::api
