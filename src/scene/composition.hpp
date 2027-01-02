#pragma once

// Scene composition (milestone 0.7, ADR-017): a SceneController made of named nodes. A node
// instances a glTF asset from the registry, a built-in generator (orb, grid), a particle system,
// or a nested scene file (another composition). Nodes have a transform, visibility and material
// overrides, all exposed as parameters "nodes/<name>/..."; nested compositions are namespaced
// "nodes/<name>/nodes/<child>/...". The composition flattens into one Scene: each unique asset's
// meshes and textures are stored once, entities are instanced per node.
//
// Scene file (JSON): { "format": "avgen-scene", "version": 1, "name": "...",
//   "camera": {"distance", "height", "orbitSpeed", "fov"}, "environment": {"map": path, "intensity"},
//   "nodes": [ {"name", "kind": "gltf|orb|grid|particles|scene|procedural|field", "asset": path, "parent": "other",
//               "position": [x,y,z], "rotation": [degrees x,y,z], "scale": [x,y,z], "visible": true,
//               "emissiveBoost": 1.0, "roughnessScale": 1.0, "particles": {...settings...}} ] }
// Nodes may be parented to another node of the same composition ("parent"): the world transform
// is parent world x local (rest + parameter offsets). Cycles are errors; an unknown parent is a
// warning and the node behaves as a root. Parameter paths do not change with parenting.

#include "assets/asset_registry.hpp"
#include "core/error.hpp"
#include "graph/graph.hpp"
#include "scene/flight.hpp"
#include "scene/tile_ground.hpp"
#include <unordered_map>
#include "scene/astral_forge.hpp"
#include "scene/attractor_world.hpp"
#include "scene/lunar_world.hpp"
#include "scene/day_night.hpp"
#include "scene/field_params.hpp"
#include "scene/grid_params.hpp"
#include "scene/ecosystem.hpp"
#include "scene/ground_query.hpp"
#include "entity/clip_motion_provider.hpp"
#include "entity/match_motion_provider.hpp"
#include "scene/motion_library.hpp"
#include "entity/motion_chain.hpp"
#include "scene/motion_context.hpp"
#include "scene/camera_rig.hpp"
#include "scene/light_rig.hpp"
#include "scene/material_params.hpp"
#include "scene/reflection_bands.hpp"
#include "scene/rebuild_deferral.hpp"
#include "stage/staging.hpp"
#include "scene/sdf_object.hpp"
#include "scene/journey.hpp"
#include "scene/spline_params.hpp"
#include "scene/floaters.hpp"
#include "scene/particles.hpp"
#include "scene/tree_rig.hpp"
#include "scene/pose_layers.hpp"
#include "scene/root_motion.hpp"
#include "contact/crowd_tally.hpp"
#include "contact/flight.hpp"
#include "contact/recorder.hpp"
#include "contact/marks.hpp"
#include "contact/rules.hpp"
#include "crowd/crowd_world.hpp"
#include "entity/entity.hpp"
#include "nav/grid_surface.hpp"
#include "nav/navmesh.hpp"
#include "entity/obstacles.hpp"
#include "scene/scene_controller.hpp"
#include "scene/scene_files.hpp"
#include "world/city.hpp"
#include "world/ecology.hpp"
#include "world/effects/effect_instance.hpp"
#include "world/effects/history_bank.hpp"
#include "world/effects/transform_frame.hpp"
#include "world/hero.hpp"
#include "world/terrain.hpp"
#include "world/terrain_height.hpp"
#include "world/terrain_query.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <functional>
#include <future>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace avgen::params {
class RunWrites;
}

namespace avgen::analysis {
class AnalysisTrack;
}

namespace avgen::params {
class Timeline;
}

namespace avgen::scene {

// Terrain (ADR-046): the node kind that turns a WorldMap into ground. It is a node rather than a
// property of the scene because a composition may hold more than one world, and because everything
// a node already has -- a transform, visibility, a material, parameters -- is what terrain needs.
// `Group` is an empty transform. It draws nothing and generates nothing; its whole purpose is to
// be something other nodes can be parented to, so an artist's arrangement of twenty rocks is one
// thing that moves as a unit and stays twenty rocks you can still select individually (ADR-092,
// world-authoring-spec §26). Parenting, the world transform, the parameters and the file format
// already did all of that work; a group is the node kind that had been missing to use it.
// Euler angles in degrees <-> quaternion, in the convention every node's "rotation" field and
// every "nodes/<name>/rotation" parameter uses: glm::quat(vec3) builds Rz * Ry * Rx, and the
// recovery uses atan2 rather than glm::eulerAngles because asin loses precision near +-90 degrees.
// Declared here because the editor has to go the other way -- a gizmo produces a rotation and has
// to write the parameter -- and a seventh private copy of this pair would be a seventh chance for
// one of them to disagree about the order.
[[nodiscard]] glm::quat quatFromEulerDegrees(const glm::vec3& degrees);
[[nodiscard]] glm::vec3 eulerDegrees(const glm::quat& q);

// The world-space axis-aligned box a node occupies (ADR-092). Invalid when the node draws nothing:
// a group, or a node whose asset failed to load. "Empty" and "at the origin" are different answers
// and an editor that confuses them draws a selection outline around a point in space.
struct WorldBounds {
    glm::vec3 min{0.0f};
    glm::vec3 max{0.0f};
    bool valid = false;

    [[nodiscard]] glm::vec3 centre() const { return (min + max) * 0.5f; }
    [[nodiscard]] glm::vec3 size() const { return max - min; }
    [[nodiscard]] float radius() const { return glm::length(size()) * 0.5f; }
    void include(const glm::vec3& p) {
        if (!valid) { min = max = p; valid = true; return; }
        min = glm::min(min, p);
        max = glm::max(max, p);
    }
    void include(const WorldBounds& other) {
        if (!other.valid) { return; }
        include(other.min);
        include(other.max);
    }
};

enum class NodeKind : std::uint8_t { Gltf, Orb, Grid, Particles, Scene, Procedural, Field, Spline, Sdf, Terrain, Group, City };
// ADR-278: the keys `Composition::fromJson` reads, in each of the objects a scene file is made of.
// Public so a test can hold the list against every scene file that ships -- a key list that has
// drifted from the parser warns about a correct file, and the first spurious warning is the one
// that gets the whole check switched off.
[[nodiscard]] std::span<const std::string_view> sceneFileKeys();
[[nodiscard]] std::span<const std::string_view> sceneEnvironmentKeys();
[[nodiscard]] std::span<const std::string_view> sceneSkyKeys();
[[nodiscard]] std::span<const std::string_view> sceneLightKeys();

const char* nodeKindName(NodeKind kind);
Result<NodeKind> nodeKindFromName(const std::string& name);
// Every node kind, in enumerator order: what `nodeKindFromName` accepts, and what the scene schema and the
// feature list name (ADR-2152). One list, so a kind added to the enum and not here fails the name round trip.
[[nodiscard]] std::span<const NodeKind> allNodeKinds();

struct MaterialPartParameters {
    params::Parameter<glm::vec3>* tint = nullptr;
    params::Parameter<float>* emissiveGain = nullptr;
    params::Parameter<float>* roughnessScale = nullptr;
    params::Parameter<float>* opacityScale = nullptr;
    // The colour this part emits. Black means "whatever the material already had", because an
    // emission of zero and an emission that is black are the same picture, so black is free to
    // mean something else. Without it a part can only be scaled: `emissiveGain` multiplies, and a
    // multiplier cannot light a lamp whose glTF emissiveFactor is [0,0,0] -- which is every lamp
    // in every asset exported without emission, i.e. most of them. A part that cannot be given a
    // colour cannot be given a *different* colour from its neighbour either, and driving different
    // parts of one object from different bands is the entire reason parts are addressable.
    params::Parameter<glm::vec3>* emissiveColor = nullptr;

    void apply(Material& material) const;
};

// What a scene file says about a skinned character on a Gltf node (ADR-086). Everything here is
// declarative and optional: a glTF with a skin in it animates on its first clip without any of it.
//
// This is the *authored* half of the seam. The other half is direct: a behaviour reaches
// `composition.scene().rigs[entity.rig].player` and calls play() with the timeline second it
// decided at. The two do not fight -- the node re-applies its `state` only when the request
// changes or a rebuild has just replaced the rig -- so a behaviour may take a character over and
// keep it.
// The whole of a node's animation request, including its distance policy.
//
// All four distance knobs are authored here, which they were not: `nearDistance` and `farHz` were
// compiled into `SkinnedRig` and only `updateHz` and `cullDistance` were ever copied from the scene.
// That made the authored rate a number with almost no effect -- Glowmere asks for 30 Hz and got 20
// past fifteen metres, because `farHz` is a ceiling the author could not see, let alone raise.
//
// They are here rather than on the rig because a rig is an *asset's* skeleton and a distance policy
// is a *scene's* decision about one character in one world. Two nodes on the same character file
// must be able to have different policies, for the same reason ADR-086 gives for copying rigs per
// node instance rather than per asset.
struct NodeAnimation {
    std::string state;        // the state to enter ("" = leave the rig on its default)
    float blend = -1.0f;      // cross-fade seconds; < 0 = the state's own blendIn
    float speed = 1.0f;       // clip seconds per timeline second
    // ADR-2116: clip seconds the authored state has already played at timeline second 0, so a crowd on
    // one clip is not in step. Only the scene file's opening state has it; a state a behaviour, a cue or
    // the sequencer asks for later starts when it is asked for, as before.
    float phase = 0.0f;
    // ADR-2117: the crowd this body listens with (`crowds/<name>/look`, `sway`, `lag`, `lookTarget`), and how much
    // of the crowd's look it takes (0..1). "" = none.
    std::string crowd;
    float crowdWeight = 1.0f;
    // ---- the distance ladder, all four rungs authorable ----------------------------------------
    float updateHz = 0.0f;       // pose rate ceiling; 0 = every frame when near the camera
    float nearDistance = 15.0f;  // nearer than this: posed every frame (subject to updateHz)
    float farHz = 20.0f;         // between nearDistance and cullDistance: this rate
    float cullDistance = 120.0f; // metres beyond which the rig is not posed at all (0 = never cull)
    // ---- the layer stack (ADR-300) -------------------------------------------------------------
    // What goes on top of `state`. Authored here rather than compiled in, because a joint mask is
    // per-asset: the three rig families this repository loads call the head `head.x`, `Head01` and
    // `Head`, and a hardcoded list would be a silent no-op on two of the three. A layer with a
    // `drive` of `look` or `reaction` is how `entity::LocomotionState`'s two published-and-ignored
    // fields reach a pose; without one authored on the node they go on reaching nothing, which is
    // the honest behaviour -- there is no joint name this engine may assume.
    std::vector<PoseLayer> layers;
    // ---- reachable contact solving (ADR-544) ---------------------------------------------------
    // Whether, and how far, this character's body may move when a foot layer is asked for ground
    // its leg cannot reach. Authored per node for the same reason the layers are: how much a body
    // may drop its hips is a fact about the character and the staging, not about the engine.
    // Disabled by default -- it moves a joint nothing else moves.
    BodyCompensationSpec bodyCompensation;
    // ---- contacts, phase and inertialization (ADR-546, ADR-547) ---------------------------------
    // The joints this character's clips are analysed for ground contact on, in the order that makes
    // the first one the phase reference. Empty means no analysis, and phase matching then falls
    // back to frame zero -- the behaviour every scene had before this existed.
    std::vector<std::string> contacts;
    // What their contact is read from (ADR-987): the default height test, or "sweep", the backward
    // stroke of an in-place walk cycle.
    ContactMode contactMode = ContactMode::Height;
    // Enter every state at the outgoing state's phase rather than at its clip's frame zero.
    bool matchPhase = false;
    // Seconds for an inertialized transition's offset to halve. 0 keeps the cross-fade.
    float inertialize = 0.0f;
    // ---- root motion (ADR-337) -----------------------------------------------------------------
    // Which of this character's clips hand their root displacement to the simulation instead of
    // drawing it. Per clip and per node, because it is an art decision twice over: whether a clip
    // means to travel is a property of the take, and whether *this* body should be moved by it is
    // a property of the scene. Glowmere's aliens and the lab's `watcher` load the same 26 clips
    // and want different answers.
    //
    // Empty is the default and 163 of the 168 clips this project loads will keep it.
    std::vector<RootMotionSpec> rootMotion;
    [[nodiscard]] bool authored() const {
        return !state.empty() || blend >= 0.0f || speed != 1.0f || phase != 0.0f || !crowd.empty() || updateHz != 0.0f ||
               nearDistance != 15.0f || farHz != 20.0f || cullDistance != 120.0f ||
               !layers.empty() || !rootMotion.empty();
    }
};

// What a scene file says about runtime LOD on a Gltf node (ADR-351). Serialised as a `lod` block.
//
// The ladder lives here rather than on the asset because it is a property of how the node is *used*
// -- the same tree is a hero in one shot and scenery in another -- and because the chain is built
// per node instance at flatten time, cached by asset path and settings, so two nodes on the same
// asset asking for the same ladder build it once.
struct NodeLod {
    bool enabled = false;
    // Fractions of the source triangle count, descending, LOD0 first. Empty means
    // `assets::foliageLodSettings`'s five rungs, which is the calibration §3 of the asset-LOD brief
    // asks for. These are *targets*: every level reports what it actually achieved and the ones
    // that fall short say so.
    std::vector<float> ratios;
    // Remove whole disconnected shells on geometry the simplifier cannot touch. On by default,
    // because the assets that need runtime LOD most are the ones made of instanced foliage and a
    // chain that silently returns the source at every rung is not a chain. Turn it off to see the
    // simplifier's own answer.
    bool thinning = true;
    // A dead zone around the selector's thresholds, as a fraction of them (rendering/
    // representation.hpp). 0 is frame-independent and is the default everywhere in this engine.
    float hysteresis = 0.0f;
    // The quality floor, in pixels of projected deviation: a rung whose error projects to more than
    // this is refused however cheap it would be. Negative takes `RepresentationPolicy`'s calibrated
    // default, which is 8 px and is where the Tree of Life's rungs were measured to stop being
    // distinguishable from the source. Raise it to trade the hero shot's detail for its frame time;
    // this is the one number that decides that trade and it is authorable for that reason.
    float maxScreenError = -1.0f;
};

// ADR-360: a wind body. Authored on a GROUP node, and stamped onto every mesh the group contains,
// because the deformation is continuous in world space and two meshes that touch stay joined only
// if they are given the same origin and extent. Putting it on the group rather than on each mesh is
// what makes that impossible to get wrong from a scene file.
//
// The origin, height and radius are NOT authored: they are measured from the group's own combined
// world bounds at bake, so moving or rescaling the tree keeps the wind attached to it. What is
// authored is how much each tier moves.
struct WindBodySettings {
    float strength = 0.0f;  // overall amplitude; 0 is off, and off is the default
    float trunk = 0.25f;    // the low, near-axis part
    float branch = 1.0f;    // the mid, mid-radius part
    float foliage = 1.0f;   // the high, far-out part
    float flutter = 1.0f;   // the fast rattle at the tips
    float lag = 0.25f;      // seconds the body's whole-mass lean trails the field
};

// ADR-376: the tree's emissive life, authored on the same GROUP node as the wind body and stamped
// onto the same meshes, for the same reason: one body, one frame.
struct TreeEnergySettings {
    float intensity = 0.0f;
    float pulseSpeed = 0.18f, pulseWidth = 0.28f, propagation = 0.16f;
    float root = 1.0f, trunk = 1.0f, branch = 0.85f, canopy = 0.6f;
    float noiseAmount = 0.35f, noiseScale = 0.08f, noiseSpeed = 2.0f, bloom = 1.0f;
    float shimmer = 0.0f, shimmerSpeed = 0.05f, shimmerScale = 0.035f, shimmerVariation = 0.5f;
    glm::vec3 colorNear{0.20f, 0.85f, 0.55f};
    glm::vec3 colorFar{0.35f, 0.75f, 1.00f};
};

// A hero tree whose limbs move on their own: a skinned tree GLB (an armature over trunk and limbs) whose bones the
// generated tree's spring physics drives from the scene wind, instead of a clip. Authored as a gltf node's `limbs`
// block; registered as `nodes/<name>/limbs/strength` and `limbs/maxBend`.
struct LimbWindSettings {
    float strength = 1.0f; // how hard the wind drives the limbs (0 stands still)
    float maxBend = 4.0f;  // degrees one joint may bend; a chain compounds it
};

struct CompositionNode {
    std::string name;
    NodeKind kind = NodeKind::Gltf;
    std::filesystem::path asset;   // gltf/glb for Gltf, scene file for Scene (as written; resolved via registry)
    std::string parent;            // name of the parent node ("" = root); world = parent world x local
    Transform transform;           // local transform of the instance
    bool visible = true;
    // ADR-1547: a node's meshes can stay out of the shadow maps (`"castsShadow": false`), the gltf twin of
    // ADR-1545's procedural key. For a thing made of light -- a rainbow, a glow card -- whose asset is a mesh but
    // which must not throw a solid shadow. Only ever clears an entity's own flag; written only when false.
    bool castsShadow = true;
    // ADR-1572: a gltf node's meshes can be drawn through one of the scene's material programs (`"program":
    // "<name>"`), in place of whatever program their materials name. The asset keeps its shape, UVs, textures and
    // alpha mode; the program decides what the surface shows, so a route can move light along it. Empty (the
    // default) leaves every material as the asset authored it; written only when set.
    std::string program;
    // ADR-2020: a gltf node's named materials drawn as water (`"waterMaterials": {"Lake": {...}}`), each value read by
    // the same reader as `terrain.water`. Every entity whose glTF material name matches exactly becomes a
    // MeshStyle::Water entity drawn with that material's own WaterSurface, so an imported lake gets the cinematic
    // water (the march and the sky mirror). Empty (the default) changes nothing. `waterMaterialsJson` is the object as
    // authored, written back verbatim; `waterMaterialProblems` are the names that matched nothing, found when the
    // asset loaded.
    struct WaterMaterial {
        std::string material;
        WaterSettings settings;
    };
    std::vector<WaterMaterial> waterMaterials;
    nlohmann::json waterMaterialsJson;
    std::vector<std::string> waterMaterialProblems;
    bool waterMaterialsLogged = false; // the per-material info line, once per node per asset load
    // A gltf node's materials re-pointed at texture files in the project (`"materialTextures": {"Rock": {"baseColor":
    // {"asset": "art/materials/rock/rock_baseColor.png"}, "orm": {...}, "normal": {...}, "emissive": {...}, "uvScale":
    // [2, 2]}}`, keyed by the glTF material's name). Every entity whose material name matches draws with these maps in
    // place of the asset's own, so a Designer or Painter material reaches a model already in the scene without a
    // re-export. A map set REPLACES its slot: the slot's factor is reset so the image is the whole value. Written only
    // when set; each file is named by an `asset` string, which is what a Save As copies into the project.
    struct MaterialTextures {
        std::string material;
        std::string baseColor, normal, orm, occlusion, roughness, metallic, emissive; // as written ("" = the asset's own)
        // ADR-3147: a height map, white high, and how deep its black sits below its white in metres (< 0 =
        // kDefaultHeightDepth). A model's surface is drawn with parallax occlusion mapping; a terrain set's (ADR-3150)
        // blends rock into ground by height and is marched from above.
        std::string height;
        float heightDepth = -1.0f;
        glm::vec2 uvScale{1.0f, 1.0f};  // tiles per UV unit, for a tileable material on a UV'd mesh
        bool normalDirectX = false;     // the normal map's green points down: flipped on load (glTF is OpenGL, Y+)
        // Terrain nodes only (the sets are named "ground" and "rock"; maps baseColor, normal, orm): the ground is textured
        // triplanar in world space. `tileMetres` is the size of one tile (0 = 4 m), `antiTiling` 0..1 the hex-tile blend
        // that hides repetition (-1 = 0.6), `slope` (rock only) the slope range over which ground gives way to rock
        // (x < 0 = 0.28..0.5).
        float tileMetres = 0.0f;
        float antiTiling = -1.0f;
        glm::vec2 slope{-1.0f, -1.0f};
        // ADR-3150 (terrain rock only): the rock mask's floor 0..1, so rock shows through flat ground where its height map
        // stands above the ground's (< 0 = 0), and how soft the edge where they meet is (< 0 = 0.15).
        float cover = -1.0f;
        float blendSoftness = -1.0f;
        [[nodiscard]] bool empty() const {
            return baseColor.empty() && normal.empty() && orm.empty() && occlusion.empty() && roughness.empty() &&
                   metallic.empty() && emissive.empty() && height.empty();
        }
    };
    std::vector<MaterialTextures> materialTextures;
    // The texture files `materialTextures` names that did not load at the last flatten (one message each).
    std::vector<std::string> materialTextureProblems;
    // Locked out of the pointer, the way a locked layer is in an image editor. It still renders and
    // still belongs to the scene -- it simply stops answering clicks and box selections, so the
    // ground plane a world is built on stops being what you select every time you aim at something
    // standing on it.
    //
    // Not a parameter, and deliberately not undoable: locking is a statement about how you are
    // working, not an edit to the work. It is saved with the scene, because which things you had
    // put out of the way is worth keeping between sessions.
    bool locked = false;
    // ADR-1097: the node's visual importance for the live scalability levers, when authored. Unset (the default, and
    // what every existing scene has): inferred at flatten -- Hero when the node is a hero in `heroes()`, else Normal.
    std::optional<Importance> importance;
    // ADR-1934: the slit's identity gate. 1..16 puts everything this node draws in that slot of the gated slit's table
    // (`temporal/slit/slot<k>/...`); 0, the default, leaves it ungated, so its history is never read.
    int temporalSlot = 0;
    // ADR-833 (Phase D §25): what this thing IS, in the world's semantic words ("ufo", "rock",
    // "world_effect"), for the characters' perception. Authored as `"tags"`; a generated
    // procedural adds its generator's name ("mushroom") by itself -- see `semanticTagsOf`.
    std::vector<std::string> tags;
    float emissiveBoost = 1.0f;
    float roughnessScale = 1.0f;
    // ADR-385. A whole-node opacity multiplier, for the same reason `emissiveBoost` and
    // `roughnessScale` are here: an effect wants to drive one object's material without the scene
    // restating the asset's own numbers. 1 is a genuine no-op and is the default, so a node nobody
    // fades is byte-identical to one built before this existed.
    //
    // It also does the thing neither of its neighbours has to. `pbr_shade.wgsl` reads
    // `let alpha = select(1.0, baseColor.a, alphaMode > 1.5)`: an OPAQUE material's alpha is
    // discarded outright, and every farm GLB in the repository is authored OPAQUE. So an opacity
    // under 1 also *promotes* the entity's `alphaMode` to `Blend` for the frames it is under 1, and
    // puts it back when it is not. Driving the number alone rendered a perfectly solid cow.
    float opacityScale = 1.0f;
    // ADR-360: the wind body this node's meshes belong to, when it is a Group that declares one.
    // `windAuthored` distinguishes "the author wrote nothing" from "the author wrote the defaults",
    // which is what keeps a scene written before this key existed byte-identical on a re-save.
    WindBodySettings wind;
    bool windAuthored = false;
    // ADR-376. Authored alongside the wind body; `energyAuthored` keeps "wrote nothing" apart from
    // "wrote the defaults", which is what keeps a re-save byte-identical.
    TreeEnergySettings energy;
    bool energyAuthored = false;
    params::Parameter<float>* energyIntensityParam = nullptr;
    params::Parameter<float>* energyPulseSpeedParam = nullptr;
    params::Parameter<float>* energyPulseWidthParam = nullptr;
    params::Parameter<float>* energyPropagationParam = nullptr;
    params::Parameter<float>* energyRootParam = nullptr;
    params::Parameter<float>* energyTrunkParam = nullptr;
    params::Parameter<float>* energyBranchParam = nullptr;
    params::Parameter<float>* energyCanopyParam = nullptr;
    params::Parameter<float>* energyNoiseParam = nullptr;
    params::Parameter<float>* energyBloomParam = nullptr;
    params::Parameter<float>* shimmerParam = nullptr;
    params::Parameter<float>* shimmerSpeedParam = nullptr;
    params::Parameter<float>* shimmerScaleParam = nullptr;
    params::Parameter<glm::vec3>* energyColorNearParam = nullptr;
    params::Parameter<glm::vec3>* energyColorFarParam = nullptr;
    // ADR-370: for a Particles node, the node whose canopy it sheds from. Empty means the authored
    // emitter box stands. `canopyFrom` is where the crown starts, as a fraction of the body's
    // height, so leaves do not fall out of the trunk.
    std::string canopySource;
    float canopyFrom = 0.45f;
    // ADR-380: this system's attractor is the cosmic vortex, taken from the environment at bake
    // rather than copied into the file. `vortexReach` scales the vortex's radius into the
    // attractor's radius of influence.
    bool vortexAttractor = false;
    float vortexReach = 3.0f;
    params::Parameter<float>* windStrengthParam = nullptr;
    params::Parameter<float>* windTrunkParam = nullptr;
    params::Parameter<float>* windBranchParam = nullptr;
    params::Parameter<float>* windFoliageParam = nullptr;
    params::Parameter<float>* windFlutterParam = nullptr;
    params::Parameter<float>* windLagParam = nullptr;
    // A model that sways as one tree: the scatter layer's species controls (`wind::VegetationMotion`, the scene
    // file's `motion` block) on a gltf or group node, every mesh inside bent about ONE frame measured from the
    // node's combined bounds at bake, so a GLB's bark and leaves cannot separate. Registered as
    // `nodes/<name>/sway/<leaf>` (the leaves of `scatterSwayControls()`). `motionAuthored` keeps "wrote nothing"
    // apart from "wrote the defaults".
    wind::VegetationMotion motion;
    bool motionAuthored = false;
    std::array<params::Parameter<float>*, 10> swayParams{};
    LimbWindSettings limbs;
    bool limbsAuthored = false;
    params::Parameter<float>* limbStrengthParam = nullptr;
    params::Parameter<float>* limbMaxBendParam = nullptr;
    ParticleSystem particles;      // settings for kind Particles (name is taken from the node)
    ProceduralGeometry procedural; // settings for kind Procedural (ADR-023; name is taken from the node)
    // ADR-044: whether the scene file wrote a `material` block for this node. A mesh source takes
    // the asset's own material unless the scene deliberately overrode it, and "the author wrote
    // nothing" is not the same as "the author wrote the defaults".
    bool proceduralMaterialAuthored = false;
    spatial::FieldSpec field;      // settings for kind Field (ADR-025; name is taken from the node; the node
                                   // transform is the field's frame, folded into the FieldSpec at rebuild)
    spatial::Spline spline;        // settings for kind Spline (ADR-026; the node transform is applied to the
                                   // generated control points at rebuild)
    SdfObject sdf;                 // settings for kind Sdf (ADR-027; node transform folded into sdf.transform)
    world::WorldMap worldMap;      // settings for kind Terrain (ADR-046): the geography
    world::TerrainSettings terrain;// settings for kind Terrain: how it is chopped up and coarsened
    world::WaterFlowSettings waterFlow; // settings for kind Terrain (ADR-099): how fast the water runs
    // The node's authored `material` block. Named for the kind that has always read it; an Orb
    // reads it too, and every other kind takes its surface from somewhere the node cannot override
    // (see the warning in `fromJson`).
    Material terrainMaterial;      // settings for kind Terrain: shared by every chunk
    bool materialAuthored = false; // the scene wrote a `material` block, rather than this being the default
    // ADR-2151: the node's `_`-prefixed keys (the comment convention, e.g. `_note`), verbatim, written back by
    // `toJson`. Not copied by `cloneNodeSpec`: a duplicate is a new node, and a note describes the one it was on.
    nlohmann::json keptKeys = nlohmann::json::object();
    world::Ecology ecology;        // settings for kind Terrain (ADR-048): what grows on it
    // Settings for kind City (ADR-100). The node carries the *description*, never the placements:
    // a scatter cloud is a runtime shared_ptr and is not serialised, exactly as a terrain's ecology
    // scatter is not, so a city is re-planned and re-placed on every rebuild from these few numbers.
    // That is what makes it survive a save and a reload.
    world::CitySettings city;
    std::filesystem::path cityLibrary; // the tiling manifest, as written; resolved via the registry
    std::size_t cityCells = 0;         // what the last rebuild planned, for the editor to show

    NodeAnimation animation;       // ADR-086; Gltf nodes whose asset carries a skin
    // ADR-351: runtime LOD for this node's imported meshes. Off unless the scene file asks, which
    // is the whole of the opt-in: a behaviour that changes under every existing scene is not a fix,
    // and nothing in this repository draws differently until a node writes `"lod": {...}`.
    NodeLod lod;

    // Runtime (not serialised)
    std::shared_ptr<const assets::SceneAsset> sceneAsset; // Gltf
    std::vector<RigId> rigs;       // ADR-086: this node's rigs in the flattened scene
    std::string animationApplied;  // the state `animationAppliedAt` refers to
    double animationAppliedAt = 0.0; // the timeline second the request was made (kept across rebuilds)
    // ADR-2129: the second the cross-fade into the request starts, when that is not `animationAppliedAt` -- a
    // sequencer cue with an offset (ADR-823) has its phase origin before its own time, and a fade begun at the
    // origin was already over when the cue was reached (a snap). NaN: the fade starts at `animationAppliedAt`.
    double animationBlendFrom = std::numeric_limits<double>::quiet_NaN();
    bool animationPushed = false;  // cleared by a rebuild: push the same request at the same second
    // ADR-3230: what the scene file asked for, kept from the first request made at run time (a behaviour, a cue),
    // which overwrites `animation`. A seek starts its replay from here, as a play from zero does.
    struct AuthoredClip {
        std::string state;
        float blend = -1.0f;
        float speed = 1.0f;
    };
    std::optional<AuthoredClip> animationAuthored;
    // Morph targets set by name (`"morph": {"<target>": weight}` on a gltf node), in file order, each a parameter
    // nodes/<name>/morph/<target> a route can move. They override the clip's weight for every target of that name in
    // the model; the rest stay the clip's.
    std::vector<std::pair<std::string, float>> morph;
    std::vector<params::Parameter<float>*> morphParams; // parallel to `morph` while attached
    bool morphWarned = false;                           // a name the model has no target for, said once
    bool animationRebase = false;  // ADR-089: force the phase origin, even re-entering the same state
    // ADR-821: the request's looping, when it said (a sequencer cue's `playback`); unset keeps the
    // state's own, which is what every behaviour's request does -- so a character's autonomous clips
    // loop exactly as before and only a cue that asks is played once.
    std::optional<bool> animationLoop;

    std::unique_ptr<class Composition> child;              // Scene (nested)
    // ADR-1042: the node rides the scene's journey at this distance (metres along the path), wrapped with
    // the camera; its position is then an offset in the path frame (x right, y up, z forward) and its
    // rotation turns it after it faces along the path. Unset: an ordinary node.
    std::optional<float> journeyAnchor;
    params::Parameter<float>* journeyDistanceParam = nullptr;
    // ADR-2112: the node rides a bobbing cloud formation (`"bob": "<name>"`, a name in the scene's `clouds.bobs`): its
    // position moves by exactly the formation's offset, so an island, its buildings (children) and its cloud move as
    // one. Empty: an ordinary node.
    std::string bob;
    // ADR-1044: an opt-in colour multiplier on every surface the node draws (`"tint": [r, g, b]` in the
    // node), a parameter `nodes/<name>/tint` a palette can bind (a figure's wooden tone made a silhouette).
    std::optional<glm::vec3> tint;
    params::Parameter<glm::vec3>* tintParam = nullptr;
    params::Parameter<glm::vec3>* positionParam = nullptr;
    params::Parameter<glm::vec3>* rotationParam = nullptr; // Euler degrees
    params::Parameter<glm::vec3>* scaleParam = nullptr;
    params::Parameter<bool>* visibleParam = nullptr;
    params::Parameter<float>* emissiveParam = nullptr;
    params::Parameter<float>* roughnessParam = nullptr;
    params::Parameter<float>* opacityParam = nullptr;
    // Scale and tint for the lights this node's asset contributed. Registered for every node and
    // inert on one that brought none, exactly as `emissiveBoost` is on a node with no emission.
    params::Parameter<float>* lightIntensityParam = nullptr;
    params::Parameter<glm::vec3>* lightColorParam = nullptr;
    ParticleParameters particleParams;
    ParticleSystem particleRest;
    ProceduralParameters proceduralParams;
    ProceduralGeometry proceduralRest;
    // ADR-099 §13: when set, this Procedural node's instances are not scattered on the ground --
    // they float on the named terrain node's water and drift with it, recomputed every frame from
    // the timeline clock. Everything else about the node is unchanged: the same imported mesh, the
    // same material, the same GPU culling and LOD.
    std::optional<FloatSpec> floats;
    bool floatWarned = false;      // the "nothing will float" warning is said once, not per frame
    // ADR-044: a multi-material asset is one procedural object per material. `proceduralRest` is
    // part 0 -- the one carrying the most surface area, and the one the node's parameters were
    // registered from; these are the rest copies of the others, identical to it but for their mesh
    // and their material. Built at rebuild, applied alongside it every frame.
    std::vector<ProceduralGeometry> proceduralSubRest;
    std::vector<MaterialPartParameters> materialPartParams;
    // Part index -> the material name the asset gave it, filled at rebuild for an imported mesh
    // source (ADR-044) and empty for everything else. This is what lets a reaction be written
    // against a name an artist can see in the model file rather than against an area-ordered index
    // nobody can predict: see entity::EntityWorld::resolveTarget.
    std::vector<std::string> materialPartNames;
    FieldParameters fieldParams;
    spatial::FieldSpec fieldRest;
    SplineParameters splineParams;
    spatial::Spline splineRest;
    SdfParameters sdfParams;
    SdfObject sdfRest;
    // Terrain: what the last flatten produced, kept so the next one does not produce it again
    // (ADR-092). A terrain's chunk meshes and its ecology scatter are pure functions of the map,
    // the terrain settings and the ecology -- and on a Glowmere world they are ~390 ms of a
    // rebuild, most of it `world::scatter` walking a quarter of a million grid cells. `dirty_` has
    // no granularity: adding one flower re-flattens the world, so without this an artist painting
    // a meadow pays for the whole terrain once per dab.
    //
    // Keyed on the hash of exactly those inputs, so a terrain that *has* changed rebuilds and one
    // that has not does not. Cleared by `setEcology`/`setWorldMap`-shaped edits by virtue of the
    // hash moving; nothing has to remember to invalidate it.
    struct TerrainProducts {
        std::uint64_t hash = 0; // 0 means nothing is cached
        std::vector<std::shared_ptr<spatial::PointCloud>> clouds; // one per ecology layer, in order
        std::vector<world::GlowCluster> glow;
        // Chunk mesh ids are stored **relative to the first mesh this terrain contributed**, because
        // the absolute ids depend on what else the scene flattened before it and that changes
        // whenever a node is added. They are rebased on reuse.
        std::vector<world::TerrainChunk> chunks;
        std::vector<MeshData> meshes; // in the order buildTerrain emitted them
        // ADR-715 (ADR-575 §18): the terrain's height on a 2 m grid, baked on the same cache miss
        // that builds the meshes and never otherwise -- the terrain is static, so a ground-following
        // fog costs one bake per terrain edit and nothing per frame. Local to the node; placed in
        // the world by `Scene::terrainGround`. Shared, so reuse is a pointer copy and the renderer
        // can tell by its hash that nothing moved.
        std::shared_ptr<const world::TerrainHeightField> height;
        [[nodiscard]] bool usable(std::uint64_t want) const {
            return hash != 0 && hash == want && !meshes.empty();
        }
    };
    TerrainProducts terrainProducts;
    // Said once per node, not once per rebuild: a terrain flattens every frame and a warning on
    // every frame is a warning nobody reads.
    bool terrainGroundWarned = false;
    bool terrainHeightWarned = false; // ADR-715: rotated, or a second terrain; said once
    std::vector<world::TerrainChunk> chunks;  // Terrain: built at rebuild, indexed by entity offset
    // Terrain (ADR-099): the water bodies derived from this node's map, built at rebuild. The
    // surface mesh's flow lanes come from it, and so does every floating thing on it.
    world::WaterBodySet waterBodies;
    std::shared_ptr<const world::WaterBodiesInputs> waterBodiesFrom; // ADR-3243
    // Terrain (ADR-099): this node's slot in Scene::waters, or -1 when it has no water. Set at
    // rebuild; the per-frame parameter pass writes through it.
    int waterSurfaceIndex = -1;
    // Terrain: the emissive scatter layers reduced to soft emitters, built at rebuild. The
    // per-frame pass picks the ones near the camera and makes them lights (ADR-053).
    std::vector<world::GlowCluster> glow;
    params::Parameter<bool>* terrainLodParam = nullptr;   // Terrain: LOD selection on/off (debug)
    params::Parameter<bool>* terrainCullParam = nullptr;  // Terrain: frustum culling on/off (debug)
    params::Parameter<float>* terrainLodDistanceParam = nullptr;
    params::Parameter<float>* terrainViewDistanceParam = nullptr;
    // Terrain (ADR-099): the water's own modulation surface. These are the properties §15 asks a
    // signal to reach, and they are ordinary parameters so they reach it through the ModRoute
    // chain every other reactive property in this engine uses, not a second one.
    params::Parameter<float>* waterGlowParam = nullptr;
    params::Parameter<float>* waterSparkleParam = nullptr;
    params::Parameter<float>* waterRippleParam = nullptr;
    params::Parameter<float>* waterFlowSpeedParam = nullptr;
    params::Parameter<float>* waterSwellParam = nullptr;
    params::Parameter<float>* waterFoamParam = nullptr;
    params::Parameter<float>* waterCascadeParam = nullptr; // ADR-985
    // ADR-350. ADR-099 chose six water properties as "the ones worth moving". The water-world
    // spec's §17 and §23 ask for a different nine, and none of them were reachable: a scene could
    // not change how clear its water was, what colour it went with depth, or how much sky it
    // reflected, without editing JSON. Added rather than replacing the six.
    params::Parameter<float>* waterClarityParam = nullptr;
    params::Parameter<float>* waterMaxOpacityParam = nullptr;
    params::Parameter<float>* waterFresnelParam = nullptr;
    params::Parameter<float>* waterReflectionParam = nullptr;
    params::Parameter<float>* waterRoughnessParam = nullptr;
    params::Parameter<float>* waterRefractionParam = nullptr;
    params::Parameter<float>* waterRippleScaleParam = nullptr;
    params::Parameter<float>* waterShallowDepthParam = nullptr;
    params::Parameter<glm::vec3>* waterShallowColorParam = nullptr;
    params::Parameter<glm::vec3>* waterDeepColorParam = nullptr;
    params::Parameter<glm::vec3>* waterGlowColorParam = nullptr;
    // ADR-1643: the flow streaks' brightness and three colours (routable, so a palette can drive them), under
    // `nodes/<terrain>/water/streaks/`.
    params::Parameter<float>* waterStreaksParam = nullptr;
    params::Parameter<glm::vec3>* waterStreakColor1Param = nullptr;
    params::Parameter<glm::vec3>* waterStreakColor2Param = nullptr;
    params::Parameter<glm::vec3>* waterStreakColor3Param = nullptr;
    // ADR-1650: the sky mirror's amount, `nodes/<terrain>/water/skyMirror`.
    params::Parameter<float>* waterSkyMirrorParam = nullptr;
    // ADR-916: the water's tears, all under `nodes/<terrain>/water/tears/`, so both panels head them
    // "tears" and label each for what it does to the picture. The amount, shear and coverage are
    // routable. The other seven are controls a route cannot drive (`modulatable = false`); why, is in
    // WaterSettings. A timeline track can still key them, and the liveness registry says when that is
    // a hazard (ADR-902's phase-rate table) or does nothing (`tear-setting-unread`).
    struct WaterTearParameters {
        params::Parameter<float>* amount = nullptr;    // "amount"           tears
        params::Parameter<float>* shear = nullptr;     // "shear"            tearShear
        params::Parameter<float>* coverage = nullptr;  // "coverage"         tearCoverage
        params::Parameter<float>* cell = nullptr;      // "step size"        tearCell
        params::Parameter<float>* spacing = nullptr;   // "spacing"          tearSpacing
        params::Parameter<float>* stretch = nullptr;   // "stretch"          tearStretch
        params::Parameter<bool>* followWind = nullptr; // "follow the wind"  tearDirection "wind"
        params::Parameter<float>* direction = nullptr; // "direction"        tearDirection, radians
        params::Parameter<float>* drift = nullptr;     // "drift"            tearDrift
        params::Parameter<float>* wind = nullptr;      // "wind"             tearWind
    };
    WaterTearParameters waterTearParams;
    // Terrain (ADR-905): each scatter layer's emission lane, registered by the layer's NAME --
    // `nodes/<terrain>/scatter/<layer>/{emissionGain, hueOffset, emissiveFieldAmount}` -- so a route
    // written against "fungi" still means fungi after a layer is added in front of it. One entry per
    // `ecology.layers`, in order. The gain and hue are applied after the material program to every
    // part of the layer (the object emission lane); the field amount is the layer's `emissiveField`
    // depth, which acts after the program too.
    //
    // ADR-938: and how the layer sways in the wind -- its species response (`ScatterLayer::motion`,
    // ADR-055) -- under `.../scatter/<layer>/sway/<leaf>`, one per `scatterSwayControls()` row, in
    // that order. Per frame, like the emission lane: none of them replants anything.
    struct ScatterLayerParameters {
        params::Parameter<float>* emissionGain = nullptr;
        params::Parameter<float>* hueOffset = nullptr;
        params::Parameter<float>* emissiveFieldAmount = nullptr;
        std::array<params::Parameter<float>*, 10> sway{};
    };
    std::vector<ScatterLayerParameters> scatterParams;
};

// ADR-938: one of a scatter layer's sway controls. A member of the species' wind response
// (`wind::VegetationMotion`), registered as `nodes/<terrain>/scatter/<layer>/sway/<leaf>` -- the leaf is
// the member's key in the scene file's `motion` block, the label what an artist sees it do. The Parameters
// panel heads them "<terrain>/scatter/<layer>/sway"; the Inspector of the terrain (a click on a plant
// selects it) lists them under "scatter" as "<layer>/sway/<label>".
struct ScatterSwayControl {
    const char* leaf = "";
    const char* label = "";
    float wind::VegetationMotion::*member = nullptr;
    float hardMin = 0.0f;
    float hardMax = 1.0f;
    float softMin = 0.0f;
    float softMax = 1.0f;
    // False for the two that set the rate the plant rings at (`sqrt(stiffness / mass)`): the flutter's
    // phase is that rate times the whole elapsed time, so a route moving either every frame would jump
    // the flutter by t x the change (the phase-rate hazard, ADR-902). A slider or a key still moves them.
    bool routable = true;
};
// The nine, in the order `ScatterLayerParameters::sway` holds them.
[[nodiscard]] std::span<const ScatterSwayControl> scatterSwayControls();

// ADR-833 (Phase D §25): the node's authored `tags` plus what it demonstrably is (a generated
// procedural's generator name). Deduplicated, in that order.
[[nodiscard]] std::vector<std::string> semanticTagsOf(const CompositionNode& node);

// A copy of everything *authored* about a node -- exactly the fields the scene file writes -- with
// every piece of runtime state left behind for `addNode` to rebuild: the loaded glTF asset, the
// nested child composition, the parameter pointers, the rest copies, a terrain's built chunks.
//
// This is what duplication and the clipboard copy (ADR-092). It is a named function rather than a
// copy constructor because CompositionNode deliberately is not copyable -- it owns a nested
// Composition -- and because the list of fields here is the list a new authored field has to be
// added to. If a duplicate ever comes back missing something, this is the function that forgot it.
[[nodiscard]] CompositionNode cloneNodeSpec(const CompositionNode& node);

// One shot of a directed sequence, remembered so its aim can follow the hero it was cut for
// (ADR-158).
//
// Directing is a bake and stays one: the cuts, the camera's path and its lens are keyframes, which
// is what makes a directed camera scrubbable, renderable offline and identical every time. What a
// bake cannot express is a subject that *moves* after the bake -- Glowmere's wanderer walks out of
// its own close-up -- and re-cutting for that would replace the whole film every time somebody's
// hero took a step.
//
// So only the aim follows, inside the shot the director already chose. `heroAtCut` is where the
// hero stood when the keys were written, so the offset is zero at the moment of the cut and grows
// only as far as the hero actually walks: a shot of something standing still is bit-identical to
// what it was before this existed.
struct AimFollow {
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    std::string hero;            // names a hero in `Composition::heroes()`
    glm::vec3 heroAtCut{0.0f};   // where that hero stood when the shot was cut
    // ADR-891: whether this shot's ends are cuts or joins. In an edited sequence every boundary is a
    // cut, so the offset may start again from zero there: nobody sees the aim jump across a cut.
    // A continuous take has no cuts. Its boundaries are joins, and dropping a walking hero's offset
    // at one swings the aim through tens of degrees in one frame. That is an edit in all but name.
    // A join hands the offset across over this many seconds instead. `joinIn` covers the shot's
    // start, from the adjacent shot's offset or from zero. `joinOut` covers the time after its end,
    // when no follow entry takes over, towards zero. 0 means a cut, which is every edited sequence
    // and every project saved before this existed.
    double joinInSeconds = 0.0;
    double joinOutSeconds = 0.0;

    friend bool operator==(const AimFollow&, const AimFollow&) = default;
};


// A 64-bit digest of a scene's texture table -- name, dimensions, format and every pixel.
//
// Exposed because it is the whole of the decision `Composition::rebuild` makes about
// `Scene::textureVersion`, and a decision that cannot be tested on its own is a decision tested by
// whatever happens to call it. tests/unit/test_composition.cpp changes one texel and requires the
// answer to move, which is the arm that fails if this ever hashes nothing (ADR-182).
[[nodiscard]] std::uint64_t textureTableDigest(const std::vector<TextureData>& textures);

// Parameters' final values on a fixed grid (sample k at k / rate): what the engine hands the composition for the
// parameters a surface must read as a function of song time (ADR-1998's ground, ADR-2225's crowd inputs).
struct ParamSeries {
    double rate = 60.0;
    std::vector<std::pair<const params::IParameter*, std::vector<float>>> values;
    std::uint64_t key = 0; // what it was made from
};

class Composition final : public SceneController, public stage::IVisualPlacement {
public:
    Composition(assets::AssetRegistry& registry, std::string name = "composition");
    ~Composition() override;

    // ---- SceneController ----
    [[nodiscard]] std::string name() const override { return name_; }
    void update(const FrameTime& time) override;
    void updateBehaviour(const FrameTime& time, const signals::SignalBus& bus) override;

    // ---- scripted performances (ADR-758) -------------------------------------------------------
    //
    // A performance takes an entity's body for a span: each step inside it, the entity's director
    // motion is set from `pose(t)` -- a pure function of time -- so its behaviours yield keeping
    // their state (ADR-210's `driven`), and at the span's end it is released where the performance
    // left it and carries on from there. Applied after the staging director on BOTH a play and a
    // seek's replay, at the same point of the step, so a scrub lands where a play does as far as the
    // performance is concerned; `signature` is mixed into the replay key, so a changed performance
    // drops stale checkpoints.
    struct PerformerPose {
        glm::vec3 position{0.0f};
        std::optional<float> yawRadians; // unset: the body keeps the heading it has
        float speed = 0.0f;              // metres per second, for the gait
        // ADR-820: the actor names a clip at this instant, so the sequencer owns the rig and the
        // gait yields it. False: the gait picks the clip from `speed`, as for any body.
        bool clipOwned = false;
        // ADR-823: the actor's local time rate here (1 outside any retime window).
        float timeScale = 1.0f;
    };
    struct Performer {
        std::string entity;
        double from = 0.0;
        double to = 0.0;
        std::function<PerformerPose(double)> pose;
        std::uint64_t signature = 0;
        // ADR-820: 0 takes the body at the authored mark; > 0 blends onto the performance from
        // where the simulation had the body when the span began, over this many seconds.
        float entrySeconds = 0.0f;
        // ADR-3280: how much of each adjustment the performance leaves at a second, before, during and after its span.
        // Empty when every cue is played as it always was, and then nothing below runs for it.
        std::function<PoseFit(double)> fit;
    };
    // ADR-3280: this frame's share of every pose layer on a node's rigs. Taken back to all of it at the top of every
    // frame and replayed step, so it has to be asked for each time.
    void setNodeFit(const std::string& nodeName, const PoseFit& fit);
    void setPerformers(std::vector<Performer> performers);

    // ---- scheduled directions (ADR-824) ----------------------------------------------------------
    //
    // A sequence event that hands an entity an order at a KNOWN second (`seq` tier 2: section
    // actions, a Director's timed `direct`). Applied here, at the same point of the step as the
    // performers, on a play and in both replay paths -- so a scrub reconstructs the orders a play
    // gave, in order, instead of re-delivering only the latest one (ADR-093's "standing intent").
    // A directive fires on the step whose (now - dt, now] contains its second; `signature` is mixed
    // into the replay key, so a changed schedule drops stale checkpoints.
    struct Directive {
        double timeSeconds = 0.0;
        std::string entity;
        std::vector<entity::ActionDesc> actions; // given to the Director tier
        bool release = false;                    // or: the Director tier is dropped
        bool goal = false;                       // or: a runtime goal (ADR-824, §35; ADR-828 F7)
        // The goal, `since` and `until` relative: `since` is filled with `timeSeconds` when it is
        // given, and `until` > 0 is a duration from then. An empty subject clears the goal.
        entity::DirectorGoal goalSpec;
        std::uint64_t signature = 0;
    };
    void setDirectives(std::vector<Directive> directives);
    [[nodiscard]] const std::vector<Directive>& directives() const { return directives_; }
    [[nodiscard]] const std::vector<Performer>& performers() const { return performers_; }
    void updateFields(const FrameTime& time, signals::SignalBus& bus, params::Modulator& modulator) override;
    [[nodiscard]] const Scene& scene() const override { return scene_; }
    [[nodiscard]] Scene& scene() override { return scene_; }

    // ---- nodes ----
    // Loads the node's asset (Gltf / Scene kinds) through the registry; names are made unique.
    // Registers the node's parameters immediately when the composition is attached.
    Result<CompositionNode*> addNode(CompositionNode node);
    // Removes a node; its children are re-parented to the removed node's parent.
    bool removeNode(const std::string& name);
    // The same removal, handing the node back instead of destroying it (ADR-092). Undo needs the
    // node itself rather than a description of it: a CompositionNode carries a loaded scene asset,
    // a nested child composition, a procedural rest copy and a terrain's built chunks, and a
    // round trip through the scene-file JSON would quietly drop whatever the format does not
    // write. Moving the node out keeps all of it, exactly, for the cost of a pointer.
    //
    // Returns nullptr when no node of that name exists. The returned node's parameter pointers are
    // already cleared -- it is out of the parameter set -- so it is safe to hold across any number
    // of frames and hand back to addNode().
    [[nodiscard]] std::unique_ptr<CompositionNode> detachNode(const std::string& name);
    // ADR-3242, for an undo. One node as `toJson` wrote it, read by the scene file's own reader and not in the scene: hand
    // it to `addNode`. Its parent is left empty (`setParent` once every node is back). Refused when it cannot stand alone.
    [[nodiscard]] Result<std::unique_ptr<CompositionNode>> readNode(const nlohmann::json& document) const;
    // Where a node stands in `nodes()` (its size when there is no such node), and moving it there.
    [[nodiscard]] std::size_t nodePlace(const std::string& name) const;
    void setNodePlace(const std::string& name, std::size_t place);
    // After nodes of these names came back: the characters and crowds that go by them find them again.
    void nodesReturned(std::span<const std::string> names);
    [[nodiscard]] CompositionNode* findNode(const std::string& name);
    [[nodiscard]] const CompositionNode* findNode(const std::string& name) const;
    // ADR-3345: clears every entity's surface shader, or gives the still parts of a node's model (those of `material`, or
    // all when empty) this one.
    void clearSurfaceShaders();
    void setSurfaceShader(const std::string& node, const std::string& material, std::uint32_t shader);
    // The parts of a node's model: how many stand still and how many a skeleton moves, the still ones' material names,
    // and how many of the still ones have `material` (all of them when it is empty).
    struct SurfaceParts {
        std::size_t still = 0;
        std::size_t skinned = 0;
        std::size_t matching = 0;
        std::vector<std::string> materials;
    };
    [[nodiscard]] SurfaceParts surfaceParts(const std::string& node, const std::string& material = {});
    // ADR-2393 (the range-start spawn pass): the particle system at scene index `index` as this frame's parameter finals
    // leave it -- its rest, the finals `applyParticleParameters` copies, enabled only while its node is visible -- without
    // the flatten (no transform, no entity, no effect). What `scene::particleEmitCount` and the spawn ledger read, and no more.
    // Empty when the index is not a top-level particle node's (a nested composition's child, or no flatten yet).
    [[nodiscard]] std::optional<ParticleSystem> particleSystemAtFinals(std::size_t index) const;
    // Whether every system in the flattened scene is a top-level particle node's (so `particleSystemAtFinals` answers all of
    // them), and whether the node visibility could depend on a camera journey (it reads the camera's distance, which
    // only a full update places).
    [[nodiscard]] bool everyParticleIsANode() const;
    [[nodiscard]] bool visibilityReadsTheCamera() const { return journey_ && journey_->size() > 1; }
    // Which node owns scene entity `entityIndex`, or nullptr. This is what a viewport click
    // resolves through: the identifier target records a scene entity index (ADR-035) and a person
    // selects a *node*, so somebody has to hold the mapping. The composition already does -- it
    // flattens nodes into entity ranges -- and exposing the lookup is better than a second table
    // built beside it that would drift the first time a node stopped emitting geometry.
    [[nodiscard]] const CompositionNode* nodeForEntity(std::size_t entityIndex) const;
    // The node that owns a procedural, for resolving a click on anything scattered. A node with a
    // multi-material asset owns a *run* of procedurals -- one per material over the same cloud --
    // so this is a range test, not an equality one. Without that, clicking the second material of a
    // two-material kerb selects nothing while clicking the first works.
    [[nodiscard]] const CompositionNode* nodeForProcedural(std::size_t proceduralIndex) const;

    // ---- skinned characters (ADR-086) ----
    // Asks every rig `nodeName` owns to enter `state` at timeline second `now`, cross-fading over
    // `blend` seconds (< 0 = the state's own) and running at `speed` clip seconds per timeline
    // second. False when there is no such node. The declarative route; a behaviour wanting
    // frame-by-frame control drives scene().rigs[...].player itself.
    //
    // `rebase` (ADR-089) forces the clip's phase origin to `now` even when that state is already
    // the current one. The two callers want opposite things and both are right: a *behaviour* calls
    // this every frame and must not restart the walk it is already walking, while a *sequencer*
    // cues the same walk at 0:12 and again at 1:04 and means two different phases -- and a scrub
    // backwards means the earlier one again. Idempotent either way: a request identical to the one
    // already in force returns immediately, so calling it per frame costs a string compare.
    // ADR-828: what the first rig on `nodeName` is playing at `now` -- read-only, for a recording that
    // turns a live run into clip cues (the Director's "Record"). `clipSeconds` is the clip's own
    // local time from its first frame (wrapped for a loop, clamped for a one-shot); `speed` is clip
    // seconds per timeline second; `startSeconds` is the phase origin a cue would reproduce it with.
    struct ClipReadout {
        bool found = false;
        std::string state;
        float clipSeconds = 0.0f;
        float speed = 1.0f;
        double startSeconds = 0.0;
        bool loops = true;
        bool finished = false;
        std::string fadingFrom; // the state a cross-fade is leaving, or empty once it has settled
    };
    [[nodiscard]] ClipReadout clipReadout(const std::string& nodeName, double now) const;
    // ADR-821: what the first rig on `nodeName` measures its clips as, computed on first request and
    // shared across every node instancing the same asset. Null for a node with no rig.
    [[nodiscard]] const ClipSemanticsTable* clipSemanticsFor(const std::string& nodeName) const;
    // ADR-2129: `blendFrom` is the second the cross-fade starts when it is not `now` (the phase origin): a cue
    // with an offset. Unset: `now`.
    bool setNodeAnimation(const std::string& nodeName, const std::string& state, double now,
                          float blend = -1.0f, float speed = 1.0f, bool rebase = false,
                          std::optional<bool> loop = std::nullopt, std::optional<double> blendFrom = std::nullopt);
    // What the last update() spent on posing, and how many rigs it skipped.
    [[nodiscard]] const RigStats& rigStats() const { return rigStats_; }
    // ADR-2223 (115): the navigated crowd, read-only (labs, tests, the debug view).
    [[nodiscard]] const crowd::CrowdWorld& navigatedCrowd() const { return crowd_; }
    [[nodiscard]] crowd::CrowdWorld& navigatedCrowd() { return crowd_; }
    // ADR-2225 (B3b part 2, piece E): the crowd block as the scene says it, and the Session tools' edits of it. A
    // block the caller has validated (`crowd::crowdFromJson`) replaces the old one: the crowd and its navigation mesh are
    // installed again, the parameters of a crowd name that is new are registered (an old one keeps its values), and one
    // no node names is unregistered. The caller re-binds the engine's routes and tracks afterwards.
    [[nodiscard]] const crowd::CrowdDesc& crowdDesc() const { return crowdDesc_; }
    void setCrowdDesc(crowd::CrowdDesc desc);
    // The surface the installed crowd walks on (null when no group exists, or none is walkable).
    [[nodiscard]] const nav::INavSurface* crowdSurface() const {
        return crowdSurface_ != nullptr && crowdSurface_->valid() ? crowdSurface_.get() : nullptr;
    }
    // Puts a node in a crowd (`animation.crowd`; "" takes it out). False for an unknown node.
    bool setNodeCrowd(const std::string& node, const std::string& group);
    // Installs the crowd again; `fresh` also throws away the navigation mesh and its caches, so it is built from the
    // scene as it is now (nav.build).
    void rebuildNavigation(bool fresh);
    // The surface the block asks for, made now (a path query when no group exists to hold one). Null when none is walkable.
    [[nodiscard]] std::unique_ptr<nav::INavSurface> makeNavSurface();
    // ADR-2228: this frame's crowd diagnostics as line segments (points in pairs, a colour per segment). Kept
    // here rather than in `Scene`: they are a debug layer's input, not something any renderer draws.
    [[nodiscard]] const std::vector<glm::vec3>& crowdDebugPoints() const { return crowdDebugPoints_; }
    [[nodiscard]] const std::vector<glm::vec4>& crowdDebugColors() const { return crowdDebugColors_; }
    // ADR-2221: the navigation mesh (null unless the crowd block's surface is `navmesh`) and its edges.
    [[nodiscard]] const nav::NavMesh* navMesh() const { return navMesh_.get(); }
    [[nodiscard]] const std::vector<glm::vec3>& navDebugPoints() const { return navDebugPoints_; }
    [[nodiscard]] const std::vector<glm::vec4>& navDebugColors() const { return navDebugColors_; }

    // Re-parents `name` under `parent` ("" = root). Errors: unknown node, a cycle.
    Result<void> setParent(const std::string& name, const std::string& parent);
    // World transform of a node (parent chain applied, parameters included), without the root
    // scale/rotation. Unknown parents are treated as roots.
    [[nodiscard]] Transform nodeWorldTransform(const CompositionNode& node) const;
    // What a node actually occupies in the world, measured from the flattened scene rather than
    // from the asset file: the box the editor outlines, sits a gizmo in the middle of, and tests a
    // box-selection against has to be the box that is on screen. A Group has no geometry of its
    // own, so its bounds are the union of its descendants' -- which is what makes a group possible
    // to grab. Rebuilds the scene first when it is dirty, because bounds read from a stale
    // flattening are bounds of the world as it was before the last edit.
    [[nodiscard]] WorldBounds nodeBounds(const std::string& name);
    // The eight world-space corners of every mesh the node draws, un-boxed. What a "does it fit
    // inside a cylinder" question needs: the axis-aligned box of a rotated body is larger than the
    // body by up to its own diagonal, which on a 3.6x farm animal is a metre of beam.
    [[nodiscard]] std::vector<glm::vec3> nodeCorners(const std::string& name);
    // ADR-2179: the world-space positions of the vertices the node's meshes draw (rest pose; a mesh's every
    // `stride`-th vertex when the node holds more than `maxPoints`, so the cost is bounded). What a screen rectangle
    // of the node's geometry is projected from: tighter than any box, which on a sparse sculpture is a frame wider
    // than the sculpture. Empty for a node with no entity meshes (a procedural, a group): use nodeCorners.
    [[nodiscard]] std::vector<glm::vec3> nodeVertices(const std::string& name, std::size_t maxPoints = 200000);

    // ADR-703. What an entity-owned effect needs of the node it is attached to, from the LAST
    // FLATTENING (the rule `NodeRange::world` explains): its drawn world matrix, the world AABB of
    // its drawn meshes, and its range in `scene().entities`. False when there is no such node or
    // nothing has been flattened. Const and allocation-free: the effect evaluator asks it per frame.
    [[nodiscard]] bool nodeView(std::string_view node, world::NodeView& out) const;

    // ---- what a node contributes to the picture (`stage::IVisualPlacement`) ----
    //
    // "Where is this node's contribution to the picture centred, and where is the node itself?"
    // Both in world, both read out of the *flattened* scene -- so both carry the parent chain, the
    // parameter finals, the entity offsets, and whatever the asset does inside its own node.
    //
    // The centre, per node kind, and each is the honest answer for that kind rather than a rule
    // bent to fit:
    //
    //   Particles   the emitter's world point. A tractor beam authored 2.05 m under a tilted saucer
    //               has an axis that is not the saucer's origin, and the axis is the thing anything
    //               lining up with the beam must line up with.
    //   meshes      the centre of the box those meshes occupy. A farm GLB is not centred on its own
    //               origin; that offset is an asset property, it rotates with the body, and it is
    //               what a viewer is looking at.
    //   else        the node's own origin. A procedural draws through a point cloud rather than
    //               through scene entities, and its origin is the best answer available without
    //               walking a cloud every frame -- which would cost more than the whole director
    //               and would be the wrong number anyway for a scatter layer.
    //
    // `const`, and deliberately **does not rebuild**: the director runs before the entity pass that
    // writes the finals the next flattening reads, so this is last frame's answer by construction.
    // Rebuilding here to hide that would be a second flattening per frame *and* would still be a
    // different frame's answer from the one the renderer used. False while the scene is dirty --
    // frame zero, and after a structural edit -- so the caller falls back rather than reading a
    // stale box as if it were current.
    [[nodiscard]] bool visualPlacement(std::string_view node,
                                       stage::VisualPlacement& out) const override;

    // ---- a scrub that replays the director (ADR-671) ------------------------------------------
    //
    // What `Engine::seekSeconds` calls. The director is reset (ADR-209) and then **replayed** step
    // for step with the entities -- staging first, the entity step, the node offsets written back
    // -- so the craft, the animals it lifts and every character that perceives them land where a
    // play from zero puts them (ADR-360). The owner's ruling of 2026-09-21 replaces ADR-209's "a
    // scenario picks up again on the next frame": a scrub into an abduction shows it mid-cycle.
    //
    // The director asks where nodes are *drawn* (`Anchor::Drawn`), which a play answers from the
    // previous frame's flattening. The replay does not flatten; it answers from `ReplayPlacement`,
    // the same arithmetic over the same parameter finals, captured after each replayed step -- one
    // step old, as the play's is.
    //
    // ADR-700: and it does it from the nearest simulation checkpoint rather than from a reset, so
    // it is exact at any time rather than inside ninety seconds. The composition's half of a
    // checkpoint is the director (whole), the bases it wrote, and `ReplayPlacement`.
    //
    // ADR-870: `signals`, when given, is the host's deterministic signal pipeline. The replay builds
    // its bus at every step before the director, hands that bus to the director and the entities
    // exactly as a play frame does, and carries the pipeline's state in every checkpoint. Null --
    // live mode, or no audio -- replays with no bus, as before.
    // ADR-3230: what else asks nodes for clips besides the bodies above -- a sequence's cues. A seek applies
    // `apply` on every replayed step, after the bodies, as a frame does. `nodes` are the ones it may ask, and
    // `key` changes with anything that changes its answers. Read by the next seek.
    struct ClipCueSource {
        std::vector<std::string> nodes;
        std::function<void(double seconds)> apply;
        std::uint64_t key = 0;
    };
    class PoseReplay; // composition.cpp
    // ADR-3231: what touches what, recorded at the end of every step -- a play's frame, and each step a seek
    // replays -- and carried in the seek's checkpoints. A scene records when it has plants and something that moves,
    // because the plants lean (ADR-3235); this asks for it whatever the scene has. A scene that needs neither pays
    // nothing.
    void setContactRecording(bool on);
    // Whether seeks are a render's, which seeks once and then owns every frame, rather than somebody scrubbing.
    void setSeekForRender(bool on) { seekForRender_ = on; }
    // Whether the scene answers what is touched. On, except where only the record is wanted.
    void setContactResponses(bool on);
    [[nodiscard]] const contact::Recorder* contacts() const; // null while off
    // While held, a thing that is moved is not looked for where it now is: that costs a frame. It is once it is let go (ADR-3251).
    void holdContacts(bool on);
    [[nodiscard]] std::uint64_t contactSetUps() const { return contactSetUps_; } // how often what could be touched was looked over
    [[nodiscard]] std::uint64_t flightsWorkedOut() const { return flightsWorkedOut_; } // ADR-3255
    // ADR-3284: the contacts the sequence's performances were made to make. Recorded with the others, at their planned seconds.
    void setPlannedContacts(std::vector<contact::Plan> plans);
    // ---- ADR-3254: things a hand carries ----
    // What came of each plan that carries, in the order they begin. Where a carried thing is, is worked out from the second
    // that is drawn and written nowhere: its parameters keep the place it was authored at.
    struct CarryReport {
        std::string who;    // the node
        std::string entity; // what the record of contacts calls it
        std::string joint;
        std::string part;   // and that
        std::string thing;
        double from = 0.0;
        double to = 0.0;
        bool carried = false;
        std::string why;                // it was not, and this is why
        std::vector<std::string> notes; // it was, and this is worth knowing
        std::optional<float> below;     // metres from its lowest point down to the ground where it was let go; under zero: in it
        std::string ground;             // what that is
        enum class Down : std::uint8_t { NotAsked, Rests, InTheAir, InTheGround } down = Down::NotAsked;
        // ADR-3255: it was to fall or to be thrown.
        struct Flight {
            bool asked = false;
            bool flies = false;
            bool taken = false;        // a hand takes it before it lies still
            std::string why;           // it does not, and stays where the hand left it
            bool lands = false;        // and meets something
            double landsAt = 0.0;      // the second, and where
            glm::vec3 landsOn{0.0f};
            std::string ground;        // what it meets first
            double rests = 0.0;        // the second from which it lies still
            glm::vec3 place{0.0f};     // where its middle is then
            std::optional<double> passesAt; // of a throw to a place in the air: the second its middle is there
            std::optional<float> missed; // of a throw: metres from the place it was aimed at
            std::vector<std::pair<double, std::string>> later; // notes by when they come true: a hand may take it before
            [[nodiscard]] bool operator==(const Flight&) const = default;
        } flight;
        [[nodiscard]] bool operator==(const CarryReport&) const = default;
    };
    [[nodiscard]] const std::vector<CarryReport>& carryReports() const { return carryReports_; }
    // Where a node would be if no hand had moved it: what an edit of its place starts from.
    [[nodiscard]] Transform nodeUncarriedWorldTransform(const CompositionNode& node) const;
    // ---- ADR-3238: what answers a contact ----
    // The scene's "contacts" block, checked by `contact::rulesFromJson`.
    void setContactRules(contact::RuleSet rules);
    [[nodiscard]] const contact::RuleSet& contactRules() const { return contactRules_; }
    // The shots an override may name.
    void setContactShots(std::vector<contact::ShotSpan> shots);
    [[nodiscard]] const contact::Responder& contactResponder() const { return responder_; }
    // What the rules made of the contacts at the last frame, newest first.
    [[nodiscard]] const std::vector<contact::Answer>& contactAnswers() const { return answers_; }
    // The names a crowd's footfalls index by `surface`.
    [[nodiscard]] const std::vector<std::string>& crowdSurfaces() const { return crowdSurfaces_; }
    // What the rules' `pulse`s add to the parameters at `now`: after the routes, which they are like. A frame knows the
    // contacts up to the one before it, `step` seconds ago, and a frame a seek lands on is held to the same.
    void applyContactPulses(params::ParameterSet& params, double now, double step);
    // The signals the rules can send, and each one sent up to `now` - `step`, oldest first.
    struct ContactSignal {
        double at = 0.0;
        float strength = 0.0f;
    };
    [[nodiscard]] std::vector<std::string> contactSignalNames() const;
    [[nodiscard]] const std::map<std::string, std::vector<ContactSignal>>& contactSignals(double now, double step);
    [[nodiscard]] std::uint64_t contactSignalsRevision() const { return sentRevision_; } // another number when they changed
    [[nodiscard]] std::uint64_t contactRulesKey() const { return std::hash<std::string>{}(contactRulesText_) ^ contactShotsKey_; }
    // Also work out, in a seek, how far each foot was drawn from the ground it was put on. It poses those characters
    // at every step replayed, so only a scan asks for it. By record.
    void setContactMeasuring(bool on);
    [[nodiscard]] const std::vector<contact::DrawnFoot>& drawnFeet() const { return drawnFeet_; }
    // What the navigated crowd touches up to `seconds`, counted by running a copy of it.
    [[nodiscard]] contact::CrowdTally tallyCrowd(double seconds, const std::function<bool()>& cancelled = {});
    void setClipCueSource(ClipCueSource source) { clipCues_ = std::move(source); }
    void seekWithDirector(double seconds, params::ParameterSet& params, entity::SeekBudget budget,
                          double step = 1.0 / 60.0, entity::ReplaySignalSource* signals = nullptr);

    // ---- ADR-703: HIST, the transform history entity effects read -----------------------------
    //
    // The bank is the engine's (world/effects/history_bank.hpp). The composition RECORDS it --
    // `recordHistory` after each played frame's flattening, and the seek replay above at every
    // replayed step -- and carries it in the ADR-700 checkpoint, so a scrub to second N holds the
    // history a play to N recorded. Null (the default) records nothing and leaves the replay and
    // its checkpoints exactly as they were.
    void setHistoryBank(world::HistoryBank* bank) { historyBank_ = bank; }
    [[nodiscard]] world::HistoryBank* historyBank() const { return historyBank_; }
    // One sample per subscribed node at `seconds`: its drawn world transform, the root fold and the
    // parent chain over the parameter finals -- the flattening's arithmetic and `ReplayPlacement`'s --
    // and which placement of the bodies that move it the sample belongs to (ADR-911, 2026-09-27).
    // `automation` re-applies the play's transform automation, for the replay, which has none.
    void recordHistory(world::HistoryBank& bank, double seconds,
                       const world::HistoryAutomation* automation = nullptr) const;
    // ADR-911: the nodes the camera rigs read the past of -- every rig whose eye is lagged or whose
    // subject reference is smoothed -- as HIST subscriptions, each as deep as its rig reads. The host
    // folds them into its set (`Engine::refreshHistorySubscriptions`), so a camera's history is
    // recorded by a play, rebuilt by the seek replay and carried in the checkpoints exactly like an
    // effect owner's, and the camera is as seek-exact as they are.
    void appendCameraHistoryNeeds(std::vector<world::HistorySubscription>& out) const;

    // ---- Effect Library Wave 2: XFORM, the render-transform offsets --------------------------
    //
    // The frame is the engine's, built by the Geometry-stage builder BEFORE `update` (rendering-
    // architecture §3). The flatten composes each named node's offset into that node's transform
    // while it walks the nodes, so its children, lights, emitters, meshes, its drawn view
    // (`nodeView`, `visualPlacement`) and `prevModel` all include it. `nodeWorldTransform` does NOT:
    // it is the simulation's, the camera rigs' and HIST's answer, and the offset is visual-only.
    // Null, or a frame with no live offset, is the flatten exactly as it was before XFORM existed.
    void setEffectOffsets(const world::TransformFrame* frame) { effectOffsets_ = frame; }
    // ADR-906: the engine's trigger clock, bound for the frame BEFORE `update` -- where a field with
    // a `trigger` counts its clock from (`resolveFieldTriggers`, at the end of the parameter pass).
    // Null -- a composition no engine drives -- leaves every triggered field silent.
    void setTriggerClock(const world::TriggerClock* clock) { triggerClock_ = clock; }
    // ADR-1116: the audio history Spectrum and Onset fields read, handed to the scene's FieldSet on
    // every flatten. The engine's; null leaves every audio field silent.
    void setAudioHistory(std::shared_ptr<const spatial::AudioHistory> audio) { audioHistory_ = std::move(audio); }
    // ADR-1221: the engine's analysed track (null with live input) and the audio's length, for the Astral Forge's
    // song conductor, which reads the whole song (sections, phrases, kicks) to look ahead.
    void setAnalysisTrack(std::shared_ptr<const analysis::AnalysisTrack> track, double durationSeconds) {
        analysisTrack_ = std::move(track);
        analysisDuration_ = durationSeconds;
    }
    // ADR-1119: the simulation input key the engine computed this frame (FieldSet::inputKey).
    void setSimulationInputKey(std::uint64_t key) { simulationInputKey_ = key; }
    // The node's world transform as the flatten DRAWS it: `nodeWorldTransform` with every offset on
    // the node and its ancestors composed in. Equal to `nodeWorldTransform` when none applies.
    [[nodiscard]] Transform nodeDrawnWorldTransform(const CompositionNode& node) const;
    [[nodiscard]] const std::vector<std::unique_ptr<CompositionNode>>& nodes() const { return nodes_; }
    // ---- composition (ADR-038) ----
    // What the frame is about: focal points, depth layers and exclusion regions. Its fields are
    // appended to the scene's field set at every rebuild under reserved "composition.*" names.
    [[nodiscard]] const CompositionData& composition() const { return compositionData_; }
    void setComposition(CompositionData data) {
        compositionData_ = std::move(data);
        dirty_ = true;
    }

    // How coarse the navigation graph is, in metres (ADR-193). The default of 4 m is a judgement
    // about Glowmere-sized worlds; a tighter world wants a finer grid and a vast one cannot afford
    // it, and until now neither could say so -- the field existed with no setter and no scene key,
    // so its documented "0 disables pathfinding" escape hatch was unreachable.
    //
    // Marks the composition dirty, because the grid is baked during a rebuild and a cell size that
    // takes effect at some unrelated later flatten is worse than one that cannot be set.
    void setNavCellSize(float metres) {
        const float clamped = metres <= 0.0f ? 0.0f : std::clamp(metres, 0.5f, 64.0f);
        if (clamped == navCellSize_) {
            return;
        }
        navCellSize_ = clamped;
        dirty_ = true;
    }
    [[nodiscard]] float navCellSize() const { return navCellSize_; }

    // How wide the body the navigation graph is built for is, in metres (ADR-199).
    //
    // The grid already inflates every solid by a body radius when it decides which cells are
    // blocked -- it just used the *world's* default of 0.45 m, a person. Glowmere Valley 2's
    // inhabitants are six metres tall with a 2.4 m radius, so every path was planned through gaps
    // they do not fit in, and the per-frame penetration resolve then fought the walk: measured,
    // `sage` spent one unbroken stretch of 62 seconds playing a walk cycle and going nowhere, and
    // `rook` and `ember` were under a centimetre a frame for more than half of theirs.
    //
    // Scene-level rather than per-character, because there is one grid per world -- see ADR-195 and
    // ADR-196, which both record the same limitation. Set it to the widest body that has to route.
    void setNavBodyRadius(float metres) {
        const float clamped = std::clamp(metres, 0.0f, 40.0f);
        if (clamped == navBodyRadius_) {
            return;
        }
        navBodyRadius_ = clamped;
        dirty_ = true;
    }
    [[nodiscard]] float navBodyRadius() const { return navBodyRadius_; }

    // How deep a walker will wade, in metres. 0 -- the default -- is a walkable set that stops at
    // the waterline, which is what every scene written before this key existed was authored
    // against; see `world::WalkRules::wadeDepth` for why the default is not a plausible ankle
    // depth. Above 0, shallow water joins the walkable set, the navigation graph prices it, and
    // `explore` slows down in it.
    //
    // Scene-wide rather than per-character, and deliberately: the graph is baked once and every
    // walker shares it, so a character that waded deeper than the grid was built for would plan
    // against a walkable set it does not agree with.
    //
    // Marks the composition dirty for the same reason the cell size does -- the grid is baked
    // during a rebuild, and a wade band that takes effect at some unrelated later flatten is worse
    // than one that cannot be set.
    void setNavWadeDepth(float metres) {
        const float clamped = std::clamp(metres, 0.0f, 8.0f);
        if (clamped == navWadeDepth_) {
            return;
        }
        navWadeDepth_ = clamped;
        dirty_ = true;
    }
    [[nodiscard]] float navWadeDepth() const { return navWadeDepth_; }

    // ---- heroes (ADR-072, authored in ADR-074) ----
    // What in this scene is worth travelling towards. A peer of CompositionData rather than a part
    // of it: focal points say where the frame should point, and a hero says what the thing there
    // *is* -- how big, how important, what colour it owns and how it answers the music. Until now
    // the only producer of heroes was the world composer, so a hand-authored scene had nothing that
    // a camera director could be pointed at and no route by which a reaction profile could reach
    // Glowmere's elder.
    //
    // Deliberately does not mark the composition dirty and never reaches `scene_`: heroes are a
    // description of what has already been placed by the scene's own nodes, so declaring one must
    // not be able to move, resize or relight anything. A rebuild triggered from here would be a
    // rebuild that only risks changing a frame.
    [[nodiscard]] const std::vector<world::HeroPoint>& heroes() const { return heroes_; }
    // ADR-1097: the node's importance as the live levers read it (authored, else Hero for a hero, else Normal).
    [[nodiscard]] Importance importanceOfNode(const CompositionNode& node) const;
    // ADR-1109: the names of the nodes that are heroes at the last flatten, sorted (the entity bands read it).
    [[nodiscard]] const std::vector<std::string>& heroNodes() const { return heroNodes_; }
    // The same heroes with their **authored** positions rather than their live ones, which is what
    // every serialiser wants and what `heroes()` cannot give it.
    //
    // `heroes()` returns positions that follow their node's final, so a hero riding a moving body
    // moves with it -- required by the director and by the editor, and wrong to write to a file.
    // Saving `heroes()` is what walked `ember` 68 m per save until 2026-09-22. Both the scene
    // serialiser and `Engine::projectDocument` go through here instead.
    [[nodiscard]] std::vector<world::HeroPoint> authoredHeroes() const;
    // Rejects the whole set rather than dropping the bad member, and names it. A hero silently
    // dropped is a camera director that frames nothing with no explanation of why.
    Result<void> setHeroes(std::vector<world::HeroPoint> heroes);

    // ---- effects (ADR-702) -----------------------------------------------------------------------
    //
    // The scene's ONE effect list: every effect instance on every owner -- the World, an entity, a
    // camera, a light -- round-tripped as `"effects"`. Before ADR-702 there were two lists here,
    // `worldEffects` (ADR-207's surface waves) and `atmosphericEffects` (ADR-230's sky and medium
    // effects), with two setters and two serialisers; "the World's effects" and "rook's effects" are
    // now two filtered views of this list (`world::effectsOf`), stored grouped by owner in stack
    // order (see `world/effects/effect_stack.hpp`).
    //
    // Nothing here *runs* them -- resolving a source to a world position needs the camera, the shot
    // schedule and the transport clock, all of which the Engine has and a Composition does not. And
    // nothing here registers their parameters: the Engine does, into a container it releases
    // wholesale, so there are no effect pointers in this class to go stale.
    [[nodiscard]] const std::vector<world::EffectInstance>& effects() const { return effects_; }
    // Rejects the whole set on a duplicate id, an unsupported owner, a broken stack order or an
    // invalid effect, and names it -- an effect silently dropped is one that never fires with
    // nothing saying why.
    Result<void> setEffects(std::vector<world::EffectInstance> effects);

    // ---- authored lights (ADR-278) ---------------------------------------------------------------
    //
    // A light a scene file wrote down, round-tripped as a top-level `"lights"` array. Before this
    // there were four ways a light could come into existence -- a rig, a glTF asset's own
    // KHR_lights_punctual, the procedural ecology, and the one default key -- and none of them was
    // a scene file, so a scene could describe every other thing in the world and not the light
    // on it.
    //
    // **Precedence**, written down here because four sources with no stated order is how the defect
    // went unnoticed. `rebuild` adds these after a node's asset lights and before the default key,
    // and `defaultKeyLight()` is added only when there is no rig and no light at all -- so
    // authoring one light replaces the default and authoring none keeps it. A rig is *not*
    // replaced: rig lights are appended every frame alongside these, the same way a glTF lamp and
    // a rig already coexist, because a rig lights the subject and an authored light lights the
    // world, and a scene that wants only its own simply has no rig.
    //
    // `node` is the answer to the question a `NodeKind::Light` would have answered. An authored
    // light naming a node is expressed in that node's local frame and rides its world transform
    // every frame -- so a lamp on a moving vehicle moves, and hiding the node puts the light out --
    // without a thirteenth case in a `NodeKind` switch that `nodeKindName`, the editor, the brush,
    // the context menu and the graph would each have to decide what "a node that is not geometry"
    // means for. An empty `node` is a world light, positioned where the file says.
    // `id` is the light's identity; `light.name` is only what it is called.
    //
    // They were one string, and rename is what separated them. A parameter path, a modulation
    // route's target and a timeline track's target are all `lights/<...>/<field>`, so while that
    // `<...>` was the display name, renaming a light silently orphaned every route and track bound
    // to it -- the "Hero Mushroom Pulse" defect, 511 occurrences across 22 files, one format over.
    // The two answers were to re-point every binding on every rename, or to stop keying on a
    // mutable string. This is the second: with an id there is nothing to re-point, because nothing
    // moved.
    //
    // **An id is derived from the sanitised name when a scene file does not give one.** That is
    // what keeps the 81 shipped projects keyed on `lights/celestial-key/intensity` resolving -- the
    // id happens to equal the old name, so every existing binding still finds its light, and the
    // first rename moves the name while the id stays put. `toJson` writes `id` only when it differs
    // from `sanitise(name)`, so a scene nobody has renamed stays byte-identical and the key appears
    // exactly when it has become load-bearing.
    struct AuthoredLight {
        PunctualLight light;  // world space, or the node's local space when `node` is set
        std::string node;     // the composition node this light rides, or empty
        std::string id;       // stable parameter-path identity; empty means "derive from the name"
    };
    // The id a light answers to: its own, or the one derived from its name. A free function because
    // the loader, the editor and the tests all have to agree on the derivation, and because the
    // rule must be checkable without a composition.
    [[nodiscard]] static std::string authoredLightId(const AuthoredLight& light);
    // ADR-2681: a default light's every field (all but `name`), spelled as a scene file spells them: the defaults
    // the API's key lookup reports for `/lights/*`.
    [[nodiscard]] static nlohmann::json authoredLightDefaultsJson();
    // An id not already in `taken`, derived from `name` and suffixed when it collides. What the
    // editor mints for a new or a duplicated light.
    [[nodiscard]] static std::string uniqueAuthoredLightId(std::string_view name,
                                                           std::span<const std::string> taken);
    [[nodiscard]] const std::vector<AuthoredLight>& authoredLights() const { return authoredLights_; }
    // Where an authored light is, for the renderer and the editor alike: `local` is its own position (modulation
    // included), `frame` the world transform of the node it rides (identity without one), `position` the two composed.
    struct LightPlace {
        Transform frame;
        glm::vec3 local{0.0f};
        glm::vec3 position{0.0f};
    };
    [[nodiscard]] LightPlace authoredLightPlace(std::size_t index) const;
    // The authored lights as *structure*: what `setAuthoredLights` was given, untouched by the
    // per-frame parameter writeback.
    //
    // `authoredLights()` is deliberately not that. `applyParameters` writes each light's live base
    // values back into it so that "Save Scene As..." records what the user set rather than what the
    // file said (ADR-225) -- which is right for a scene and wrong for the project's record, because
    // a project already answers every one of those numbers in its `parameters` block (ADR-271).
    // Comparing the parameter-baked list against the scene made an untouched project write a whole
    // copy of its lighting: measured on `tree-of-life-floating-island.json`, three lights differing
    // only in the fields that project already overrides. So the project owes the **set** -- which
    // lights exist, of what type, riding which node -- exactly as ADR-330 framed it for nodes.
    [[nodiscard]] const std::vector<AuthoredLight>& authoredLightsRest() const { return authoredLightsRest_; }
    // `authoredLightsRest()` in the serialisation a scene file would have given it, for
    // `authoredLightsAgainst`. A method rather than a free function because the converter it needs
    // is file-local.
    [[nodiscard]] nlohmann::json authoredLightsRestJson() const;

    // The live knobs of one authored light (ADR-358). Registered under
    // "lights/<name>/", which is the path `GltfScene` already gave an *imported* light's
    // intensity, so the two lighting sources answer to the same prefix.
    //
    // Azimuth and elevation describe **where the light comes from**, in world space, which is the
    // way a person describes a sun: elevation above the horizon, azimuth clockwise from +Z through
    // +X. Deliberately NOT the camera-relative frame `LightRig` uses -- an authored light is a
    // property of the world, and a scene whose sun swings round as the camera orbits is the exact
    // failure the brief's §15 names. Only an aimed light (directional or spot) gets them.
    //
    // `angularSize` is the apparent DIAMETER of the source in degrees and it drives
    // `PunctualLight::softness`, one for one. That is a calibration and not a physical solid
    // angle: the renderer's penumbra is a PCSS filter width in shadow-map texels, not a cone, and
    // shaders/shadows.wgsl clamps its blocker search at `softness * 6` texels capped at 24 -- so
    // the picture stops changing somewhere above four degrees. Read it as "the sun is about a half
    // and a soft celestial source is two to four", and see the ADR for what it is not.
    struct AuthoredLightParams {
        params::Parameter<bool>* enabled = nullptr;
        params::Parameter<float>* intensity = nullptr;
        params::Parameter<glm::vec3>* color = nullptr;
        params::Parameter<float>* azimuth = nullptr;   // degrees, world, source side; aimed lights only
        params::Parameter<float>* elevation = nullptr; // degrees above the horizon; aimed lights only
        params::Parameter<float>* angularSize = nullptr;
        params::Parameter<float>* shadowStrength = nullptr;
        // The rest of what a person manipulates. `position` is the one that unblocked the editor:
        // every transform here is a parameter write, and that is the whole of what makes a gizmo
        // drag undoable, keyable and modulatable -- so until this existed no gizmo could move a
        // light at all, whatever the viewport drew.
        //
        // Absolute, seeded from the scene, never multipliers over it. ADR-271 is the cautionary
        // tale: a control displaying metres while writing a ratio put `0.0538` in a project file
        // for a beam somebody had set to 0.42 m, and no one reading that file could tell.
        params::Parameter<glm::vec3>* position = nullptr;   // metres, world or the node's local frame
        params::Parameter<float>* range = nullptr;          // metres; 0 = infinite
        params::Parameter<float>* innerCone = nullptr;      // DEGREES, like the file; spot only
        params::Parameter<float>* outerCone = nullptr;      // degrees; spot only
        params::Parameter<float>* temperature = nullptr;    // Kelvin
        params::Parameter<float>* tint = nullptr;
        params::Parameter<float>* width = nullptr;          // area emitters
        params::Parameter<float>* height = nullptr;
        params::Parameter<float>* radius = nullptr;
        params::Parameter<bool>* castsShadow = nullptr;
        params::Parameter<bool>* contactShadow = nullptr;
        params::Parameter<float>* shadowBias = nullptr;
        params::Parameter<float>* volumetric = nullptr;
    };
    static void bakeLight(const AuthoredLightParams& params, PunctualLight& light);
    // Where a light's source sits, as the two angles above, given the direction it travels.
    // Free functions rather than methods because the inverse pair has to be checkable without a
    // composition, and because the editor and the tests both want them.
    static void lightAngles(const glm::vec3& travelDirection, float& azimuthDegrees, float& elevationDegrees);
    [[nodiscard]] static glm::vec3 lightDirectionFromAngles(float azimuthDegrees, float elevationDegrees);
    // Rejects the whole set on a duplicate or empty name, and names it, for the reason
    // `setEffects` does: a name is half of an identity, and a light nobody can name is a light
    // nobody can find in a frame that has thirty of them.
    Result<void> setAuthoredLights(std::vector<AuthoredLight> lights);
    // Every gltf node's `materialTextures` as one object (node name -> the key's value), only for nodes that have any:
    // what an undo records and puts back. Setting it replaces every node's and rebuilds the scene on the next frame;
    // a node name that is not in the scene, or a block the loader refuses, is an error and changes nothing.
    [[nodiscard]] nlohmann::json materialTexturesJson() const;
    Result<void> setMaterialTexturesJson(const nlohmann::json& all);

    // Bumped by every accepted `setHeroes`. A counter rather than a comparison of the lists,
    // because what reads it is asking "is the shot I cut still the shot these heroes describe" --
    // a question about *when*, not about which fields differ -- and because comparing two vectors
    // of heroes every frame to answer "no" is work nobody needs done.
    [[nodiscard]] std::uint64_t heroRevision() const { return heroRevision_; }
    // Bumped when a hero's *geometry* settles somewhere new -- it followed its object, or somebody
    // moved its aim or its stand-off -- as opposed to the set of heroes changing.
    //
    // Two counters because the two want different answers from the camera director. Changing the
    // cast is a decision and re-cuts the film at once, wherever the playhead is. A hero moving is
    // usually the *world* moving: Glowmere's wanderer walks, so following it bumped this several
    // times a minute, and each bump re-cut the whole film under a running playhead -- which is how
    // the director ended up apparently stuck on one hero during playback.
    [[nodiscard]] std::uint64_t heroPlacementRevision() const { return heroPlacementRevision_; }
    // Replaces one hero, validated on its own. For editing what a hero *is* -- its importance, where
    // on the object the camera looks, how far it stands off -- without the whole-set semantics of
    // `setHeroes`: the change lands immediately and the revision waits for the settle, so dragging a
    // slider does not re-cut the film sixty times a second.
    Result<void> editHero(const std::string& name, const world::HeroPoint& value);
    // How long a hero's object has to stop moving before the declaration is considered settled and
    // the revision moves. Exposed so a test does not have to sleep.
    void setHeroSettleSeconds(double seconds) { heroSettleSeconds_ = std::max(0.0, seconds); }

    // The shots a directed sequence baked, so the camera's aim can follow their heroes (ADR-158).
    //
    // Set by `app::installSequence` and cleared when the camera is handed back. Entries whose hero
    // is not in `heroes()`, or whose shot is not the one the playhead is in, do nothing -- so a
    // stale table is inert rather than wrong, which matters because the table outlives the heroes
    // it names whenever somebody unstars one.
    //
    // Round-trips with the project, next to the timeline tracks it accompanies, because an offline
    // render reloads the project before drawing it: a table that only lived in memory would make a
    // rendered file differ from the window that asked for it, which is the one thing a deterministic
    // engine may not do.
    void setAimFollow(std::vector<AimFollow> shots);
    [[nodiscard]] const std::vector<AimFollow>& aimFollow() const { return aimFollow_; }

    // ADR-892: the director's cut in force is a continuous take, and a continuous take owns the
    // frame. While this is set the active camera is the main camera at every instant: authored
    // shots and event cameras are ignored, not deleted, so directing again in Edited sequence or
    // Song Mode brings ADR-245's precedence back exactly.
    //
    // Set by `app::installSequence` (true only in `ContinuousShot`), parked and restored with the
    // rest of the director's cut, and saved beside `cameraAimFollow`. A stored fact about the bake
    // rather than a reading of `AutoDirectorSettings::mode`, because that mode defaults to
    // Continuous: every project that never directed, and every project cut before this existed,
    // would otherwise lose its camera track. False is every such project, unchanged.
    void setContinuousTake(bool on) { continuousTake_ = on; }
    [[nodiscard]] bool continuousTake() const { return continuousTake_; }

    // ---- multiple cameras (ADR-245) ------------------------------------------------------------
    //
    // The camera collection, the authored shot track and the resolved active camera. See
    // `scene/camera_rig.hpp` for what each of those three is and why they are three things.
    //
    // A composition that has never been touched holds exactly one camera -- the main one, which is
    // the `camera/*` block this file has always had -- and no shots, so `resolveActiveCamera`
    // answers "the main camera" at every instant and the frame is evaluated by the code that was
    // here before. That is the backward-compatibility story in one sentence.
    [[nodiscard]] const CameraDirection& cameraDirection() const { return cameraDirection_; }
    // Replaces the collection. Refuses an invalid one whole (a shot naming a camera that is not
    // there, a duplicate slug) and leaves the old one in place, then re-registers the per-camera
    // parameters. Call `Engine::refreshCameraParameters` rather than this from the application, so
    // the timeline re-binds onto the channels that now exist.
    [[nodiscard]] Result<void> setCameraDirection(CameraDirection direction);
    // Which camera is on screen this frame and why. **The one published answer**: nothing else in
    // the engine decides this, and a consumer that wants the pose reads `Scene::camera` as it
    // always has. Updated once per frame inside `applyParameters`.
    [[nodiscard]] const ActiveCameraState& activeCamera() const { return activeCamera_; }
    // ---- what the viewport is looking through (ADR-391) -----------------------------------------
    //
    // **Navigating the view is no longer the same act as modifying the film's camera.**
    //
    // The viewport used to *be* `camera/*`: a drag wrote `camera/position` and `camera/target`, so
    // flying around to look at something was an edit to the deliverable. On a directed project that
    // meant a drag could only be honoured by discarding the director's bake (ADR-386's lock), and
    // "look through that camera" could not be built at all, because there was no pose in this
    // engine that the film did not own.
    //
    // There is one now. The viewport has a mode, and the mode says where the frame comes from:
    //
    //   Film    -- the director's answer, `camera/*`, the active rig. Exactly as before, and **the
    //              only value any render path ever sees**: this is default-constructed state that
    //              nothing but the editor writes, and it is not serialised, so an offline render,
    //              a RenderJob and a sequence render cannot inherit an editor's navigation.
    //   Editor  -- a pose the editor owns (`editorCamera()`), which drags, the wheel, frame-selected
    //              and "go to camera" write. Never reaches `camera/*` and never reaches a file.
    //   Through -- pinned to one authored rig whatever the director is doing.
    //
    // **Applied to the frame, never inside the resolver.** This is the same rule free-roam obeyed
    // and the reason it is stated twice: `resolveActiveCamera` stays a pure function of (cameras,
    // shots, events, time), `activeCamera()` keeps answering with the camera that owns the *film*,
    // and all that changes is the pose written into `scene_.camera` for display. What free-roam got
    // wrong was only its destination -- it redirected to the MAIN camera, and the main camera *is*
    // `camera/*`, so navigating still wrote the film. It is superseded by `Editor` rather than kept
    // beside it: two overlapping concepts for "the viewport is not showing the film" is how the next
    // person gets this wrong.
    //
    // One consequence worth naming: because the editor pose is not `camera/*`, it does not care
    // about `camera/mode`. A drag in orbit mode used to write parameters the main camera does not
    // read and look exactly like a dead input; the editor viewpoint moves.
    void setViewportView(ViewportView view);
    [[nodiscard]] const ViewportView& viewportView() const { return viewportView_; }
    // ADR-2892: the frame on screen is the editor's own viewpoint (Inspect's free camera), as of the last update. That
    // view is for looking at the world, so it does not take the film's output fades (see `Engine::liftFilmFades`).
    [[nodiscard]] bool viewingFromEditor() const {
        return viewportOwnsFrame_ && viewportView_.mode == ViewportCamera::Editor;
    }
    // Where the editor's own viewpoint is. Read by the editor to move it, and by nothing else.
    //
    // Seeded from the film the first frame `Editor` is in effect and never before, so switching to
    // the editor viewpoint puts you exactly where you were looking rather than teleporting you --
    // and so a composition that has never had an editor viewpoint has no pose to disagree about.
    [[nodiscard]] const CameraPose& editorCamera() const { return editorCamera_; }
    [[nodiscard]] bool editorCameraSeeded() const { return editorCameraSeeded_; }
    void setEditorCamera(const CameraPose& pose) {
        editorCamera_ = pose;
        editorCameraSeeded_ = true;
    }
    // Whether the timeline drives any of a camera's own channels -- which is the whole of the
    // difference between a "static" camera and an "animated" one. There is no mode for it because
    // there is no state for it: a camera is animated exactly when somebody keyed it.
    [[nodiscard]] bool cameraIsAnimated(CameraId id, const params::Timeline& timeline) const;
    // Drops the event observation the director accumulated. Called on a seek: a scenario's run is
    // live state, so the seeked second must not inherit an event span observed before the jump.
    void clearCameraEventState() { cameraEvents_.clear(); }
    // The event spans the director can currently see. Exposed for tests and an overlay.
    [[nodiscard]] std::span<const CameraEventSpan> cameraEventSpans() const { return cameraEvents_; }

    // ---- cuts (ADR-912) --------------------------------------------------------------------------
    //
    // A cut is a frame whose picture does not continue the previous one. The renderer cannot tell a
    // cut from a very fast move -- both are a large change of view-projection between two frames --
    // and it used to treat every cut as motion: only a seek reset its history, so each new shot
    // opened on one frame of full-strength motion blur along a "movement" from the old camera to the
    // new one. So the composition says so: `Scene::camera.cutSerial` changes on every cut, and the
    // renderer drops its motion history when it does.
    //
    // Found here: the active camera changed without a blend (an authored shot, a directed one, an
    // event that claims the frame with no blend). `markCameraCut` is for the host, which finds the
    // cuts this object cannot see -- a keyed jump in the timeline driving the active camera, which
    // is how a baked sequence cuts the main camera. Call it after `update` for the frame it belongs
    // to; it publishes at once.
    void markCameraCut();
    [[nodiscard]] std::uint32_t cameraCutSerial() const { return cameraCutSerial_; }

    // ---- the ground (§3, ADR-090) --------------------------------------------------------------
    //
    // The scene's spatial queries: height, normal, slope, walkability, water, occupancy and the
    // nearest valid point, over this composition's terrain node, its ecology and its heroes. This is
    // the accessor everything that needs to know about the ground should use -- navigation, water
    // placement, the editor's placement preview, a scatter pass -- rather than reaching for the
    // terrain node's `worldMap` and re-deriving the parts.
    //
    // Returned by value and cheap (pointers, a span and a few floats), but it borrows from this
    // composition: it is valid until the terrain node, the ecology or the hero list changes. Take it
    // where you use it rather than holding one across a rebuild.
    //
    // `obstacles` is left null: §5's per-object set belongs to navigation, and a query with no
    // obstacle field says so through `hasObstacles()` rather than pretending the world is empty.
    [[nodiscard]] world::TerrainQuery terrainQuery() const;

    // ---- environmental contact queries (ADR-551, Phase B §17) -----------------------------------
    // What a procedural layer asks about the world, behind an abstraction that hides where the
    // answer came from. Defaults to this composition's own terrain; a caller may install another
    // source -- a collision system, a baked field, a test's plane -- without the layers knowing.
    [[nodiscard]] const IGroundQuery& groundQuery() const;
    void setGroundQuery(const IGroundQuery* query) { groundQuery_ = query; }

    // ---- entities (ADR-088) ------------------------------------------------------------------
    //
    // The `entities` array of a scene file: what in this scene moves on its own and how it answers
    // the music. A peer of `heroes` for the same reason heroes are a peer of the composition data
    // -- the nodes are already placed, and this says what drives them.
    //
    // Setting entities does not mark the composition dirty: an entity moves a node by writing its
    // transform parameters, and nothing it can do requires geometry to be rebuilt.
    [[nodiscard]] const std::vector<entity::EntityDesc>& entities() const { return entityDescs_; }
    // Phase D §26: how far each named world event carries. Takes effect at the next rebuild.
    void setEventProfiles(std::vector<entity::EntityWorld::EventProfile> profiles) {
        eventProfiles_ = std::move(profiles);
        entityWorld_.setEventProfiles(eventProfiles_);
    }
    [[nodiscard]] const std::vector<entity::EntityWorld::EventProfile>& eventProfiles() const {
        return eventProfiles_;
    }
    [[nodiscard]] const entity::EntityWorld& entityWorld() const { return entityWorld_; }
    [[nodiscard]] entity::EntityWorld& entityWorld() { return entityWorld_; }
    // Phase C §4/§67: how many motion databases the scene holds. One per (skeleton, feature config),
    // however many bodies match on it; a crowd that built one each would say so here.
    [[nodiscard]] std::size_t motionDatabaseCount() const { return matchAssets_.size(); }
    // Rejects the whole set and names the offender rather than dropping one, for the same reason
    // setHeroes does: an entity silently missing is a scene that does nothing with no explanation.
    Result<void> setEntities(std::vector<entity::EntityDesc> entities);

    // ---- the director (ADR-209) ---------------------------------------------------------------
    //
    // The `staging` object of a scene file: the actors a shot moves as one thing, and the scenarios
    // that decide what they do. A peer of `entities` for the same reason entities are a peer of
    // heroes -- the entities already exist and already know how to act; this says who decides.
    //
    // It is ticked from `updateBehaviour`, immediately before the entity pass, so an override the
    // director issues this frame is executed this frame.
    [[nodiscard]] const stage::StagingDesc& staging() const { return stagingDesc_; }
    [[nodiscard]] const stage::Staging& director() const { return staging_; }
    [[nodiscard]] stage::Staging& director() { return staging_; }
    Result<void> setStaging(stage::StagingDesc staging);

    // ---- trigger volumes and music influence fields (ADR-097) --------------------------------
    //
    // The `fields` array of a scene file, a sibling of `entities` for the same reason: the volumes
    // are places in the world, and what they do is scale the reactions the entities already have.
    [[nodiscard]] const std::vector<entity::FieldDesc>& fields() const { return fieldDescs_; }
    Result<void> setFields(std::vector<entity::FieldDesc> fields);
    // The profile library this scene named, or an empty one. Held so a save can write the name
    // back and an editor can list what an entity may choose from.
    [[nodiscard]] const std::string& entityProfileLibraryPath() const { return profileLibraryPath_; }
    void setEntityProfileLibraryPath(std::string path) { profileLibraryPath_ = std::move(path); }
    // Rebuilds the entity layer's view of this composition -- which node each entity drives, what
    // its material parts are called, where the ground is -- and reinstalls its reaction routes on
    // the modulator. Called from attach() and after a rebuild; safe to call again.
    void installEntities();
    // Everything the entity layer could not resolve. Empty when all of it resolved.
    [[nodiscard]] const std::vector<std::string>& entityProblems() const { return entityWorld_.problems(); }
    // ADR-2020: every gltf node's `waterMaterials` name that matched no material of its asset, one message each, for
    // Engine::projectWarnings. Empty when every name matched.
    [[nodiscard]] std::vector<std::string> waterMaterialProblems() const;

    // ---- procedural graph (ADR-028) ----
    // A composition is either graph-driven or flat: installing a graph replaces every node this
    // composition previously installed from a graph (hand-added nodes are left alone). The graph
    // is evaluated on load and whenever `markGraphDirty()` is called; its emitted objects become
    // ordinary nodes with ordinary parameters, and its routes are added to the modulator.
    Result<void> setGraph(graph::Graph graph, params::Modulator* modulator = nullptr);
    [[nodiscard]] const graph::Graph* graph() const { return graph_ ? &*graph_ : nullptr; }
    [[nodiscard]] graph::Graph* graph() { return graph_ ? &*graph_ : nullptr; }
    void markGraphDirty() { graphDirty_ = true; }

    // ---- interactive regeneration (docs/application-performance.md) ---------------------------
    //
    // Procedural regeneration is legitimate work -- change the knob, the geometry changes -- but it
    // is done inside the frame, so while a slider is being dragged the editor's frame rate becomes
    // the regeneration rate. Measured on tests/fixtures/landscape/glowmere-stylized.json: dragging
    // `procedural/elder-stem/hierarchy/depth` to 4 put every following frame at 145-216 ms, i.e.
    // 5-7 fps, for as long as the drag continued.
    //
    // With a budget set, an object whose last regeneration cost more than `budgetMs` waits for its
    // inputs to stop moving before regenerating again, rather than chasing every frame of a drag.
    // It still regenerates periodically during a long continuous drag, at a rate that scales with
    // what it costs, so the picture keeps up without the editor stopping.
    //
    // Zero -- the default -- means regenerate whenever the inputs change, which is the behaviour
    // offline rendering requires and gets: the deferral reads a wall clock, and a wall clock has no
    // business deciding what a deterministic render contains. Only the live editor sets it.
    void setInteractiveRebuildBudget(double budgetMs) { interactiveRebuildBudgetMs_ = budgetMs; }
    [[nodiscard]] double interactiveRebuildBudget() const { return interactiveRebuildBudgetMs_; }
    // Objects currently holding a regeneration back, for the editor to show. Never a silent state:
    // geometry that is deliberately a few frames behind the slider has to say so.
    [[nodiscard]] std::size_t proceduralsAwaitingRebuild() const;
    // How many times this composition has re-flattened -- the all-or-nothing rebuild that
    // `dirty_` gates. Counted so an interaction can be judged by what it *caused* rather than by
    // how long the machine happened to take: "one flatten per click" and "one per frame of the
    // drag" are different defects and a millisecond figure on a contended machine tells them apart
    // badly.
    [[nodiscard]] std::uint64_t flattenCount() const { return flattens_; }
    // Restores the pre-fix behaviour: generate inside the parameter pass *as well as* in
    // rebuildProcedurals(). It exists for the same reason AVGEN_SCATTER_WORKERS does -- so the
    // comparison that justified removing it stays runnable rather than becoming a claim about two
    // binaries that no longer both exist -- and so `--ui-ab` can interleave the two arms inside one
    // process, which is the only kind of frame-time comparison this project accepts. Never set by
    // anything but that A/B: offline and ordinary live editing take the fixed path.
    void setLegacyProceduralGeneration(bool on) { legacyProceduralGeneration_ = on; }
    [[nodiscard]] bool legacyProceduralGeneration() const { return legacyProceduralGeneration_; }

    // Per-object regeneration cost and deferral state, indexed into the flattened procedural list.
    // Cleared by rebuild(), which is also what rebuilds that list, so the indices cannot go stale.
    // The policy that reads it is a pure free function in scene/rebuild_deferral.hpp, shared now
    // with the renderer's environment rebuild; this name is kept because a great deal of code and
    // several tests already say it.
    using ProceduralRebuildState = RebuildDeferral;
    void clearGraph();
    [[nodiscard]] const std::vector<std::string>& graphWarnings() const { return graphWarnings_; }
    // Re-evaluates the graph when dirty and installs the result (called by update()).
    Result<void> evaluateGraph(double time);

    // ---- simulated grid fields (scene-level, ADR-032) ----
    // A grid is referenced by name from a `FieldKind::Grid` field; only its settings are
    // serialised (`"grids"` in the scene file), never its cell values.
    Result<void> addGrid(spatial::GridField grid);
    // ADR-1118: bakes the square of half side `radius` about `centreGen` (the generator's own XZ) of the
    // generator node `nodeName` into a new Points node "<nodeName>-baked" (or "-baked-2" ...) with the
    // same source, material, transform and effectors, and hides the generator node so the region is not
    // drawn twice. At most kMaxBakedPoints; returns the new node's name. The escape hatch for hand edits
    // and for CPU consumers of records (the path tracer, navigation, ecology lights).
    Result<std::string> bakeGeneratorToPoints(const std::string& nodeName, glm::vec2 centreGen, float radius);
    [[nodiscard]] const std::vector<spatial::GridField>& grids() const { return grids_; }

    // ---- the Astral Forge (ADR-1221): the second Environment, scene-level (`"astral"`) ----
    // Replaces any previous block; its parameters (`astral/...`) are registered when attached.
    void setAstral(AstralForge astral);
    [[nodiscard]] const AstralForge& astral() const { return astral_; }
    // ADR-1289: the authored cloud block (static: copied to the scene as is).
    void setClouds(Clouds clouds); // ADR-1289; ADR-2100 registers its knobs when attached
    // ---- the Strange Attractor (ADR-1850): a scene-level Environment (`"attractorWorld"`) ----
    // Generates the world at once; its parameters (`attractorWorld/...`) are registered when attached, and a change
    // of a structural one regenerates the world on the next frame.
    void setAttractorWorld(AttractorWorldBlock block);
    void setMeshWire(MeshWire wire); // ADR-1862
    void setCorruption(Corruption corruption); // ADR-1873
    void setLunarWorld(LunarWorldBlock block); // ADR-1882
    [[nodiscard]] const LunarWorldBlock& lunarWorld() const { return lunar_; }
    // ADR-1879/1880: a portal to another world (loaded from `world`, a scene file beside this one).
    struct PortalBlock {
        std::string world;                       // the destination scene file
        glm::vec3 exit{0.0f};                    // where the entry point (the corruption's focus) lands in it; over a
                                                 // generated ground (lunarWorld) y is the height above that ground
        float exitYaw = 0.0f;                    // degrees about +y from this world's frame to the destination's
        std::vector<glm::vec4> flight;           // the destination's flight after the crossing: x, height, z, t
                                                 // (height above the destination's ground: lunar or canyon terrain)
        glm::vec3 exitAxis{0.0f};                // Gate C 2: the direction the camera leaves the exit (0 = use exitYaw);
        glm::vec3 entryUp{0.0f, 1.0f, 0.0f};     // with it, the entry's up (the corruption's axis is its forward)
        glm::vec3 exitUp{0.0f, 1.0f, 0.0f};      // and the exit's up
        std::vector<std::array<float, 5>> aims;  // Art Pass 2: [x, y, z, from, to] -- the view turns toward a point
        // ADR-1909: the gaze along the flight: it looks at where the path will be `lookAhead` seconds on (1.2 s led the
        // curves by up to 60 degrees), `lookDown` of that distance below it, and a climb looked up at by `climbLook`
        float lookAhead = 1.2f;
        float lookDown = 0.1f;
        float climbLook = 0.25f;
                                                 // in the destination (eased in and out over 1.2 s), then back
        glm::vec3 join{0.0f};                    // Gate C: [from, at, rate] -- at `at` seconds the camera joins the
                                                 // destination's own flythrough at its second `from`, run at `rate`
                                                 // (C1); rate 0 = no join
        // ADR-1895: a later leg's own site in this world (the corruption's focus and axis while the leg is active);
        // unset, the leg uses the scene's corruption as authored
        bool hasEntry = false;
        glm::vec3 entry{0.0f};
        glm::vec3 entryAxis{0.0f, 0.0f, -1.0f};
    };
    // A camera pose as a pure function of time (what a portal's source hands its destination).
    struct PortalPose {
        glm::vec3 eye{0.0f}, target{0.0f, 0.0f, -1.0f}, up{0.0f, 1.0f, 0.0f};
    };
    [[nodiscard]] Result<void> setPortal(PortalBlock block, std::unique_ptr<Composition> world);
    // Art Pass 2 (ADR-1885): a portal back to the journey's root ("world": "@root"): the camera returns to the world it
    // started in (the canyon), which is not loaded again. Linked when the compositions are attached.
    void setPortalToRoot(PortalBlock block);
    // ADR-1895: a further leg of the journey from this world (the root): the camera crosses it after it has come back
    // from the previous leg's world. Legs are visited in order; one is active at a time.
    [[nodiscard]] Result<void> addPortalLeg(PortalBlock block, std::unique_ptr<Composition> world);
    [[nodiscard]] int portalLegCount() const { return static_cast<int>(legs_.size()); }
    [[nodiscard]] int activePortalLeg() const { return activeLeg_; }
    [[nodiscard]] Composition* portalWorld() { return portalTarget_ != nullptr ? portalTarget_ : portalWorld_.get(); }
    // The journey's crossings in order (this composition's own, then its destination's, ...), seconds; 1e28 = never.
    [[nodiscard]] std::vector<double> journeyCrossings() const;
    // ADR-1886: looks -- parameter snapshots applied from a crossing of the journey on (a world's time of day).
    struct Look {
        std::string name;
        int fromCrossing = 0;
        std::vector<std::pair<std::string, std::vector<float>>> values; // parameter path (under this prefix) -> components
        // ADR-2151: how each entry of `values` was written (same index), so `toJson` writes `true` back as `true` and a
        // one-component list as a list. Shorter than `values` (a look built in code): one component is a number, more
        // is a list.
        enum class Form : std::uint8_t { Number, Bool, List };
        std::vector<Form> forms;
    };
    void setLooks(std::vector<Look> looks) { looks_ = std::move(looks); appliedLook_ = -2; }
    [[nodiscard]] double portalCrossingSeconds() const { return portalCrossing_; }
    // A camera that replaces whatever this composition's own camera logic placed, from the next update on (a portal's
    // destination is driven by its source). Empty restores the composition's own camera.
    void setCameraOverride(std::optional<Camera> camera) { cameraOverride_ = std::move(camera); }
    // Gate C: the same, as a pure function of time, so this composition can find where the camera crosses a portal of
    // its own (nested portals). Set by the source each frame before it updates this one.
    void setCameraPath(std::function<std::optional<PortalPose>(double)> path) { cameraPath_ = std::move(path); }
    // This composition's camera at `seconds` (its source's path, or its own flythrough), if it has a pure one.
    [[nodiscard]] std::optional<PortalPose> ownCameraAt(double seconds) const;
    // Its own flythrough at `seconds` (attractorWorld, flight mode), whatever drives it now (a portal's join).
    [[nodiscard]] std::optional<PortalPose> flythroughAt(double seconds) const;
    // The camera this composition hands its portal's destination at `seconds` (carried through the portal until the
    // crossing, then the destination's own flight).
    [[nodiscard]] std::optional<PortalPose> portalCameraAt(double seconds) const;
    [[nodiscard]] const Corruption& corruption() const { return corruption_; }
    [[nodiscard]] const MeshWire& meshWire() const { return meshWire_; }
    // ADR-1851: true while a regeneration is running on a worker (the editor can say so).
    [[nodiscard]] bool attractorWorldGenerating() const { return attractorPending_.valid(); }
    [[nodiscard]] const AttractorWorldBlock& attractorWorld() const { return attractorWorld_; }
    [[nodiscard]] const Clouds& clouds() const { return clouds_; }
    // The song the conductor is reading (null in live mode or before the first frame with a track).
    [[nodiscard]] std::shared_ptr<const AstralSong> astralSong() const { return astralSong_; }
    // ADR-1361: the song as the performer's Response controls hear it -- what song mode conducts (`astralSong()` itself
    // at the neutral controls).
    [[nodiscard]] std::shared_ptr<const AstralSong> astralHeardSong() const { return astralHeardSong_; }
    [[nodiscard]] std::vector<spatial::GridField>& grids() { return grids_; }

    // ---- the ecosystem (ADR-1200): the first Environment, scene-level (`"ecosystem"`) ----
    // Templates must already be loaded (Ecosystem::loadTemplates). Replaces any previous block; its
    // parameters (`ecosystem/<layer>/...`) are registered when attached.
    Result<void> setEcosystem(Ecosystem ecosystem);
    [[nodiscard]] const Ecosystem& ecosystem() const { return ecosystem_; }

    // ---- material programs (scene-level, ADR-030) ----
    Result<void> addMaterialProgram(MaterialProgram program); // registers parameters when attached
    // The one the scene makes for a terrain's ground.
    [[nodiscard]] static std::string groundProgramName(const std::string& terrain);
    // Why a tint on this node would not show, or nothing: a terrain whose ground takes its colour from a material
    // program ignores the base colour a node tint multiplies.
    [[nodiscard]] std::optional<std::string> tintWithoutEffect(const std::string& node) const;
    void removeGroundProgram(const std::string& terrain);
    void ensureBuilt(); // rebuild() when dirty
    // Takes the scene file `to` where it stands when it differs from `from`, the scene as it is, in nothing but what a
    // running scene can change (ADR-3242). False, and nothing changed: it has to be read again.
    [[nodiscard]] bool takeInPlace(const nlohmann::json& from, const nlohmann::json& to);
    [[nodiscard]] const std::vector<MaterialProgram>& materialPrograms() const { return materialPrograms_; }
    void setCameraSpline(std::string name) { cameraSplineSetting_ = std::move(name); }
    // ---- viewport (ADR-046) ----
    // The window this composition will be drawn into, set by whoever renders it, once per frame
    // before update(). Terrain LOD is a screen-space decision -- how large a chunk's quads are in
    // pixels -- so it needs the viewport as well as the lens, and the chunk frustum cull needs its
    // aspect. The default is the 900-pixel reference height `lodDistance` is authored against and
    // an aspect below the conservative cull floor, so a caller that never sets it picks exactly the
    // levels it always did.
    void setViewport(std::uint32_t width, std::uint32_t height);
    [[nodiscard]] std::uint32_t viewportWidth() const { return viewportWidth_; }
    [[nodiscard]] std::uint32_t viewportHeight() const { return viewportHeight_; }
    [[nodiscard]] std::size_t nodeCount() const { return nodes_.size(); }

    // ---- parameters ----
    // Registers camera/environment/scene parameters and every node's parameters under `prefix`
    // (empty for the root; "nodes/<name>/" for nested children) and adds default routes (root only).
    void attach(params::ParameterSet& params, params::Modulator& modulator, const std::string& prefix = "");
    void detach();   // forgets parameter pointers (before the parameter set is cleared)
    [[nodiscard]] bool attached() const { return params_ != nullptr; }

    // ---- framing ----
    [[nodiscard]] glm::vec3 boundsCenter() const { return center_; }
    [[nodiscard]] float boundsRadius() const { return radius_; }

    // ---- files ----
    [[nodiscard]] nlohmann::json toJson() const;
    // ADR-3278: the names toJson writes for files whose own names were read in another folder. Gone with the composition.
    [[nodiscard]] const SceneFileNames& fileNames() const { return fileNames_; }
    void setFileNames(SceneFileNames names) { fileNames_ = std::move(names); }
    // ADR-3276: while this lives, a parameter that a scenario or a look has written as the piece plays holds its authored
    // value. `toJson` puts one around itself; anything else that writes base values to a document needs one. The
    // parameters must not be registered again while it lives.
    class AuthoredValues {
    public:
        explicit AuthoredValues(const Composition& composition);
        ~AuthoredValues();
        AuthoredValues(const AuthoredValues&) = delete;
        AuthoredValues& operator=(const AuthoredValues&) = delete;

    private:
        std::vector<std::pair<params::IParameter*, std::vector<float>>> run_; // what the run had left in each
    };
    // What the host's cues and scene states have written over, which `toJson` leaves out in the same way. Must outlive
    // this composition; null for none.
    void setRunWrites(const params::RunWrites* writes) { runWrites_ = writes; }
    // One node as `toJson` writes it, without the cost of the others; null when there is no such node.
    [[nodiscard]] nlohmann::json nodeToJson(const std::string& name) const;
    static Result<std::unique_ptr<Composition>> fromJson(const nlohmann::json& j, assets::AssetRegistry& registry,
                                                         int depth = 0);
    [[nodiscard]] Result<void> saveFile(const std::filesystem::path& path) const;
    static Result<std::unique_ptr<Composition>> loadFile(const std::filesystem::path& path, assets::AssetRegistry& registry,
                                                         int depth = 0);
    // The same load with a project's node edits (ADR-330) spliced into the document first. The
    // edits reach the root scene only: a nested scene file is another document with its own
    // authorship, and a project that could reach into one would be editing a file it never opened.
    static Result<std::unique_ptr<Composition>> loadFile(const std::filesystem::path& path,
                                                         assets::AssetRegistry& registry,
                                                         const nlohmann::json& nodeEdits, int depth = 0);
    static constexpr int kMaxNestingDepth = 4;
    static constexpr const char* kFormatName = "avgen-scene";
    static constexpr int kFormatVersion = 1;

    // Environment map path (relative or absolute as given); empty = none.
    void setEnvironmentMap(const std::filesystem::path& path);
    [[nodiscard]] const std::filesystem::path& environmentMap() const { return environmentPath_; }
    // ADR-059: the file's `post` block, verbatim. The composition does not interpret it -- post is
    // the Engine's, and these become parameter base values when the scene loads -- but it holds it
    // so a round trip writes back exactly what was read.
    [[nodiscard]] const nlohmann::json& postJson() const { return postJson_; }
    // Light rig (ADR-033): `"lightRig"` in the scene file's environment block, resolved through the
    // asset registry and expanded into `Scene::lights` around the composition's bounds every frame,
    // so `followCamera` rig lights track the camera. An empty path clears the rig and restores the
    // default key light. A rig that fails to load is a warning, not an error.
    Result<void> setLightRig(const std::filesystem::path& path);
    // Installs a rig built in memory. Named apart from setLightRig so `setLightRig({})` keeps
    // meaning "clear the rig" rather than becoming ambiguous. A generated world's art direction describes a rig -- a key
    // that rakes over an ambient that stays out of its way -- and writing that to a temporary file
    // so the path overload could read it back would be a file nobody asked for. `sourcePath` is
    // what the scene will remember it as, and may be empty for a rig that has no file.
    Result<void> installLightRig(LightRig rig, const std::filesystem::path& sourcePath = {});
    [[nodiscard]] const std::filesystem::path& lightRigPath() const { return lightRigPath_; }
    // Changes only how the rig's path is WRITTEN, not which rig is loaded. `setLightRig`
    // reloads the file and re-registers the rig's parameters, so using it to move a path --
    // which is what saving into another folder needs -- would tear down and rebuild every
    // `lightrig/...` parameter and lose whatever the author had tuned them to. This exists
    // because the light rig was the one asset in the environment block that `saveComposition`
    // did not rebase: a scene saved to another folder kept a path relative to the folder it
    // came from, and the rig was missing the next time it opened.
    void rebaseLightRigPath(const std::filesystem::path& path) {
        lightRigPath_ = path; // and nothing is built again: only the writer reads it
    }
    [[nodiscard]] const LightRig* lightRig() const { return lightRig_ ? &*lightRig_ : nullptr; }
    [[nodiscard]] const std::filesystem::path& sourcePath() const { return sourcePath_; }

    static void addDefaultRoutes(params::Modulator& modulator);

private:
    [[nodiscard]] nlohmann::json toJson(const std::string* onlyNode) const; // null: every node
    void rebuild();          // flattens nodes into scene_ (meshes/textures/entities/particles)
    void applyParameters();
    void applyDayNight();
    void resolveEnvironmentMap();  // ADR-346; runs alone, without a rebuild
    // Nudges the camera's aim onto the hero the active directed shot was cut for (ADR-158).
    // After `syncHeroesToNodes`, not inside `applyParameters`, so it reads where the hero is
    // *this* frame rather than where it was last one.
    void applyDirectedAim();
    // Aims the camera so the composition's focal point lands at its requested screen position.
    void applyFraming();
    // Per frame, after the camera is known: picks each terrain chunk's LOD mesh and culls the ones
    // outside the frustum or beyond the view distance. Changes no geometry, only which mesh each
    // chunk entity points at, which is why a camera can fly across a world for free.
    void updateTerrainLod();
    void updateWaterSurfaces(); // ADR-099: the water parameters into Scene::waters, once a frame
    void updateFloaters(double time); // ADR-099 §13: drifting instances, once a frame
    std::vector<Floater> floaterScratch_; // reused by updateFloaters so a drifting layer allocates once
    void updateEcologyLights();
    void registerAuthoredLightParameters(params::ParameterSet& params);
    void unregisterAuthoredLightParameters();
    // ADR-370: the world bounds of a node's whole subtree, from the baked meshes. Shared by the
    // wind body and the canopy emitter so the two cannot disagree about where the tree is.
    [[nodiscard]] bool subtreeWorldBounds(std::size_t node, glm::vec3& lo, glm::vec3& hi,
                                          std::vector<std::size_t>* members) const;
    // ADR-370: point a particle node's emitter box at the measured canopy of another node.
    void applyCanopyEmitters();
    // ADR-360: stamp each declared wind body's measured origin/extent onto every mesh it holds.
    void applyWindBodies();
    // ...and the entity spans it stamped, so the per-frame parameter pass can move `strength` and
    // the three influences without re-measuring anything. The bounds are geometry and only change
    // when the scene is rebuilt; the amounts are artist controls and change every frame they are
    // dragged. Keeping them apart is what keeps a live slider off the bounds path -- the mistake
    // ADR-355 cost 350 ms a frame for.
    struct WindBodySpan {
        std::size_t node = 0;
        std::vector<std::pair<std::size_t, std::size_t>> entities; // [first, count)
    };
    std::vector<WindBodySpan> windBodies_;
    void refreshWindBodyAmounts();
    // The swaying models (`CompositionNode::motion`): stamped at bake like a wind body, amounts refreshed per frame.
    std::vector<WindBodySpan> swayBodies_;
    void applySwayBodies();
    void refreshSwayAmounts();
    // The hero trees (`CompositionNode::limbs`): each node's rig, the TreeRig built over its skeleton at bake, and the
    // last palette posed (reused as the next frame's previous palette when the times line up).
    struct LimbTree {
        std::size_t node = 0;
        std::size_t rig = 0;
        TreeRig treeRig;
        TreeAnimator animator;
        glm::vec3 root{0.0f};             // the tree's root in world space, where the field is sampled
        glm::quat worldToModel{1.0f, 0.0f, 0.0f, 0.0f};
        double lastTime = -1.0e30;
        std::vector<glm::mat4> lastPalette;
    };
    std::vector<LimbTree> limbTrees_;
    void applyLimbTrees();
    void driveLimbTrees(const FrameTime& time);
    void poseLimbTree(LimbTree& tree, double t, float strength, float maxBendRadians, std::vector<glm::mat4>& palette);
public:
    // The hero trees this composition drives, for tests and tools: the rig index and the joint count of each.
    [[nodiscard]] std::size_t limbTreeCount() const { return limbTrees_.size(); }
private:
public:
    bool setNodeWindBody(const std::string& name, bool present);

    // ADR-421: the deformer stack of a procedural node, replaced wholesale.
    //
    // The stack's SHAPE -- how many slots, what kind each is, which space it acts in -- is
    // structural: `registerProceduralParameters` writes one set of `deform/<n>/*` paths per slot and
    // labels them by kind, and `applyProceduralParameters` takes `kind` and `space` from the rest
    // copy on every frame. So changing any of those means unregister, mutate, re-register, exactly
    // as `setNodeWindBody` above does for a wind body, and for the same reason: the parameters ARE
    // the stack's interface and they have to be rebuilt to describe it.
    //
    // It does NOT rebuild geometry, and that is a property worth stating because it is what makes
    // an editor for this affordable. `ProceduralGeometry::structuralHash` does not include the
    // deformers -- deliberately, since a deformer is a vertex-stage transform of geometry that has
    // already been generated -- so adding a Twist to one of Glowmere Valley 2's forty-two
    // procedurals costs a re-registration and a flatten, not a regeneration.
    //
    // Both `procedural` and `proceduralRest` are written: the first is what `toJson` saves, the
    // second is what registration and the per-frame apply read. Writing one and not the other is
    // the reader-without-a-writer this repository keeps finding.
    Result<void> setNodeDeformers(const std::string& name, std::vector<Deformer> stack);
private:
    void registerNodeParameters(CompositionNode& node);
    void unregisterNodeParameters(CompositionNode& node);
    void unregisterParameters(); // removes every parameter this composition registered, then detach()
    std::string uniqueName(const std::string& base) const;
    [[nodiscard]] std::string nestedPrefix(const CompositionNode& node) const;
    void rebuildProcedurals();  // (re)generates every procedural object against the flattened scene
    std::vector<ProceduralRebuildState> proceduralRebuild_;
    std::chrono::steady_clock::time_point lastRebuildPollTime_{};
    void rebuildSdfs();
    [[nodiscard]] Transform nodeTransform(const CompositionNode& node) const; // params or authored values (local), or where a hand has it
    [[nodiscard]] Transform nodeUncarriedTransform(const CompositionNode& node) const;
    [[nodiscard]] Transform nodeFloatedTransform(const CompositionNode& node, const glm::vec3& bob) const;
    // ADR-703: `nodeWorldTransform` with the play's transform automation re-applied at `seconds`.
    [[nodiscard]] Transform automatedWorldTransform(const CompositionNode& node,
                                                    const world::HistoryAutomation& automation,
                                                    double seconds) const;
    // The same, from the parameter **bases**: where the file puts the node rather than where this
    // instant's modulation has it. What an entity's anchor must be -- see the note on the
    // definition, and ADR-264.
    [[nodiscard]] Transform nodeBaseTransform(const CompositionNode& node) const;
    [[nodiscard]] Transform nodeWorldBaseTransform(const CompositionNode& node) const;
    // True when making `parent` the parent of `node` would close a cycle (node and parent by name).
    [[nodiscard]] bool wouldCycle(const std::string& node, const std::string& parent) const;
    // Whether a node is drawn: its own `visible`, and every ancestor's. Inherited, because a group
    // is a thing an artist hides -- hiding "the village" and watching the houses stay up is not a
    // subtlety, it is the feature not working. Non-static for that reason; it has to walk parents.
    [[nodiscard]] bool nodeVisible(const CompositionNode& node) const;
    // ADR-903: this frame's `emissiveBoost` for the node -- its parameter's final, times the
    // day/night cycle's factor when the scene names it a star or a glow node (ADR-343). Every
    // drawable the node owns takes it after its material program. Deliberately the node's own and
    // not inherited, like `roughnessScale` and `opacity`: a group has nothing of its own to boost.
    [[nodiscard]] float nodeEmissiveBoost(const CompositionNode& node) const;
    [[nodiscard]] float fitDistance() const;
    // Loads a nested scene file for a Scene node (cycle and depth checks against this chain).
    [[nodiscard]] Result<std::unique_ptr<Composition>> loadChild(const std::filesystem::path& asset) const;
    static Result<std::unique_ptr<Composition>> fromJsonImpl(const nlohmann::json& j,
                                                             assets::AssetRegistry& registry, int depth,
                                                             std::vector<std::filesystem::path> ancestors,
                                                             std::filesystem::path sourcePath);
    // `nodeEdits` is null for every nested load and for every plain `loadFile`; see the public
    // overload above for why it stops at the root.
    static Result<std::unique_ptr<Composition>> loadNested(const std::filesystem::path& path,
                                                           assets::AssetRegistry& registry, int depth,
                                                           std::vector<std::filesystem::path> ancestors,
                                                           const nlohmann::json& nodeEdits = nlohmann::json());

    assets::AssetRegistry& registry_;
    std::string name_;
    std::filesystem::path sourcePath_;
    std::vector<std::filesystem::path> ancestors_; // enclosing scene files, outermost first
    int depth_ = 0;
    std::filesystem::path environmentPath_;
    std::filesystem::path lightRigPath_;
    std::optional<LightRig> lightRig_;   // the authored rig (parameter defaults)
    LightRigParameters lightRigParams_;
    std::size_t rigLightCount_ = 0;      // lights the rig appended to scene_.lights last frame
    std::size_t ecologyLightCount_ = 0;  // ecology lights appended to scene_.lights last frame
    bool ecologyLightsEnabled_ = true;
    float ecologyLightGain_ = 0.0f;      // 0 disables; scenes opt in (ADR-053)
    float ecologyLightRange_ = 120.0f;   // metres from the camera a glowing patch still lights
    float ecologyGlowCell_ = 9.0f;       // metres per aggregation cell
    // ADR-945: the radius of the pool each patch lights on the ground, and the faintest layer glow
    // (`scene::layerGlowStrength`) that casts one. The file's values; the parameters below are live.
    float ecologyPoolReach_ = 6.0f;
    float ecologyPoolFaintest_ = 0.1f;
    // Authored camera/environment settings (used when unattached and as parameter defaults).
    std::optional<float> cameraDistanceSetting_; // empty = fitted to the bounds
    std::optional<float> cameraHeightSetting_;
    float cameraOrbitSpeedSetting_ = 0.12f;
    float cameraFovSetting_ = 50.0f;
    float cameraNearSetting_ = 0.0f; // ADR-1058: the near plane (m); 0 = automatic
    float cameraFarSetting_ = 0.0f;  // ADR-1280: the far plane (m); 0 = automatic (50 x the world's radius)
    float envIntensitySetting_ = 1.0f;
    // HDRI sky (ADR-049): the scene-file values behind env/rotation and the background controls.
    // `envRotationSetting_` in particular used to have nowhere to come from -- the parameter
    // existed but always started at 0, so a scene file could not aim its sky at all.
    float envRotationSetting_ = 0.0f;      // radians about +Y
    float skyIntensitySetting_ = 1.0f;     // the visible sky only
    float skyBloomSetting_ = 0.0f;         // how much of the sky the bloom mask sees
    glm::vec3 skyTintSetting_{1.0f};       // ADR-2103: the visible sky's tint
    bool showSkyboxSetting_ = true;        // draw the environment behind the world at all
    bool proceduralSkyBackgroundSetting_ = false; // ADR-345; analytic sky behind an HDRI
    // ADR-346: an environment-map change resolves on its own rather than re-flattening the world.
    bool environmentDirty_ = false;
    struct EnvironmentTexture {
        std::string path;
        TextureId texture = kInvalidTexture;
        glm::vec3 dominant{0.0f, 1.0f, 0.0f};
    };
    // Cleared by `rebuild()`, which clears the scene and with it every id in here. Without the
    // cache, `addTexture` would append on every swap and a long-running cycle would leak one
    // texture per crossing.
    std::vector<EnvironmentTexture> environmentTextureCache_;
    bool lightFromEnvironmentSetting_ = false;
    bool fallbackAmbientSetting_ = true; // ADR-1882
    bool stylizedSetting_ = false;
    params::Parameter<bool>* stylized_ = nullptr;
    // The environment map's brightest direction, in world space at rotation 0, found once when the
    // map is loaded: an 8K scan is 33 M texels and has no business being swept every frame.
    std::optional<glm::vec3> envDominantDirection_;
    // Procedural sky (ADR-036): the scene-file values behind the env/sky/* parameters.
    scene::SkySettings skySetting_;
    // ADR-343: the day/night cycle. Inert unless the scene enables it; when it is on it
    // becomes the authority for the fields it owns and writes them after every other
    // parameter, so "one environment changing state" is true by ordering rather than by care.
    scene::DayNightSettings dayNight_;
    scene::DayNightState dayNightState_;  // this frame's resolved environment
    // ADR-350. Every one of these was a struct field the application read and never kept: no
    // parameter, no UI, no modulation, no keyframing -- and no writer either, so a scene that
    // loaded a `dayNight` block and was saved lost it. ADR-225 twice over.
    struct DayNightParams {
        params::Parameter<bool>* enabled = nullptr;
        params::Parameter<bool>* paused = nullptr;
        params::Parameter<float>* dayPhase = nullptr;      // the scrub target
        params::Parameter<float>* cycleSeconds = nullptr;
        params::Parameter<float>* phaseOffset = nullptr;
        params::Parameter<float>* sunPeakElevation = nullptr;
        params::Parameter<float>* sunAzimuthAtDawn = nullptr;
        params::Parameter<float>* sunAzimuthBias = nullptr;   // ADR-1961
        params::Parameter<float>* sunElevationBias = nullptr;
        params::Parameter<float>* sunAzimuthSweep = nullptr;
        params::Parameter<float>* sunIntensityScale = nullptr;
        params::Parameter<float>* moonIntensityScale = nullptr;
        params::Parameter<float>* starBrightnessScale = nullptr;
        params::Parameter<float>* hdriIntensityScale = nullptr;
        params::Parameter<float>* glowInfluence = nullptr;
        params::Parameter<float>* fogHorizonBlend = nullptr;
        // No colour parameters. The owner asked for the curves to stay scene-authored, and a wall
        // of stops is a control surface nobody reaches for while looking at the scene. The sun
        // angles below are in DEGREES for the same reason: a raw radian sweep is an inscrutable
        // knob, and a slider from 0 to 90 is not.
    };
    DayNightParams dayNightParams_;
    // ADR-1953: the moving ground's knobs (env/tiles/...), registered when the scene authors `tileDynamics`, so a route
    // (an audio band, a stem, a timeline key) can drive them; and the rings triggered while running.
    struct TileDynamicsParams {
        params::Parameter<float>* amplitude = nullptr;
        std::array<params::Parameter<float>*, kMaxTileWaves> waveAmplitude{};
        std::array<params::Parameter<float>*, kMaxTileWaves> waveSpeed{};
        std::array<params::Parameter<float>*, kMaxTileWaves> waveWavelength{};
        std::array<params::Parameter<float>*, kMaxTileWaves> waveDirection{};
        std::array<params::Parameter<float>*, kMaxTileWaves> waveCrest{};
        std::array<params::Parameter<float>*, kMaxTileWaves> waveOnLand{}; // CP-D r2 (B): how far a train reaches the land
        params::Parameter<float>* breathingAmplitude = nullptr;
        params::Parameter<float>* breathingPeriod = nullptr;
        params::Parameter<float>* rollingX = nullptr;
        params::Parameter<float>* rollingZ = nullptr;
        params::Parameter<float>* ringAmplitude = nullptr;
        params::Parameter<float>* ringSpeed = nullptr;
        params::Parameter<float>* ringDecay = nullptr;
        params::Parameter<float>* ringTrigger = nullptr;  // a rising edge through 0.5 drops a ring
        params::Parameter<float>* ringStrength = nullptr; // the strength a triggered ring carries
        params::Parameter<float>* ringX = nullptr;        // where (world x, z; the tiles' own space)...
        params::Parameter<float>* ringZ = nullptr;
        params::Parameter<float>* ringAhead = nullptr;    // ...or, when > 0, this many metres ahead of the camera
        params::Parameter<float>* contourInterval = nullptr; // ADR-1970
        params::Parameter<float>* contourOffset = nullptr;
        params::Parameter<float>* contourFade = nullptr; // ADR-1995
        std::array<params::Parameter<float>*, 4> glow{}; // ADR-1963: path, contour, crest, pads
        params::Parameter<float>* landingGain = nullptr;        // ADR-1960
        params::Parameter<glm::vec3>* landingColor = nullptr;
    };
    TileDynamicsParams tileDynamicsParams_;
    bool tileDynamicsAuthored_ = false;
    std::vector<TileEvent> tileLiveEvents_;
    float tileTriggerPrevious_ = 0.0f;
    double tileLastTime_ = -1.0;
    void updateTileDynamics(const FrameTime& time); // ADR-1953: live rings; after the camera is final
    // ADR-1953: the moving ground as the renderer will draw it: the authored block, then its parameters and live rings.
    [[nodiscard]] TileDynamics liveTileDynamics() const;
    // ADR-1964: the same block from the parameters' BASES and without live rings -- what no route moves, so what a
    // body plans on (a seek does not replay the routes).
    [[nodiscard]] TileDynamics baseTileDynamics() const;
    // ADR-1955: the tiles ground the characters stand on (the flight's ground node, else the first tiles generator),
    // refreshed before each entity step with the live dynamics, so a body rides what is drawn; its landings become the
    // dynamics' springs (ADR-1954). `tileGroundOffset_` is the node's world translation.
    TileGround tileGround_;
    glm::vec3 tileGroundOffset_{0.0f};
    void refreshTileGround(double now);
    // ADR-1991: no skinned mesh sinks into a tile. After the rigs are posed, each character near the camera is lifted
    // (drawn only; the simulation is untouched) by the deepest of its low vertices (feet, shins, hands) below the top
    // of the tile under THAT vertex -- a landing crouch, a neighbouring tile ringing higher, a stride over a step.
    void groundCharactersOnTiles();
    struct LowVertices {
        std::size_t vertexCount = 0;
        std::vector<std::uint32_t> indices;
    };
    std::unordered_map<MeshId, LowVertices> lowVertices_;
    float lastCharacterLift_ = 0.0f; // the largest lift this frame (diagnostic, read by tests)
    std::unordered_map<RigId, float> lowestFoot_; // CPD-R7
public:
    [[nodiscard]] float lastCharacterLift() const { return lastCharacterLift_; }
    // The Throw Lab's diagnostic (CPD-R7): per rig, the lowest posed low vertex (feet, shins, hands) in world y this
    // frame, after the lift -- where the drawn feet are. NaN when the rig was not grounded this frame.
    [[nodiscard]] float lowestFootY(RigId rig) const {
        const auto it = lowestFoot_.find(rig);
        return it == lowestFoot_.end() ? std::numeric_limits<float>::quiet_NaN() : it->second;
    }
private:
    params::Parameter<bool>* showSkybox_ = nullptr;                 // ADR-350
    params::Parameter<bool>* proceduralSkyBackground_ = nullptr;    // ADR-350
    params::Parameter<bool>* lightFromEnvironment_ = nullptr;       // ADR-350
    params::Parameter<float>* skyBloom_ = nullptr;                  // ADR-350
    params::Parameter<float>* skyVisibleIntensity_ = nullptr;       // ADR-2103: env/skyIntensity
    params::Parameter<glm::vec3>* skyTint_ = nullptr;               // ADR-2103: env/skyTint
    bool dayNightNightMap_ = false;       // which map is currently bound
    Scene scene_;
    std::vector<std::unique_ptr<CompositionNode>> nodes_;
    bool dirty_ = true;
    std::uint64_t flattens_ = 0;
    // The texture table as the last rebuild left it, as a digest. What makes a flatten's bump of
    // `Scene::textureVersion` conditional on a texture having actually changed rather than on a
    // flatten having happened (ADR-273).
    std::uint64_t textureDigest_ = 0;
    // ADR-1642: program textures that failed to load, said once each rather than on every rebuild.
    std::unordered_set<std::string> programTextureWarned_;
    void collectProgramTextures();
    bool legacyProceduralGeneration_ = false;
    glm::vec3 center_{0.0f};
    float radius_ = 1.0f;
    float cameraAngle_ = 0.0f;
    // Free camera (camera/mode = 1): explicit position/target parameters instead of the orbit.
    params::Parameter<int>* cameraMode_ = nullptr;
    // Volumetric atmosphere (ADR-032): scene/volume* next to scene/fog*.
    params::Parameter<float>* volumeDensity_ = nullptr;
    nlohmann::json postJson_;
    params::Parameter<float>* fogHeight_ = nullptr;
    params::Parameter<float>* fogHeightFalloff_ = nullptr;
    // ADR-568 (§7): the layer's shape, beside the height and the falloff it shapes.
    params::Parameter<float>* fogUpperDensity_ = nullptr;
    params::Parameter<float>* fogHeightCurve_ = nullptr;
    params::Parameter<float>* fogGroundFollow_ = nullptr; // ADR-715
    params::Parameter<float>* fogPooling_ = nullptr;      // ADR-717
    params::Parameter<glm::vec3>* fogSpectral_ = nullptr; // ADR-1908
    params::Parameter<float>* waterSurface_ = nullptr;            // ADR-1910
    params::Parameter<glm::vec3>* waterDownwelling_ = nullptr;    // ADR-1910
    params::Parameter<float>* horizonDensity_ = nullptr; // ADR-705 (§7)
    scene::ReflectionBandParameters bandParams_;         // ADR-1151 (empty unless the scene has bands)
    // ADR-055/ADR-360: the whole field, live. Two of these existed; the other twelve were authored
    // only, and `enabled` -- the gate every other one hangs off -- was reachable from neither the
    // UI nor a save, so `scene/windSpeed` could be dragged to its maximum and do nothing. The two
    // original paths keep their spelling (`scene/windSpeed`, `scene/windDirection`): renaming them
    // to `scene/wind/*` would orphan the value in every project that already has one.
    params::Parameter<bool>* windEnabled_ = nullptr;
    params::Parameter<float>* windSpeed_ = nullptr;
    params::Parameter<float>* windDirection_ = nullptr;
    params::Parameter<float>* windGustAmount_ = nullptr;
    params::Parameter<float>* windGustScale_ = nullptr;
    params::Parameter<float>* windGustSpeed_ = nullptr;
    params::Parameter<float>* windGustSharpness_ = nullptr;
    params::Parameter<float>* windTurbulence_ = nullptr;
    params::Parameter<float>* windTurbulenceScale_ = nullptr;
    params::Parameter<float>* windTurbulenceSpeed_ = nullptr;
    params::Parameter<float>* windRegionScale_ = nullptr;
    params::Parameter<float>* windRegionAmount_ = nullptr;
    params::Parameter<float>* windRegionDrift_ = nullptr;
    params::Parameter<float>* windFlutterScale_ = nullptr;
    params::Parameter<float>* volumeScattering_ = nullptr;
    params::Parameter<float>* volumeAbsorption_ = nullptr;
    params::Parameter<float>* volumeAnisotropy_ = nullptr;
    params::Parameter<float>* volumeNoise_ = nullptr;
    params::Parameter<float>* volumeNoiseScale_ = nullptr;
    params::Parameter<float>* volumeNoiseSpeed_ = nullptr;
    params::Parameter<float>* volumeEmission_ = nullptr;
    params::Parameter<glm::vec3>* styledSkyAmbient_ = nullptr;
    params::Parameter<glm::vec3>* styledGroundAmbient_ = nullptr;
    params::Parameter<int>* volumeSteps_ = nullptr;
    // ADR-570 (§20/§22): the self-shadow march, beside the march steps it is a march of.
    params::Parameter<int>* volumeShadowSteps_ = nullptr;
    params::Parameter<float>* volumeShadowStrength_ = nullptr;
    // ADR-573 (§27): two volumetric controls that existed, shipped, and could only be
    // reached by hand-editing a scene file. Parameters now, so they are drawable,
    // automatable and modulatable like every other control on this pass.
    params::Parameter<float>* volumeLocalLights_ = nullptr;
    params::Parameter<float>* volumeMaxDistance_ = nullptr;
    params::Parameter<bool>* volumetricEnabled_ = nullptr;   // ADR-2210 scene/volumetric/enabled
    params::Parameter<float>* volumetricDistance_ = nullptr;  // scene/volumetric/distance
    params::Parameter<float>* volumetricIntensity_ = nullptr; // scene/volumetric/intensity
    // ADR-2580: the local volume's placement (its shape is scene data), and ADR-2581's opt-in.
    params::Parameter<glm::vec3>* volumetricRegionCenter_ = nullptr; // scene/volumetric/region/center
    params::Parameter<glm::vec3>* volumetricRegionSize_ = nullptr;   // scene/volumetric/region/halfExtent
    params::Parameter<float>* volumetricRegionEdge_ = nullptr;       // scene/volumetric/region/edge
    params::Parameter<bool>* volumetricCloudDepth_ = nullptr;        // scene/volumetric/cloudDepth
    // ADR-574: ADR-058's surface/volume coupling. Unreachable until the reason recorded
    // for its omission was tested and turned out to be false about its own code.
    params::Parameter<float>* fogHeightAmount_ = nullptr;
    params::Parameter<float>* fogSky_ = nullptr; // ADR-918
    params::Parameter<float>* fogSkyDistance_ = nullptr; // ADR-918: where the fog is all sky colour
    params::Parameter<float>* volumeJitter_ = nullptr; // ADR-461
    // How far the directional shadow cascades reach; 0 = ADR-112's automatic range. See
    // `Environment::shadowRange` for why a scene is allowed an opinion about this one.
    params::Parameter<float>* shadowRange_ = nullptr;
    params::Parameter<float>* keyLight_ = nullptr;   // multiplier on the default key light
    // ADR-905: `scene/ecologyLight`, the final behind `ecologyLightGain_` (the file's value).
    params::Parameter<float>* ecologyLight_ = nullptr;
    // ADR-945: `scene/glow-pools/{reach,faintest,distance}` behind the three settings above.
    params::Parameter<float>* ecologyPoolReachParam_ = nullptr;
    params::Parameter<float>* ecologyPoolFaintestParam_ = nullptr;
    params::Parameter<float>* ecologyPoolDistanceParam_ = nullptr;
    bool addedKeyLight_ = false;
    mutable std::uint64_t frameCounter_ = 0;
    params::Parameter<glm::vec3>* fogColor_ = nullptr;
    scene::Environment volumeSetting_; // the scene-file values behind the scene/volume* parameters
    wind::WindParams windSetting_;     // the scene-file values behind the scene/wind* parameters
    std::string volumeDensityFieldSetting_;
    std::string volumeColorFieldSetting_;
    glm::vec3 fogColorSetting_{0.012f, 0.012f, 0.02f};
    bool fogColorSet_ = false;
    params::Parameter<glm::vec3>* cameraPosition_ = nullptr;
    params::Parameter<glm::vec3>* cameraTarget_ = nullptr;
    int cameraModeSetting_ = 0;
    glm::vec3 cameraPositionSetting_{0.0f, 2.0f, 10.0f};
    glm::vec3 cameraTargetSetting_{0.0f, 1.0f, 0.0f};
    // Camera mode 2 (spline, ADR-026): rides the named scene spline at camera/splineT (0..1 of the
    // length), looks camera/lookAhead units further along, offset in the spline frame.
    std::string cameraSplineSetting_;
    params::Parameter<float>* cameraSplineT_ = nullptr;
    params::Parameter<float>* cameraLookAhead_ = nullptr;
    params::Parameter<float>* cameraSplineBank_ = nullptr; // ADR-1166
    params::Parameter<float>* cameraSplineUp_ = nullptr;   // ADR-1541
    params::Parameter<glm::vec3>* cameraSplineOffset_ = nullptr;
    // Camera mode 3 (the journey, ADR-1042): walks the periodic path of `journeySetting_` through a
    // world repeated by the same screw, at camera/journey/distance metres, wrapping invisibly.
    std::optional<Journey> journey_; // one or more chapters
    // The camera's global journey distance this frame (0 without a journey).
    [[nodiscard]] double journeyCameraDistance() const;
    void followCameraWarps(const glm::vec3& eye); // ADR-1044: near-field warps follow the eye
    params::Parameter<float>* journeyDistance_ = nullptr;
    params::Parameter<float>* journeyLookAhead_ = nullptr;
    params::Parameter<float>* journeyHeight_ = nullptr;
    params::Parameter<float>* journeyYaw_ = nullptr;
    params::Parameter<float>* journeyPitch_ = nullptr;
    params::Parameter<float>* journeyBob_ = nullptr;
    params::Parameter<float>* journeyStride_ = nullptr;
    params::Parameter<float>* journeySway_ = nullptr;
    params::Parameter<float>* journeySwayRate_ = nullptr;
    params::Parameter<float>* journeyRadius_ = nullptr;
    params::Parameter<glm::vec3>* journeyLookAt_ = nullptr;
    params::Parameter<float>* journeyLookAtWeight_ = nullptr;
    // The eye pushed out of the named SDF by the collision guard (ADR-1042); a pure function of the
    // frame's live tree, so seek-exact.
    [[nodiscard]] JourneyPose guardJourneyPose(JourneyPose pose, std::size_t chapter) const;
    // Camera shake (ADR-098): a camera-space offset, in every camera mode. `start` is the second
    // the impulse began -- a parameter and not a timer, which is what keeps a decaying shake a pure
    // function of the playhead. See scene::CameraShake.
    params::Parameter<float>* cameraShakeAmplitude_ = nullptr;
    params::Parameter<float>* cameraShakeFrequency_ = nullptr;
    params::Parameter<float>* cameraShakeDecay_ = nullptr;
    params::Parameter<float>* cameraShakeRotation_ = nullptr;
    params::Parameter<float>* cameraShakeStart_ = nullptr;
    // ADR-1048: camera breathing (camera/breath/*): amount, forward, lift, side, yaw, pitch, fov.
    std::array<params::Parameter<float>*, 7> cameraBreath_{};

    // ---- multiple cameras (ADR-245) -------------------------------------------------------------
    //
    // The collection, the parameter handles for the authored cameras, and this frame's answer.
    //
    // `cameraChannels_` is parallel to the *authored* cameras (everything but the main one, whose
    // channels are the `camera*_` handles above). Rebuilt by `registerParameters`, so it is empty
    // and harmless in an unattached composition.
    CameraDirection cameraDirection_;
    struct CameraChannels {
        CameraId id = kNoCamera;
        params::Parameter<glm::vec3>* position = nullptr;
        params::Parameter<glm::vec3>* target = nullptr;
        params::Parameter<float>* fov = nullptr;
        params::Parameter<float>* focalLength = nullptr;
        params::Parameter<float>* splineT = nullptr;
        params::Parameter<float>* lookAhead = nullptr;
        params::Parameter<glm::vec3>* splineOffset = nullptr;
        // ADR-760: a follow rig's offset and an aim rig's offset, as keyable channels -- registered
        // only for a rig that follows or aims at a node, so every other rig and every project
        // written before this keeps exactly the parameters it had. Null otherwise.
        params::Parameter<glm::vec3>* followOffset = nullptr;
        params::Parameter<glm::vec3>* aimOffset = nullptr;
    };
    std::vector<CameraChannels> cameraChannels_;
    ActiveCameraState activeCamera_;
    // ADR-391. Editor state, deliberately not serialised: see `setViewportView`.
    ViewportView viewportView_;
    CameraPose editorCamera_;
    bool editorCameraSeeded_ = false;
    // ADR-890. Set by `applyViewportView` on every frame: true when the pose on screen is one the
    // film does not own (the editor's viewpoint, or an authored rig looked through). Anything that
    // adjusts the *film's* camera after `applyViewportView` has run -- `applyDirectedAim` is the one
    // such thing -- asks this first, or it moves a frame that is somebody else's.
    bool viewportOwnsFrame_ = false;
    // What the director has seen happen, as spans. A scenario's run is live state (ADR-210: it is
    // started by `autoStart` or by a signal edge, not by a second on the timeline), so the only
    // honest span for one is "it began when this composition first saw it begin". An entry whose
    // `endSeconds <= startSeconds` is still running.
    //
    // This is the one part of camera direction that is not a pure function of the playhead, and it
    // is the same compromise ADR-217's hold already makes for the same reason. A seek clears it.
    std::vector<CameraEventSpan> cameraEvents_;
    // Evaluates one authored camera's channels into a pose. Free function shape kept private
    // because it needs the composition's splines.
    [[nodiscard]] CameraPose evaluateAuthoredCamera(const CameraRig& rig,
                                                    const CameraChannels* channels) const;
    // Evaluates the main camera exactly as this file always has: orbit, free or spline, from the
    // `camera/*` parameters. Extracted from `applyParameters` without a change of behaviour.
    [[nodiscard]] CameraPose evaluateMainCamera() const;
    // ADR-1166: the main spline camera's lean into its turn, in degrees of roll (0 unless camera/splineBank is set).
    [[nodiscard]] float splineBankDegrees() const;
    [[nodiscard]] glm::vec3 splineCameraUp() const; // ADR-1541
    // ADR-391: the frame the *viewport* is showing, applied over the film's camera once the film's
    // camera is final. A no-op in `Film` mode, which is every render.
    void applyViewportView(float mainFovDegrees);
    // Folds this frame's staging state into `cameraEvents_`. Called from `updateBehaviour`, after
    // the staging tick, so a scenario that began this frame is visible to this frame's cut.
    void observeCameraEvents(double seconds);
    // Registers `cameras/<slug>/*` for every authored camera. Called from `attach` and again when
    // the collection changes; `ParameterSet::add` returns the existing parameter for a path that is
    // already there, so a camera that did not move keeps the very pointer its tracks are bound to.
    void registerCameraChannels(params::ParameterSet& params, float reach);
    double currentTime_ = 0.0;
    void updateCharacters(const FrameTime& time); // ADR-086
    // One node's request into its rigs' players at timeline second `now`. Shared by a frame and a replay step.
    void pushAnimation(CompositionNode& node, double now, bool warn);
    bool setNodeAnimation(CompositionNode& node, const std::string& state, double now, float blend, float speed,
                          bool rebase, std::optional<bool> loop, std::optional<double> blendFrom);
    // ADR-3230: one node's standing request, as a checkpoint carries it.
    struct NodeAnimationRequest {
        std::string state;
        float blend = -1.0f;
        float speed = 1.0f;
        std::string applied;
        double appliedAt = 0.0;
        double blendFrom = 0.0;
        bool pushed = false;
        bool rebase = false;
        std::optional<bool> loop;
    };
    void applyMorphOverrides();
    RigStats rigStats_;   // ADR-086: what the last update() spent posing skinned characters
    // ADR-2117: one parameter set per crowd the nodes name. `look` (0..1) weights every member's "crowd-look" aim
    // layer toward `lookTarget` (world); `sway` (0..1) weights its "crowd-sway" layers; `lag` (seconds) is how far
    // its clips run behind the timeline -- a timeline track of it is a seek-safe slow-down (its slope is 1 - speed).
    struct CrowdParams {
        std::string name;
        params::Parameter<float>* look = nullptr;
        params::Parameter<float>* sway = nullptr;
        params::Parameter<float>* lag = nullptr;
        params::Parameter<glm::vec3>* lookTarget = nullptr;
        params::Parameter<float>* speedScale = nullptr; // ADR-2225 amendment: multiplies the navigated group's cruise speeds
        params::Parameter<float>* gather = nullptr;     // ...moves its goals toward the command's destination (0..1)
        params::Parameter<float>* density = nullptr;    // ...scales its slots' spacing (0.5..2)
    };
    std::vector<CrowdParams> crowds_;
    void registerCrowdParameters(params::ParameterSet& params);
    void refreshCrowdParameters(); // incremental: a new crowd name gets its parameters, a name no node holds loses them
    std::shared_ptr<const ParamSeries> crowdSeries_;
    bool crowdLive_ = false;
    void syncCrowdInputs();
    void driveCrowds();
    // ADR-2223/2225 (115): the navigated crowd. Its members are the nodes whose `animation.crowd`
    // names one of its groups (one crowd concept, 115 O2); it walks on `crowdSurface_` (ADR-2220).
    crowd::CrowdDesc crowdDesc_;
    std::vector<glm::vec3> crowdDebugPoints_; // ADR-2228: a, b, a, b, ... (the `crowd` debug layer)
    std::vector<glm::vec4> crowdDebugColors_; // one per segment
    crowd::CrowdWorld crowd_;
    std::unique_ptr<nav::INavSurface> crowdSurface_;
    std::shared_ptr<nav::NavMesh> navMesh_;          // ADR-2221: when the crowd block asks for a navmesh
    std::uint64_t navMeshSignature_ = 0;
    bool navForceBuild_ = false; // rebuildNavigation(true): this install skips the signature and the cache
public:
    // ADR-2221: what the last navmesh install cost, by part. `viaSignature`: the mesh came from the cache by the
    // composition's own signature, with no gather.
    struct NavInstallStats {
        double signatureMs = 0.0;
        double gatherMs = 0.0;
        double buildOrLoadMs = 0.0;
        bool viaSignature = false;
        bool kept = false; // the mesh already installed was kept (same signature)
    };
    [[nodiscard]] const NavInstallStats& navInstallStats() const { return navInstall_; }
    // A hash of everything the navmesh is a function of that the composition already holds: the nodes as
    // written (assets, transforms, distributions, seeds, terrain recipes, bob names), every node's world
    // transform as flattened now (a bobbing isle where it stands), the loaded mesh data, the surface
    // settings and bounds, and -- through the settings hash -- the builder, Recast and engine versions.
    [[nodiscard]] std::uint64_t navGeometrySignature() const;
private:
    NavInstallStats navInstall_;
    std::vector<glm::vec3> navDebugPoints_;           // the navmesh's polygon edges, built once per install
    std::vector<glm::vec4> navDebugColors_;
    std::vector<std::string> crowdNodes_;
    void installCrowd();
    void driveNavigatedCrowd(double seconds);
    void addCrowdWalls(spatial::ObstacleField& field) const;
    // ADR-551. `terrainGround_` adapts this composition's own terrain to `IGroundQuery`;
    // `groundQuery_` is what the layers actually ask, and is null until something installs one.
    class TerrainGroundQuery final : public IGroundQuery {
    public:
        explicit TerrainGroundQuery(const Composition& owner) : owner_(owner) {}
        [[nodiscard]] GroundSample sampleAt(const glm::vec3& worldPoint) const override;

    private:
        const Composition& owner_;
    };
    TerrainGroundQuery terrainGround_{*this};
    const IGroundQuery* groundQuery_ = nullptr;
    // Scene-level material programs (ADR-030): "materialPrograms" in the file, parameters
    // "material/<name>/…", referenced by Material::program.
    CompositionData compositionData_;
    [[nodiscard]] entity::Navigator buildNavigator() const;
    // The luminous patches of ecology, as places worth walking to (ADR-093, §6).
    [[nodiscard]] std::vector<entity::InterestPoint> glowInterestPoints() const;
    [[nodiscard]] std::uint32_t worldSeed() const;
    // Marks the entities of entity-driven nodes that fall outside the camera frustum. This only
    // suppresses drawing; rig evaluation remains timeline-driven so a character cannot freeze at
    // the frustum edge. ADR-086's cullDistance remains the animation distance policy. Deliberately
    // only for nodes an entity drives: every other node's visibility is somebody else's decision
    // and flipping it here would be a rendering change smuggled in as an optimisation.
    void cullEntityNodes();

    // Turns a behaviour's Activity into an animation state on the node it drives (ADR-086/087),
    // and answers where that node's joints are (ADR-274).
    //
    // Both halves of the seam in one object because both need the same one fact and nothing else:
    // which node this entity drives. Only the composition knows which node holds which rig, so the
    // pose sink lives here; the skeleton query needs the identical lookup, and a second class
    // beside this one would be a second copy of it kept in step by hand.
    class AnimationSink final : public entity::IPoseSink,
                               public entity::ISkeletonQuery,
                               public entity::IRootMotionSource {
    public:
        AnimationSink(Composition& owner, std::string node, const entity::Entity& entity)
            : owner_(owner), node_(std::move(node)), entity_(entity) {}
        void setLocomotion(const entity::LocomotionState& state) override;
        // The first half of `setLocomotion`: which clip the body wants, asked of its node. Alone, it is what a
        // seek's replay does on every step (ADR-3230).
        void requestClip(CompositionNode& node, const entity::LocomotionState& state);
        // ADR-300. The second half of `setLocomotion`: the fields the first half does not read.
        // Separate because it does a different thing -- it does not push an animation *state*, it
        // writes this frame's intent onto the node's layer stack, in the entity's own frame.
        void driveLayers(const entity::LocomotionState& state);
        // ADR-3253: finds the first step of this node's rigs, on a character that asks for one, and says where they stand.
        // False when it asks for none.
        bool placeFirstStep(CompositionNode& node);
        // Phase B §4. The context the procedural layers read, rebuilt from the seam each frame and
        // kept so a layer, a test or a debug view can ask for it without re-deriving the node's
        // world transform. Valid only after `driveLayers` has run for this frame.
        [[nodiscard]] const MotionContext& motion() const { return motion_; }
        [[nodiscard]] const std::string& nodeName() const { return node_; }
        [[nodiscard]] const std::string& entityName() const { return entity_.desc().name; }
        [[nodiscard]] const entity::Entity& entity() const { return entity_; }
        // Which clip the body's motion provider has it in, and where in it. False when no provider poses it: the
        // rig's own player does.
        [[nodiscard]] bool playing(const SkinnedRig& rig, contact::Playing& out) const;
        // The joint's transform in the entity's own frame -- the rig's model space. False when
        // this node carries no rig, no rig of its carries the joint, or the rig has not been posed.
        [[nodiscard]] bool jointTransform(std::string_view joint, scene::Transform& out) const override;
        // ADR-337. The only method on this object that answers a question about the *simulation*
        // rather than about the drawing, and it does not write it: it reports, and the entity
        // decides. Entity-local, in the asset's own units, exactly like `jointTransform`.
        [[nodiscard]] entity::RootMotionSample rootMotion(double now) const override;

    private:
        Composition& owner_;
        std::string node_;
        const entity::Entity& entity_;
        // The model-space matrices the last query derived, and the rig and palette version they
        // came from. A socket query is `poseToModel` over every joint -- 89 of them on an alien --
        // and a body may carry several sockets, so the second one in a frame is a lookup. Keyed on
        // `SkinnedRig::paletteVersion`, which the rig bumps on every re-pose and on nothing else,
        // so a held or rate-limited rig answers from the cache and a re-posed one never does.
        mutable std::vector<glm::mat4> model_;
        mutable RigId modelRig_ = kInvalidRig;
        mutable std::uint64_t modelVersion_ = 0;
        mutable bool modelValid_ = false;
        MotionContext motion_;

        // Phase B. The provider chain for THIS body, and the clip provider at the bottom of it.
        // Owned here because the entries index this rig's clips; the memory that distinguishes one
        // frame from the next is owned by the `Entity` (ADR-541) and replayed by a seek.
        //
        // Built lazily on the first frame the rig exists: a rig is not loaded when the sink is
        // constructed, so building it at bind time would build it against nothing.
        entity::ClipMotionProvider clipProvider_;
        // ADR-623. In front of the clip provider when the body opted in, and only then. The asset
        // is shared with every body on the same skeleton and config (ADR-650); holding it here
        // keeps it alive for as long as this provider points into it.
        entity::MatchMotionProvider matchProvider_;
        std::shared_ptr<const MotionAsset> matchAsset_;
        // ADR-825: the slot this body's baked database arrives through, or null (built in memory).
        const MotionDatabaseSlot* matchSlot_ = nullptr;
        entity::MotionChain chain_;
        bool chainBuilt_ = false;
        RigId chainRig_ = kInvalidRig;
        void buildChain(const SkinnedRig& rig);

    public:
        // Build this body's chain now if its rig exists and it has not been built. Called before
        // the entities advance, so the first frame a body is simulated already has its providers:
        // a chain built lazily at the first *pose* left frame 0 unsimulated, and a seek, which
        // replays with the chain present, then disagreed with a play (ADR-360).
        void prepareChain();
        // What the chain is made of, for a seek's checkpoints: memory advanced by one chain is not memory
        // another can go on from, and the chain's address says nothing of what is in it.
        [[nodiscard]] std::uint64_t chainKey() const {
            return (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(matchAsset_.get())) << 8) ^
                   (clipProvider_.entries().size() << 4) ^ chain_.size();
        }
        [[nodiscard]] const entity::MatchMotionProvider* matcher() const {
            return matchAsset_ != nullptr ? &matchProvider_ : nullptr;
        }

    public:
        // Whether this body's base pose came from the chain on the last frame, and what the chain
        // said. Reported so that "is the opt-in actually doing anything" is answerable from
        // outside -- which is the question a seam called by nothing cannot answer.
        [[nodiscard]] const entity::MotionChain& chain() const { return chain_; }
        [[nodiscard]] bool posedByProvider() const { return posedByProvider_; }
        [[nodiscard]] const entity::MotionChainResult& chainResult() const { return chainResult_; }

    private:
        bool posedByProvider_ = false;
        entity::MotionChainResult chainResult_;
    };
    ClipCueSource clipCues_;
    // ADR-3231, all of it in composition_contact.cpp.
    struct ContactSlot { // one for each of the recorder's bodies
        CompositionNode* node = nullptr;
        const AnimationSink* sink = nullptr;
        RigId rig = kInvalidRig; // kInvalidRig: a thing
    };
    std::unique_ptr<contact::Recorder> contacts_;
    std::vector<ContactSlot> contactSlots_;
    std::vector<contact::BodyStep> contactBodies_;
    std::vector<contact::Plan> plannedContacts_;
    // ADR-3250: what the things that plans name are made of, as authored, by the name the plan uses.
    struct TouchedPart {
        int node = -1;                          // `local` is in this node's space; -1: in the world, and it stays
        MeshId mesh = kInvalidMesh;             // of the scene; or
        std::shared_ptr<const MeshData> model;  // a copied model's
        glm::mat4 local{1.0f};
        glm::vec3 lo{0.0f}, hi{0.0f};           // the mesh's own box
        std::string material;
        contact::With with = contact::With::Object;
        std::int32_t instance = -1;
    };
    struct TouchedThing {
        int node = -1; // the node, or the terrain that carries the copies
        std::vector<TouchedPart> parts;
    };
    std::map<std::string, TouchedThing> touchedThings_;
    // ADR-3254. A place without a size, which stays the node's own.
    struct Place {
        glm::vec3 position{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        [[nodiscard]] bool operator==(const Place&) const = default;
    };
    struct Carry {
        std::string thing;
        contact::PlannedSide who;
        contact::Carrying clip;
        double from = 0.0;
        double to = 0.0;
        Place grip; // the thing in the hand's own space
        Place left; // the thing in the scene, from `to` on
        std::shared_ptr<const contact::Flight> flight; // or its way from there (ADR-3255), in the world as contacts see it
        [[nodiscard]] bool operator==(const Carry& o) const;
    };
    struct Reached { // what was measured of a plan that carries, for its record
        std::string who;
        contact::PlannedSide with;
        std::string joint;
        double from = 0.0;
        contact::Surface surface;
    };
    std::vector<Carry> carries_; // those that happen, by when they begin
    std::vector<Reached> carryReached_;
    std::vector<CarryReport> carryReports_;
    std::vector<std::pair<std::string, Place>> carriedNow_; // where the drawn second has them
    std::uint64_t carriesSerial_ = 0;
    std::uint64_t carriedSerial_ = 0; // of the carries `carriedNow_` was worked out from
    std::uint64_t carryTracks_ = 0;   // the key tracks they were worked out from
    bool carryRetry_ = false;
    bool plansCarry_ = false;
    std::vector<CarryReport> carrySaid_; // what was last logged, while it is worked out again
    [[nodiscard]] std::optional<Place> handAt(const contact::PlannedSide& who, const contact::Carrying& clip, double seconds, const Transform& body) const;
    [[nodiscard]] Transform carrierAt(const CompositionNode& node, double seconds, const world::HistoryAutomation& automation) const;
    [[nodiscard]] const Carry* carryOf(const std::string& thing, double seconds) const;
    [[nodiscard]] static Transform putAt(Transform own, const Place& world, const Transform& parent);
    [[nodiscard]] bool carryTracksEdited() const;
    void resolveCarries(const world::HistoryAutomation* automation, const contact::SolidMeshes& solids, std::span<const contact::Body> bodies);
    // ADR-3255: how `carry` goes on once it is let go. All of it is worked out here, when the contacts are set up.
    void letGo(Carry& carry, CarryReport& report, const world::HistoryAutomation& automation, const contact::SolidMeshes& solids, std::span<const contact::Body> bodies);
    [[nodiscard]] Place leftAt(const Carry& carry, double seconds) const; // from `carry.to` on
    struct WorkedOut {
        std::shared_ptr<const contact::Flight> flight;
        std::optional<double> passes; // where nothing stops it, when it is where it was thrown to
        glm::vec2 lo{0.0f}, hi{0.0f}; // the piece of the ground over which anything was asked
        std::uint64_t stood = 0;      // and what stood there
    };
    std::map<std::uint64_t, WorkedOut> flights_; // by all they were worked out from
    std::map<std::uint64_t, WorkedOut> flightsBefore_;
    std::uint64_t flightsWorkedOut_ = 0;
    void measurePutDowns(const world::HistoryAutomation* automation);
    void placeCarried(double seconds);
    [[nodiscard]] contact::Surface surfaceOf(const contact::Plan& plan, const glm::vec3& from, double now,
                                             const world::HistoryAutomation* automation) const;
    bool contactMeasuring_ = false;
    bool seekForRender_ = false;
    bool contactsWanted_ = false;   // somebody asked for the record
    bool contactResponses_ = true;  // the scene may answer
    bool contactsRespond_ = false;  // and has something that does
    bool contactsSettled_ = false;  // looked at in a drawn frame since the last flatten
    std::vector<contact::Present> present_;
    double pressedAt_ = -1.0; // the second scene_.presses.now is for
    std::vector<contact::DrawnFoot> drawnFeet_;
    std::uint64_t contactKey_ = 0; // what the recorder was set up for, and part of a checkpoint's key
    bool contactsStale_ = true;    // the scene was flattened again
    bool contactsMatter_ = false;  // somebody could touch something, or somebody asked
    // Edits of what places and shapes the scene's things, which a person may set without the scene being flattened (ADR-3251).
    params::BaseEdits placeEdits_ = std::make_shared<std::atomic<std::uint64_t>>(0);
    std::uint64_t placeEditsSetUp_ = 0; // how many there were when the contacts were set up
    std::uint64_t placeEditsLast_ = 0;  // and in the last frame
    int placeEditsRest_ = 1000;         // frames since the last
    std::uint64_t contactSetUps_ = 0;
    bool contactsHeld_ = false;
    std::string contactTerrain_;   // the terrain node's name
    std::vector<std::string> contactTerrainSurfaces_; // one for each biome
    contact::RuleSet contactRules_;
    std::vector<contact::ShotSpan> contactShots_;
    contact::Responder responder_;
    std::vector<contact::Cause> causes_;     // scratch
    std::vector<contact::Answer> answers_;
    std::vector<contact::Answer> pulses_;    // scratch
    contact::Marks marks_;                   // what `marksTo_` seconds have left (ADR-3246)
    std::vector<contact::MarkNow> marksNow_;
    std::uint64_t marksFrom_ = 0;            // the log's generation when `marks_` was begun
    std::size_t markRecords_ = 0, markPrints_ = 0, markSamples_ = 0; // of it that `marks_` has
    double marksTo_ = -1.0;                  // and the second up to which it has a crowd's
    std::set<std::string> pulseless_;        // paths a pulse named and nothing has; said once
    std::vector<std::string> crowdSurfaces_; // only ever added to
    std::map<std::string, std::vector<ContactSignal>> sent_;
    std::string contactRulesText_;
    std::uint64_t contactShotsKey_ = 0;
    std::uint64_t sentRevision_ = 0;
    std::uint64_t sentFrom_ = 0;  // the log's generation when `sent_` was begun
    std::size_t sentRecords_ = 0; // of it that `sent_` has
    double sentTo_ = -1.0;        // and the second up to which it has a crowd's
    [[nodiscard]] std::string surfaceNamed(const CompositionNode& node, std::string_view material, std::string_view name,
                                           std::string_view fallback) const;
    // The contacts that began in [from, to], in no order.
    void contactCauses(double from, double to, std::vector<contact::Cause>& out) const;
    void answerContacts(const FrameTime& time);
    void growMarks(double now);
    [[nodiscard]] std::vector<contact::CrowdMember> crowdMembers() const;
    // Has the crowd note its footfalls when a rule could answer one. Another world under it starts it again.
    void syncCrowdFeet();
    void prepareContacts(); // sets up, or puts away, what the scene as it is now needs
    void refreshContacts();
    // Whether what places and shapes the things was edited since the contacts were set up. While that goes on, as it
    // does under a drag or a fader, only the first frame of it says so, and then one after it has rested.
    [[nodiscard]] bool placesEdited();
    void countPlaceEdits(CompositionNode& node);
    void pressPlants(const FrameTime& time);
    // Whether the scene shows `node` at `now`, wherever the camera is: what is out of a shot is still there to be touched.
    // With `within`, only the part below that node counts.
    [[nodiscard]] bool shownForContacts(const CompositionNode& node, const world::HistoryAutomation* automation, double now,
                                        const CompositionNode* within = nullptr) const;
    // `automation` as `recordHistory` takes it: null when the finals already carry the timeline.
    void recordContacts(double now, const world::HistoryAutomation* automation);
    // ADR-3260. What stays, but floats, is set up where it rests. How far each such thing is from there: `floatContacts` for
    // the second being drawn or replayed, `driftAt` for any (`drift` counts from 1, as `contact::Floating` does).
    struct DriftTerm {
        std::string bob;
        glm::mat3 by{1.0f}; // from the space the formation's offset is in, to the world
    };
    std::vector<std::vector<DriftTerm>> contactDrifts_;
    std::map<std::string, std::uint32_t, std::less<>> driftByName_; // by what a contact calls it
    std::vector<glm::vec3> driftsNow_;                              // scratch
    void floatContacts();
    [[nodiscard]] glm::vec3 driftAt(std::uint32_t drift, double seconds) const;
    [[nodiscard]] std::uint32_t driftNamed(std::string_view other) const;
    // `under` becomes the first surface of a model that stays, below `from`, when that is the higher of the two.
    // How high the knee of a body is, from its shape in the contact world; 0 when that has no such body.
    [[nodiscard]] float kneeOf(const entity::Entity& body) const;
    void standOnModels(const glm::vec3& from, float reach, GroundSample& under) const;
    [[nodiscard]] contact::Ground contactGround(const glm::vec3& from, float reach) const;
    [[nodiscard]] static Transform composed(const Transform& outer, const Transform& inner);
    std::vector<std::unique_ptr<AnimationSink>> animationSinks_;
    // ADR-623/ADR-650: one motion database per (skeleton, feature config), shared by every body
    // that matches on it. Built on first use from the rig's own clips.
    std::map<std::string, std::shared_ptr<const MotionAsset>> matchAssets_;
    // ADR-825: one slot per baked (pack, database), loading off-thread and publishing by atomic swap.
    std::map<std::string, std::unique_ptr<MotionDatabaseSlot>> motionSlots_;
    bool blockingMotionLoads_ = false;
    [[nodiscard]] MotionDatabaseSlot* motionSlotFor(const entity::MotionMatchingDesc& m);

public:
    // ADR-825: wait for every requested database before returning from a request -- what an offline
    // render or a headless run sets, so its frames never depend on how long a load took. A live
    // session leaves it off: the body plays its clips until the matcher's database arrives.
    void setBlockingMotionLoads(bool blocking) { blockingMotionLoads_ = blocking; }
    // The slots this composition has asked for, by (pack|database), for a status line and for tests.
    [[nodiscard]] std::vector<std::pair<std::string, MotionLoadStatus>> motionLoadStatus() const;

private:
    [[nodiscard]] std::shared_ptr<const MotionAsset> matchAssetFor(const SkinnedRig& rig,
                                                                   const entity::MotionMatchingDesc& m,
                                                                   const std::string& who);

public:
    // The motion context most recently built for `node`, or null when that node drives no entity
    // or has not been updated yet. Phase B §50 wants this for a debug view; a test wants it to
    // check that the seam arrived, which is the only way to catch a field published into a
    // context nobody reads.
    [[nodiscard]] const MotionContext* motionContext(std::string_view node) const;

    // Phase B §50/§64. What the motion seam did for `node` on the frame just drawn.
    //
    // Exists because "did the provider actually drive this body" has to be answerable from
    // outside the sink. A seam whose only evidence is its own internal state is a seam that can
    // stop working silently, which is the failure this whole stage was closing.
    struct MotionDebug {
        bool found = false;            // this node drives an entity at all
        bool optedIn = false;          // the scene asked for procedural motion
        bool posedByProvider = false;  // ...and it actually happened, this frame
        entity::MotionStatus status = entity::MotionStatus::NoContent;
        int provider = -1;             // which one answered, as a chain index
        // ADR-825 / C §68: a matcher is in this body's chain (its database built or arrived), and
        // what it holds. Index 0 alone cannot say: with no matcher, index 0 IS the clip provider.
        bool matching = false;
        std::size_t databaseSamples = 0;
        std::uint32_t fellThrough = 0; // how many declined before it
        std::uint32_t generation = 0;  // the memory's, so "it never ran" is visible
        float localTime = 0.0f;
        // How many frames the RIG actually consumed an external pose on. Counted by the consumer,
        // which is the only party whose answer cannot be a claim -- see `externalPoseFrames`.
        std::uint64_t externalPoseFrames = 0;

        // **Phase B §50.** Everything above answers "did the provider seam work". These answer
        // "what is the animation actually doing", which is the question §50 exists for and which
        // nothing could ask before: the layer state lived inside `PoseLayerStack` and the body
        // state inside `MotionContext`, and neither was reachable from outside the sink.
        //
        // Gathered here rather than read out of ImGui so it can be **tested without a GPU and
        // without a panel** -- the numbers are the part that can be wrong, and a panel that
        // renders wrong numbers correctly is not debuggable, it is convincing.
        struct LayerRow {
            std::string name;
            PoseLayerKind kind = PoseLayerKind::Aim;
            float requestedWeight = 0.0f; // what the driver asked for this frame
            float realizedWeight = 0.0f;  // what the blend actually applied (§46)
            LayerResolution resolution = LayerResolution::Inactive;
            IkStatus ik = IkStatus::Solved;
            bool hasTarget = false;
            bool hasGround = false;
        };
        std::vector<LayerRow> layers;
        LocomotionMode mode = LocomotionMode::Idle;
        MotionPhase motionPhase = MotionPhase::Idle;
        float groundSpeed = 0.0f;
        float turnRate = 0.0f;
        bool hasGroundPlane = false;
        bool hasLookTarget = false;
        // The pelvis correction and whether it was enough -- "it ran" and "it worked" are
        // different answers and a panel that conflates them hides the interesting case.
        glm::vec3 bodyCompensation{0.0f};
        std::uint32_t unreachableAfterCompensation = 0;
    };
    [[nodiscard]] MotionDebug motionDebug(std::string_view node) const;

    // ---- cinematic awareness (Phase D §36, ADR-834) ----------------------------------------------
    //
    // Where each character sits in the finished frame: optional signals a scene MAY route into
    // behaviour priority, animation quality or attention, and which never feed the simulation's
    // own step -- a character's world state must not depend on where the camera is (§36).
    struct CinematicSignals {
        bool isHero = false;          // the active camera follows or aims at this character's node
        bool inShot = false;          // the character's centre is inside the frame
        float distanceToCamera = 0.0f; // metres, eye to the character's base
        float visibility = 0.0f;      // 0..1: of the rays to it, those the ground and heroes let through
        float screenImportance = 0.0f; // 0..1: frame height it fills, weighted toward the centre
    };
    // The last frame's answer for `entity`, or all-zero for a name that is not a character.
    [[nodiscard]] CinematicSignals cinematicSignals(std::string_view entity) const;
    // Computes every character's signals from the camera as it stands now and writes them to
    // `character.<name>.{isHero,inShot,distanceToCamera,visibility,screenImportance}`.
    void publishCinematicSignals(signals::SignalBus& bus);
    // ADR-1402: every resonance field's probe (`field.<name>.probe`), read by routes from the next frame.
    void publishFieldProbes(signals::SignalBus& bus);

private:

    std::vector<world::EffectInstance> effects_; // ADR-702: authored, round-tripped as "effects"
    // ADR-278: authored, round-tripped as the top-level "lights".
    std::vector<AuthoredLight> authoredLights_;
    std::vector<AuthoredLight> authoredLightsRest_; // structure only; see authoredLightsRest()
    std::vector<AuthoredLightParams> authoredLightParams_; // parallel to `authoredLights_`
    // Where `rebuild` put them in `scene_.lights`, and the node index each one rides (or npos).
    // Resolved once at rebuild rather than by name every frame: the name is the author's handle on
    // the light and the index is the engine's, and looking a string up 60 times a second to move a
    // lamp is the kind of cost that is invisible until a world has three hundred of them.
    static constexpr std::size_t kNoNode = static_cast<std::size_t>(-1);
    std::size_t authoredLightFirst_ = 0;
    std::vector<std::size_t> authoredLightNodeIndex_;
    std::vector<world::HeroPoint> heroes_;   // ADR-074: authored, round-tripped as "heroes"
    std::vector<std::string> heroNodes_;     // ADR-1109: hero node names at the last flatten, sorted
    // ADR-834: per entity, in entity order, the last published cinematic signals and their ids.
    struct CinematicSlot {
        std::string name;
        CinematicSignals value;
        std::array<signals::SignalId, 5> ids{};
        float height = 0.0f; // the body's height, measured once
        std::string visibilitySignal; // `character.<name>.visibility`, for ADR-951's `sought` check
    };
    std::vector<CinematicSlot> cinematic_;
    const signals::SignalBus* cinematicBus_ = nullptr;
    // The subset of `heroes_` a *walker's* clearance field may treat as solid: the ones no entity
    // drives (ADR-349). Storage rather than a filter at the point of use, because
    // `ClearanceField::heroes` is a span and the field outlives the call that built it. Rebuilt by
    // `buildNavigator`, which is the only reader and is called after both lists are known.
    mutable std::vector<world::HeroPoint> walkerHeroes_;
    mutable entity::KeptNavGrid navGrid_;                         // ADR-3243: the last one built, while what it was built from stands
    std::vector<std::shared_ptr<const RigAnalysis>> rigAnalyses_; // ADR-3243: those of the rigs in the scene
    std::uint64_t heroRevision_ = 1;
    std::uint64_t heroPlacementRevision_ = 1;
    // Where each hero's node stood when the hero was last in step with it, so a move can be applied
    // to the hero as a *delta*. A delta rather than a re-measurement, because a hero's position is
    // allowed to be somewhere other than the middle of its object -- Glowmere's elder sits below
    // its crown on purpose -- and re-measuring would quietly throw that authorship away.
    //
    // Parallel to `heroes_`. An empty optional means "no node of that name", which is a legitimate
    // state: a hero may name an assembly of several nodes rather than one object.
    // Exactly the paths `attach` added to the set, taken as the difference between the set before
    // and after it ran, and removed verbatim by `unregisterParameters`.
    //
    // It used to be a hand-written list of twenty-seven path strings while `attach` registered
    // them one at a time, and it had fallen behind by **sixty-four**: all of `camera/shake/*`,
    // `camera/mode`, `camera/position`, `camera/target`, the whole `env/dayNight/*` group and the
    // `scene/volume*` family survived removing a nested scene, leaving ghost rows in the
    // Parameters panel for a scene that no longer existed and writing them back on the next save.
    // Found on 2026-09-23 by widening the nested-removal test from three named paths to a sweep.
    //
    // A diff rather than a list because the list is the thing that goes stale: this cannot fall
    // behind a registrar it is computed from. It is also why the ninety-one `params.add` calls in
    // `attach` needed no edit.
    std::vector<std::string> registeredPaths_;
    std::vector<std::optional<glm::vec3>> heroAnchors_;
    // The authoring half of the same idea, and the reason there are two of these.
    //
    // `heroAnchors_` tracks each node's **final** transform, and `HeroPoint::position` follows it.
    // That is required: a hero riding a flying object has to move with it or the director cannot
    // aim at it (`test_camera_aim`), and an editor drag has to carry the hero along
    // (`test_world_editor`). But the same field is what `toJson` writes, so following the final
    // meant every save recorded wherever the character had wandered to -- the P0 of 2026-09-22,
    // 68 m per save for `ember`, compounding without limit.
    //
    // So the live position keeps following the final, and these two carry the authored value that
    // is actually saved: `heroBaseAnchors_` tracks each node's **base**, and `heroBasePositions_`
    // moves only when that does. An author dragging a node writes the base and moves both; a
    // character walking writes only the final and moves only the live position.
    //
    // `heroBaseAnchors_` is adopted **lazily** -- on first sight in `syncHeroesToNodes` rather than
    // eagerly here -- because a node's base legitimately changes during a load, when the project's
    // `nodes/<name>/position` is applied over the scene's. Seeding eagerly made that look like a
    // drag and moved the hero by the difference, which was the last 68.000 m of the same defect.
    std::vector<std::optional<glm::vec3>> heroBaseAnchors_;
    std::vector<glm::vec3> heroBasePositions_;
    std::vector<AimFollow> aimFollow_;  // ADR-158; empty unless a director cut this camera
    bool continuousTake_ = false;       // ADR-892; a continuous take owns the frame
    // ADR-911: the nodes a rig asked the history of that HIST holds no ring for, each reported
    // once. A smoothed or lagged camera with no history runs on the raw node, and that looks exactly
    // like a working one -- so the only thing that can tell them apart is the log.
    mutable std::vector<std::string> cameraHistoryMissing_;
    // ADR-912: bumped whenever the picture stops continuing the previous frame's -- a hard cut to
    // another camera, found here, or a keyed jump the host finds on the timeline (`markCameraCut`) --
    // and published as `Scene::camera.cutSerial`, which is what the renderer drops its motion history
    // on. `cameraCutThisFrame_` makes the same frame's skinned rigs report no motion either.
    std::uint32_t cameraCutSerial_ = 0;
    bool cameraCutThisFrame_ = false;
    // The root fold every node is drawn through, and HIST records through (`recordHistory`).
    [[nodiscard]] Transform rootFold() const;
    // ADR-911: the subject a rig reads, as HIST would record it this frame -- the root fold over
    // `nodeWorldTransform` -- so the head of a camera's trail and the history behind it are one
    // quantity.
    [[nodiscard]] world::HistorySample subjectHead(const CompositionNode& node) const;
    // ADR-911 (amended 2026-09-27): the node's `HistorySample::placement` -- the placements of the
    // body that drives it and of the bodies that drive its parents (`entity::Entity::placements`).
    [[nodiscard]] std::uint32_t placementOf(const CompositionNode& node) const;
    // ADR-911: the ring HIST keeps for `node`, or the bank's ring count when it keeps none. Reports
    // the missing ring once when `needed`.
    [[nodiscard]] std::size_t subjectRing(const std::string& node, bool needed) const;
    // ADR-912: holds every skinned rig's previous palette on the current one, so the frame of a cut
    // draws no joint motion across it.
    void holdRigsForCut();

    // A hero moved and the world has not settled yet. Moving an object is a *drag* -- sixty
    // positions a second -- and each one that reached `heroRevision_` would re-cut the directed
    // shot, which is a fold of the whole track. The revision moves once, when the motion stops.
    bool heroMotionPending_ = false;
    double heroSettleAt_ = 0.0;
    double heroSettleSeconds_ = 0.25;
    void syncHeroesToNodes();
    void markHeroesMoved();
    void settleHeroes();
    std::vector<entity::EntityDesc> entityDescs_; // ADR-088: authored, round-tripped as "entities"
    std::vector<Performer> performers_;           // ADR-758: not authored here; the sequence's
    void applyPerformers(double now, double dt);
    std::vector<Directive> directives_; // ADR-824, ascending by time
    void applyDirectives(double now, double dt);
    std::vector<entity::EntityWorld::EventProfile> eventProfiles_; // Phase D §26: "worldEvents"
    // Phase D §26: the director's beats this update, raised as world events. Shared by
    // `updateBehaviour` and the replay in `seekWithDirector`.
    void raiseDirectorBeats(double time);
    // ADR-700: the director replay's inputs that are not parameter bases, for the checkpoint key.
    [[nodiscard]] std::uint64_t replayInputKey() const;
    // ADR-671: `visualPlacement` for a replay, one step old, from the finals.
    class ReplayPlacement final : public stage::IVisualPlacement {
    public:
        explicit ReplayPlacement(const Composition& comp) : comp_(comp) {}
        void invalidate() { valid_.assign(valid_.size(), 0u); }
        void capture();
        [[nodiscard]] bool visualPlacement(std::string_view node,
                                           stage::VisualPlacement& out) const override;
        // ADR-700: what a checkpoint keeps of it -- the last step's "flattening", which the next
        // step's director reads.
        [[nodiscard]] const std::vector<stage::VisualPlacement>& placed() const { return placed_; }
        [[nodiscard]] const std::vector<std::uint8_t>& valid() const { return valid_; }
        void set(std::vector<stage::VisualPlacement> placed, std::vector<std::uint8_t> valid) {
            placed_ = std::move(placed);
            valid_ = std::move(valid);
        }

    private:
        const Composition& comp_;
        std::vector<stage::VisualPlacement> placed_;
        std::vector<std::uint8_t> valid_;
    };
    friend class ReplayPlacement;
    // ADR-700: the replay's last placement, for the first frame after a seek. That frame's director
    // asks where nodes are drawn, and a play answers from the previous frame's flattening -- but
    // after a seek the last flattening is from before the jump, a different second entirely. So
    // until the next `update` flattens, `visualPlacement` answers from what the replay captured
    // after its last step, which is the flattening the play would have had. Found by checking the
    // frame after a 30 s scrub: `bull-18`, mid-abduction, 43 m from the play's.
    world::HistoryBank* historyBank_ = nullptr; // ADR-703: the engine's; see `setHistoryBank`
    const world::TransformFrame* effectOffsets_ = nullptr; // Wave 2 (XFORM): the engine's; see `setEffectOffsets`
    const world::TriggerClock* triggerClock_ = nullptr;    // ADR-906: the engine's; see `setTriggerClock`
    std::shared_ptr<const spatial::AudioHistory> audioHistory_; // ADR-1116: the engine's; see `setAudioHistory`
    std::uint64_t simulationInputKey_ = 0;                     // ADR-1119: see `setSimulationInputKey`
    spatial::ResonanceCache resonanceCache_;                   // ADR-1400: the resonators' filtered rows (a cache)
    std::vector<std::pair<std::string, signals::SignalId>> probeSignals_; // ADR-1402: declared probe signals
    const signals::SignalBus* probeBus_ = nullptr;                       // ... on this bus
    // A node's own transform with its XFORM offset composed in (identity when it has none).
    [[nodiscard]] Transform nodeDrawnTransform(const CompositionNode& node) const;
    std::vector<stage::VisualPlacement> seekPlaced_;
    std::vector<std::uint8_t> seekPlacedValid_;
    bool seekPlacementLive_ = false;
    // ADR-800: the instant the last seek landed on, until a frame arrives at any other instant. A
    // frame *at* it does not run the director again. -1 = no seek outstanding.
    double seekLandedSeconds_ = -1.0;
    stage::StagingDesc stagingDesc_;              // ADR-209: authored, round-tripped as "staging"
    stage::Staging staging_;
    std::vector<entity::FieldDesc> fieldDescs_;   // ADR-097: authored, round-tripped as "fields"
    std::string profileLibraryPath_;              // ADR-097: "entityProfiles", relative to the scene
    bool fieldRoutesChecked_ = false;             // has the "a route cannot drive a field" scan run
    entity::EntityWorld entityWorld_;
    // Every solid a walker has to go round, built once per rebuild from the scatter clouds and the
    // heroes (ADR-093, §5). Shared rather than owned outright: the navigator every entity reads is
    // a copy, and they all have to be looking at the same set. Null until the first rebuild.
    std::shared_ptr<spatial::ObstacleField> obstacles_;
    // The same set presented through §3's one-method interface (ADR-090), so a caller holding only
    // a `TerrainQuery` gets the per-instance answer too. A stable member rather than a temporary
    // because `terrainQuery()` hands out a pointer to it.
    entity::NavigationObstacles obstacleBridge_;
    // How coarse the navigation graph is, in metres. 0 disables pathfinding, which leaves the
    // straight-line steering that was here before ADR-093 -- correct, and unable to route.
    float navCellSize_ = 4.0f;
    // 0 keeps the navigator's own default (0.45 m, a person), which is what every scene written
    // before ADR-199 gets.
    float navBodyRadius_ = 0.0f;
    float navWadeDepth_ = 0.0f;
    std::optional<graph::Graph> graph_;
    bool graphDirty_ = false;
    double interactiveRebuildBudgetMs_ = 0.0;
    std::vector<std::string> graphNodes_;      // node names installed by the last evaluation
    std::vector<std::string> graphMaterials_;  // material program names installed by it
    std::vector<std::string> graphWarnings_;
    params::Modulator* graphModulator_ = nullptr;
    std::vector<spatial::GridField> grids_;
    std::vector<GridParameters> gridParams_; // ADR-1122: one per grid in `grids_`, while attached
    Ecosystem ecosystem_;                     // ADR-1200: the authored block (rest values)
    EcosystemParameters ecosystemParams_;     // its live knobs, while attached
    AstralForge astral_;                      // ADR-1221: the authored block (rest values)
    Clouds clouds_;                          // ADR-1289
    // ADR-2113: each wake node's last position and second, for the wisps' wake velocity
    std::unordered_map<std::string, std::pair<glm::vec3, double>> wakePrev_;
    void updateCloudWakes();
    [[nodiscard]] glm::vec3 cloudBobFor(const std::string& name) const; // ADR-2112
    // ADR-3260: the same at any second, with the lift the timeline gives it there. What a route adds to a lift is not in it.
    [[nodiscard]] glm::vec3 cloudBobAt(const std::string& name, double seconds, const world::HistoryAutomation* automation) const;
    struct Replayed {
        double second = 0.0;
        const world::HistoryAutomation* automation = nullptr;
    };
    std::optional<Replayed> replayed_; // the second a seek is working out; `cloudBobFor` answers for that one
    bool bobsRest_ = false;            // while the contacts are set up: things are where they float about
    AttractorWorldBlock attractorWorld_;     // ADR-1850: the authored block (rest values) and the generated world
    std::optional<AttractorWorldParameters> attractorParams_; // its live knobs, while attached
    MeshWire meshWire_;                      // ADR-1862: the authored block (rest values)
    std::optional<MeshWireParameters> meshWireParams_; // its live knobs, while attached
    std::optional<CloudParameters> cloudParams_;       // ADR-2100: the clouds' live knobs, while attached
    Corruption corruption_;                  // ADR-1873: the authored block (rest values)
    std::optional<CorruptionParameters> corruptionParams_;
    std::vector<std::size_t> corruptionEchoes_; // the echo copies' entity indices
    int corruptionLight_ = -1;                  // the opening's light, in scene_.lights
    float corruptionTime_ = std::numeric_limits<float>::quiet_NaN(); // last frame's time (the velocity target)
    void updateCorruption();
    LunarWorldBlock lunar_;                  // ADR-1882
    // ADR-1879; the members from here to portalArriveUp_ are the ACTIVE leg's (ADR-1895: the others wait in legs_)
    PortalBlock portal_;
    std::unique_ptr<Composition> portalWorld_;
    bool portalToRoot_ = false;           // ADR-1885: this portal leads back to the root (not owned)
    Composition* portalTarget_ = nullptr; // the destination when it is not owned (the root)
    Composition* parentPortal_ = nullptr; // the world whose portal leads here
    void linkPortalRoot();
    [[nodiscard]] Composition* destWorld() const { return portalTarget_ != nullptr ? portalTarget_ : portalWorld_.get(); }
    std::vector<Look> looks_;
    // ADR-2151: the top-level keys of the document this composition was read from that `fromJson` does not read --
    // a `_`-prefixed note, a later build's block -- verbatim, so `toJson` writes them back instead of deleting them.
    // A key `toJson` writes itself always wins. Empty for a composition built in code (`newComposition`): there was
    // no document, so there is nothing to keep.
    nlohmann::json keptKeys_ = nlohmann::json::object();
    // ADR-2151: the `nodes` entries the load skipped because their asset is missing (a gitignored pack on this machine,
    // a moved file), verbatim and in file order. A missing asset costs the node its drawing, not its place in the
    // file: `toJson` writes them after the live nodes. Whatever `addNode` refused it for, the next load refuses it the
    // same way, so the file is stable rather than shortened.
    std::vector<nlohmann::json> skippedNodes_;
    SceneFileNames fileNames_;
    std::vector<std::pair<params::IParameter*, std::vector<float>>> lookOriginals_;
    int appliedLook_ = -2;
    [[nodiscard]] int lookIndexAt(double t) const; // -1 = authored; -2 = not yet decidable
    void applyLook(int index);
    bool lookRetry_ = false;
    double portalCrossing_ = 1e30;           // seconds: when the flight crosses the entry plane
    std::optional<Camera> cameraOverride_;
    std::function<std::optional<PortalPose>(double)> cameraPath_;
    // the destination's arrival path (built once the crossing is known): Hermite knots and their tangents
    std::vector<glm::vec3> portalKnots_, portalTangents_;
    std::vector<float> portalKnotTimes_;
    glm::vec3 portalArriveAim_{0.0f, 0.0f, -1.0f}, portalArriveUp_{0.0f, 1.0f, 0.0f};
    void buildPortalArrival();
    // ADR-1895: the journey's legs from this world. The active leg's state lives in the members above; legs_[i] holds
    // leg i's while it is not active (legs_[activeLeg_] is an empty shell).
    struct LegState {
        PortalBlock portal;
        std::unique_ptr<Composition> world;
        bool toRoot = false;
        Composition* target = nullptr;
        double crossing = 1e30;
        std::vector<glm::vec3> knots, tangents;
        std::vector<float> knotTimes;
        glm::vec3 arriveAim{0.0f, 0.0f, -1.0f}, arriveUp{0.0f, 1.0f, 0.0f};
    };
    std::vector<LegState> legs_;
    int activeLeg_ = 0;
    bool legRetry_ = false;
    void swapActiveLeg(LegState& with);
    void activateLeg(int k);
    [[nodiscard]] const Composition* legWorld(int k) const;
    [[nodiscard]] double legCrossing(int k) const;
    [[nodiscard]] double arrivalCrossing() const; // ADR-1899: when the camera arrives in this world (0 for the root)
    [[nodiscard]] bool legReturns(int k) const;    // its world's portal leads back here
    [[nodiscard]] double legReturnCrossing(int k) const;
    [[nodiscard]] int legForTime(double t) const;  // the leg the camera is on (or last; after the last return, n)
    [[nodiscard]] glm::mat3 portalRotation() const;
    [[nodiscard]] static glm::mat3 legRotation(const PortalBlock& b, glm::vec3 entryAxis);
    [[nodiscard]] std::optional<PortalPose> legCameraAt(int k, double seconds) const;
    [[nodiscard]] float portalGround(float x, float z) const;
    void flattenLunar();
    void updatePortal(const FrameTime& time);
    void applyCameraOverride();
    // ADR-1851: a structural change in the live editor generates on a worker; the old world stays on screen until the
    // new one is ready. Offline (no interactive budget) it generates synchronously, so a render is deterministic.
    std::future<std::shared_ptr<const AttractorWorld>> attractorPending_;
    std::uint64_t attractorPendingHash_ = 0;
    void updateAttractorWorld(); // the finals, and a regeneration when a structural one changed
    void applyAttractorCamera(float& fovDegrees); // the composed camera, when it drives
    float attractorRollDegrees_ = 0.0f; // ADR-1853: the flythrough's bank this frame
    // ADR-1956: the flight over a tiles ground (scene file "flight"), built into a table when its spec or ground changes.
    void applyFlightCamera(float& fovDegrees);
    // The flight's table over its ground, rebuilt when the spec or the ground changes; null when there is no flight
    // (ADR-1998: the rings ahead of the camera are placed by it before any frame has posed the camera).
    const FlightTable* ensureFlightTable(bool evenDisabled = false);
    float flightRollDegrees_ = 0.0f;
    FlightSpec flight_;
    FlightTable flightTable_;
    std::uint64_t flightKey_ = 0;
    FlightSpec flightResolved_; // the route with its named features resolved (the table is built from this)
    glm::vec3 flightUp_{0.0f, 1.0f, 0.0f};
    bool flightActive_ = false;
public:
    [[nodiscard]] const FlightSpec& flight() const { return flight_; }
    [[nodiscard]] const FlightTable& flightTable() const { return flightTable_; }
    [[nodiscard]] const FlightSpec& flightResolved() const { return flightResolved_; }

    // ---- ADR-2225 amendment (B3b part 2): the navigated crowd's parameters as a function of the step ----
    // The parameters that steer the simulation (`crowds/<group>/speedScale`): what the engine samples on the 1/60 grid.
    [[nodiscard]] std::vector<params::IParameter*> crowdSimulationParameters() const;
    // Their values on that grid (base + timeline) for the ones the timeline moves; null: every one at its base. Offline
    // only: the crowd's checkpoints are keyed on it. Live (no seek) the crowd reads this frame's final values.
    void setCrowdSeries(std::shared_ptr<const ParamSeries> series);
    void setCrowdLive(bool live) { crowdLive_ = live; }

    // ---- ADR-1998: the moving ground's music as a function of song time ----
    // The parameters that move the ground's height (the swell, the trains, the breath, the drift, the rings and what
    // triggers and places them): what the engine samples over the song. Empty with no moving ground.
    [[nodiscard]] std::vector<params::IParameter*> tileMotionParameters() const;
    // Each of those parameters' final values on a fixed grid (sample k at k / rate), for the ones a route or the
    // timeline moves; the others are their bases. Offline the engine makes it from the analysed song, so every surface
    // -- the drawn ground, the bodies' stance and plan, the crest that throws them -- reads the same music at the
    // same instant on a play and on a seek. Null: the routes' finals are drawn and the bodies plan on the bases.
    using TileMotionSeries = ParamSeries;
    void setTileMotionSeries(std::shared_ptr<const TileMotionSeries> series);
    // Live (no seek, the analysis is real time): the bodies read the live ground -- this frame's finals and live
    // rings, and the last frame's, so a swell's rise reaches the crest a body feels.
    void setTileMotionLive(bool live) { tileMotionLive_ = live; }
    [[nodiscard]] const TileMotionTrack* tileMotion() const { return tileMotion_.get(); }
private:
    std::shared_ptr<const TileMotionSeries> tileMotionSeries_;
    std::shared_ptr<const TileMotionTrack> tileMotion_; // built from the series (and the flight, for rings ahead)
    std::uint64_t tileMotionBuiltKey_ = 0;
    bool tileMotionLive_ = false;
    std::vector<float> tileLivePrevious_; // live: the last frame's lane values (tileMotionParameters order)...
    double tileLivePreviousTime_ = -1.0;  // ...and its instant
    void rebuildTileMotion();
    // the lane a parameter drives (false for the ring trigger and what places a ring)
    [[nodiscard]] bool tileMotionLane(const params::IParameter* q, TileMotionField& field, int& wave) const;
private:
    int attractorSunLight_ = -1;        // ADR-1857: the key light's index in scene_.lights, or -1
    std::vector<std::size_t> attractorChunks_; // ADR-1862: the terrain chunks' indices in scene_.entities
    std::optional<AstralParameters> astralParams_; // its live knobs, while attached
    AstralLiveConductor astralLive_;          // live mode: the song as heard so far
    std::shared_ptr<const AstralSong> astralSong_; // song mode: built once per track
    const analysis::AnalysisTrack* astralSongTrack_ = nullptr; // the track `astralSong_` was built from
    // ADR-1361: the song as the Response controls hear it (`astralSong_` itself at neutral), and what it was heard with.
    std::shared_ptr<const AstralSong> astralHeardSong_;
    spatial::AudioResponse astralHeardResponse_{};
    float astralCollapseLevel_ = 0.0f;        // `astral/collapse` last frame (it fires on the rising edge)
    int astralShot_ = -1;                     // the conductor's shot last frame (a change is a cut)
    std::shared_ptr<const analysis::AnalysisTrack> analysisTrack_; // ADR-1221: see `setAnalysisTrack`
    double analysisDuration_ = 0.0;
    void updateAstral(); // the conductor, for this frame (applyParameters)
    void applyAstralCamera(float& fovDegrees); // the conductor's camera, when it drives
    std::vector<MaterialProgram> materialPrograms_;
    void eraseMaterialProgram(const std::string& name);
    std::vector<MaterialProgramParameters> materialParams_;
    std::size_t ownMaterialCount_ = 0; // this composition's programs come first in scene_.materialPrograms

    // ADR-351: LOD chains built for imported assets, keyed by the asset path and the ladder asked
    // for. A cache with a lifetime longer than a flatten, which this file is otherwise careful not
    // to have -- justified because building the Tree of Life's chains takes 3.4 seconds of pure
    // arithmetic and a flatten runs on every parameter edit. What makes it safe is that the value
    // is a pure function of its key: `buildLodChain` is deterministic and reads nothing but the
    // mesh, and the mesh comes from the registry, which is itself keyed on the path and bumps a
    // version when a file is reloaded -- so the version is in the key too.
    // ADR-351: this asset's LOD chains, built once per (path, version, ladder) and shared.
    [[nodiscard]] std::shared_ptr<const std::vector<MeshLodChain>>
    lodChainsFor(const assets::SceneAsset& asset, const NodeLod& lod, const std::string& owner);

    struct LodCacheKey {
        std::string asset;
        std::uint64_t assetVersion = 0;
        std::string ladder; // the settings, rendered; see `lodLadderKey`
        [[nodiscard]] bool operator<(const LodCacheKey& other) const {
            return std::tie(asset, assetVersion, ladder) <
                   std::tie(other.asset, other.assetVersion, other.ladder);
        }
    };
    std::map<LodCacheKey, std::shared_ptr<const std::vector<MeshLodChain>>> lodCache_;

    // Flattened bookkeeping: per node, the entity index range in scene_ and the rest transforms.
    struct NodeRange {
        std::size_t firstEntity = 0;
        std::size_t entityCount = 0;
        // The node's world transform *as the last flattening used it* -- root fold included, so it
        // is the transform every entity, emitter and light in this range was placed by.
        //
        // Recorded rather than recomputed, and the difference is not bookkeeping. `applyParameters`
        // reads the parameter **finals**, and finals are rebuilt from bases at the top of every
        // frame and then written by routes, reactions and `EntityWorld::applyOffsets` -- so between
        // the reset and the entity pass, `nodeWorldTransform` answers *the position the file was
        // authored with*, not the one anything is drawn at. The director runs in exactly that
        // window. Asking it there cost an afternoon: a wandering cow's `Drawn` placement came out
        // 5.3 m wrong -- the distance it had walked from its authored spot -- while every animal
        // that never left its authored spot looked perfect.
        Transform world;
        bool worldValid = false;
        // ADR-983: the node's own visibility as that flattening used it (it and every ancestor), for
        // `nodeView`: an effect around a hidden owner has nothing to be around.
        bool visible = true;
        std::vector<Transform> restTransforms;       // entity transforms inside the asset
        std::vector<float> restRoughness;
        std::vector<glm::vec3> restBaseColor; // ADR-1044: captured before the node's tint first writes
        // The opacity the asset was built with, captured the first time a node's `opacity`
        // parameter is read rather than pushed alongside `restRoughness` at every one of the six
        // sites that build a range. Lazy because a vector that is silently shorter than
        // `entityCount` is an out-of-bounds write, and six push_backs that must stay in step with
        // each other is the shape of defect this file has the most of.
        std::vector<float> restOpacity;
        std::vector<std::uint8_t> restAlphaMode;
        int particleIndex = -1;                      // index into scene_.particles (Particles kind)
        int proceduralIndex = -1;                    // index into scene_.procedurals (Procedural kind)
        std::size_t proceduralSubCount = 0;          // the asset's other materials, immediately after it
        // A terrain's ecology scatter: one procedural per layer, plus each layer's material subs,
        // emitted in one run. Recorded because otherwise nothing maps them back to the node that
        // owns them -- `nodeForProcedural` resolved 29 of Glowmere Valley 2's 42 procedurals and
        // returned nothing for the other 13, which are every fern, bush, boulder and scattered
        // fungus in the world. A click on one selected nothing at all.
        std::size_t ecologyFirst = 0;
        std::size_t ecologyCount = 0;
        // ADR-905: which of those procedurals belong to which scatter layer -- the layer's index in
        // `ecology.layers`, and its run (part 0 and its material subs) -- so the layer's emission
        // lane reaches every part of it. A layer that placed nothing has no run.
        struct EcologyLayerRun {
            std::size_t layer = 0;
            std::size_t first = 0;
            std::size_t count = 0;
        };
        std::vector<EcologyLayerRun> ecologyLayers;
        int fieldIndex = -1;                         // index into scene_.fields.fields (Field kind)
        std::size_t firstField = 0;                  // Scene kind: the child's fields copied in
        std::size_t fieldCount = 0;
        int splineIndex = -1;                        // index into scene_.splines.splines (Spline kind)
        std::size_t firstSpline = 0;
        std::size_t splineCount = 0;
        int sdfIndex = -1;                           // index into scene_.sdfs (Sdf kind)
        std::size_t firstSdf = 0;
        std::size_t sdfCount = 0;
        // The lights an asset brought in with it (ADR-034 follow-up). Kept as a range with their
        // rest values so a node's `lightIntensity` and `lightColor` can be applied every frame --
        // `rebuild` repopulates `scene_.lights` wholesale, so a value written straight onto a light
        // was discarded at the next rebuild and lights were the one thing in a scene that could not
        // be animated.
        std::size_t firstLight = 0;
        std::size_t lightCount = 0;
        std::vector<float> restLightIntensity;
        std::vector<glm::vec3> restLightColor;
        std::size_t firstMaterial = 0;               // Scene kind: the child's material programs copied in
        std::size_t materialCount = 0;
        std::size_t firstProcedural = 0;             // Scene kind: the child's procedurals copied in
        std::size_t proceduralCount = 0;
        std::size_t firstParticle = 0;               // particle range (Particles and Scene kinds)
        std::size_t particleCount = 0;
        std::size_t firstRig = 0;                    // ADR-086: this node's rigs in scene_.rigs
        std::size_t rigCount = 0;
        std::uint64_t childMeshVersion = 0;          // Scene kind: what was flattened
        std::size_t childEntityCount = 0;
        std::size_t childParticleCount = 0;
    };
    std::vector<NodeRange> ranges_;
    std::uint32_t viewportWidth_ = 1440;   // see setViewport(); the defaults reproduce the
    std::uint32_t viewportHeight_ = 900;   // reference lens terrain LOD was authored against

    params::ParameterSet* params_ = nullptr;
    const params::RunWrites* runWrites_ = nullptr;
    params::Modulator* modulator_ = nullptr;
    std::string prefix_;
    params::Parameter<float>* cameraDistance_ = nullptr;
    params::Parameter<float>* cameraHeight_ = nullptr;
    params::Parameter<float>* cameraOrbitSpeed_ = nullptr;
    // ADR-1123: what the orbit (camera mode 0) circles and looks at -- mix(bounds centre, pivot, weight). Weight 0,
    // the default, is the bounds centre every orbit has always used.
    params::Parameter<glm::vec3>* cameraOrbitPivot_ = nullptr;
    params::Parameter<float>* cameraOrbitPivotWeight_ = nullptr;
    glm::vec3 cameraOrbitPivotSetting_{0.0f};
    float cameraOrbitPivotWeightSetting_ = 0.0f;
    params::Parameter<float>* cameraFov_ = nullptr;
    params::Parameter<float>* cameraNear_ = nullptr; // ADR-1058
    params::Parameter<float>* cameraFar_ = nullptr;  // ADR-1280
    params::Parameter<float>* cameraRoll_ = nullptr; // ADR-1075
    params::Parameter<float>* envIntensity_ = nullptr;
    params::Parameter<float>* envRotation_ = nullptr;
    // env/sky/* (ADR-036)
    params::Parameter<bool>* skyEnabled_ = nullptr;
    params::Parameter<bool>* skyBackground_ = nullptr;
    params::Parameter<glm::vec3>* skyZenith_ = nullptr;
    params::Parameter<glm::vec3>* skyHorizon_ = nullptr;
    params::Parameter<glm::vec3>* skyGround_ = nullptr;
    params::Parameter<glm::vec3>* skySunColor_ = nullptr;
    params::Parameter<float>* skyHaze_ = nullptr;
    params::Parameter<float>* skySunIntensity_ = nullptr;
    params::Parameter<float>* skySunSize_ = nullptr;
    params::Parameter<float>* skySunGlow_ = nullptr;
    params::Parameter<float>* skyIntensity_ = nullptr;
    params::Parameter<float>* brightness_ = nullptr;
    params::Parameter<float>* gridIntensity_ = nullptr;
    params::Parameter<float>* rootScale_ = nullptr;
    params::Parameter<float>* rootRotationSpeed_ = nullptr;
    params::Parameter<float>* rootImpulse_ = nullptr;
    float rootAngle_ = 0.0f;
};

// ---- a project's record of the nodes its session added to, and removed from, its scene ----------
//
// ADR-330, and it is ADR-207 / ADR-230 / ADR-276's family a fourth time. A project whose scene came
// from a file saves that scene **by reference** -- `assets.scene.path` plus a hash of bytes already
// on disk -- so an object deleted in the world editor lived in the window the person was looking at
// and in no document any render reads. Measured on the owner's own project: 80 nodes, 79 after a
// delete, **80 again after a save and a reload**.
//
// The record is a *difference* against the scene file rather than a copy of the live list, and the
// difference is taken **by name**:
//
//  * By name, because a node's numbers are already the project's `parameters` block -- ADR-271's
//    boundary -- and a second copy of a moved node's position would be a second answer to one
//    question. What the project owes is the *set*: which objects there are.
//  * A difference rather than a copy, because a copy makes the scene file dead for the project that
//    holds it: the next correction anybody makes to a shared scene would never reach it again. It
//    is also what makes "added, then deleted" write nothing at all, rather than eighty nodes that
//    happen to match.
//
// `removed` is what makes it work at all, and it is the half that has no natural home: a removal is
// a negative fact, so there is no node left to carry it and the only thing that can record it is
// the absence, measured against the file.

// The record, or null when the session's node set is the scene file's. Null rather than an empty
// object, so a project nobody edited is byte-stable through a save -- the control that makes the
// positive arms mean something (ADR-182).
//
// `liveNodes` is `Composition::toJson()["nodes"]`: the same serialisation a scene file gets, so an
// added node is written exactly as an authored one -- and graph-installed nodes are already left
// out of it, because the graph re-emits them on load and recording them would double them.
[[nodiscard]] nlohmann::json nodeEditsAgainst(const nlohmann::json& liveNodes, const nlohmann::json& sceneDoc);

// Null when the session's authored lights are the scene file's, so a project nobody edited stays
// byte-stable through a save (ADR-182's control). Otherwise the whole live list, which is the shape
// `effects` and `heroes` use -- most of a light's fields are not parameters, so there is no
// by-name difference to record the way `nodeEditsAgainst` can. Pure, so it is testable without an
// engine; the converters it needs stay file-local.
// Parses a `"lights"` array -- a scene file's or a project's -- into the list `setAuthoredLights`
// takes. The whole block is refused on a bad member rather than the member skipped, for the reason
// the heroes loader gives: a light that quietly failed to load looks exactly like a light nobody
// authored.
[[nodiscard]] Result<std::vector<Composition::AuthoredLight>> authoredLightsFromJson(
    const nlohmann::json& array, std::string_view where);

[[nodiscard]] nlohmann::json authoredLightsAgainst(const nlohmann::json& liveLights,
                                                   const nlohmann::json& sceneDoc);

// Splices the record into a scene document before it is parsed. A null or empty record is a no-op.
//
// Before the parse, rather than onto the composition afterwards, for one reason worth its ten
// lines: the composition the engine ends up with is then *exactly* the one the parser would build
// from a scene file with those edits made. One code path for bringing a node into being, with its
// parent, its nested scene and its asset resolved against the scene's own folder. A second
// construction path for "the nodes that came from the project" would be a second set of rules to
// keep in step with a five-hundred-line parser.
//
// A removal reproduces `Composition::detachNode` rather than merely dropping the entry: a child of
// a removed node keeps its local transform under the grandparent. That is the editor's own
// semantics, and a reload that orphaned the child instead would move it.
void applyNodeEdits(nlohmann::json& sceneDoc, const nlohmann::json& edits);

} // namespace avgen::scene
