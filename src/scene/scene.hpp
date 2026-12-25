#pragma once

// The scene data model (ADR-004): value types in scene_types.hpp; this header adds the
// particle, post and procedural components and the Scene container.

#include "contact/press.hpp"
#include "scene/contact_answers.hpp"
#include "scene/detail_limits.hpp"
#include "scene/animation.hpp"
#include "scene/particles.hpp"
#include "scene/post_settings.hpp"
#include "scene/temporal_settings.hpp"
#include "scene/astral_forge.hpp"
#include "scene/attractor_world.hpp"
#include "scene/corruption.hpp"
#include "scene/mesh_wire.hpp"
#include "scene/composition_data.hpp"
#include "scene/light_rig.hpp"
#include "scene/procedural.hpp"
#include "scene/clouds.hpp"
#include "scene/ecosystem.hpp"
#include "scene/material_program.hpp"
#include "scene/sdf_object.hpp"
#include "scene/water_surface.hpp"
#include "spatial/field.hpp"
#include "spatial/spline.hpp"
#include "world/atmospherics.hpp"
#include "world/effects/distortion_frame.hpp"
#include "world/effects/world_pulse.hpp"
#include "world/effects/entity_fx.hpp"
#include "world/terrain_height.hpp"
#include "world/wave_effect.hpp"
#include "world/effects/ribbon_frame.hpp"
#include "world/effects/shell_frame.hpp"
#include "world/effects/star_field.hpp"
#include "scene/scene_types.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

namespace avgen::scene {

// ---- scene identity ------------------------------------------------------------------------
//
// A process-unique number minted per Scene. The renderer's upload caches key on it (see
// SceneRenderer::uploadMeshes): they ask "is this the same scene, still at the same version?", and
// before this existed they asked it with the Scene's *address* and its version alone. Two scenes
// are never alive at one address, but they are very easily alive at it one after the other -- and
// every fresh Scene starts its meshVersion at the same value, so a new world at a recycled address
// with the same number of meshes was indistinguishable from the old one and kept the old one's
// vertex buffers.
//
// The version counters say *when* a scene changed. This says *which* scene it is, and the two must
// not be confused: a version bump is an edit, a new identity is a different scene. Copying a Scene
// carries the identity with it -- a copy IS that scene's content -- and the address check is what
// separates two live copies; `Scene::clear()` mints a fresh one, because a Scene emptied and
// refilled is a different scene wearing the same object.
[[nodiscard]] std::uint64_t mintSceneIdentity() noexcept;

// ---- scene ---------------------------------------------------------------------------------

// Material-program names that something in the scene references and the scene does not carry
// (ADR-176's dangling-name rule, adopted from the Tree of Life's emission-ownership work).
//
// The failure this exists to catch is silent by construction: `MaterialProgramTable::slotOf` returns
// -1 for a name it does not have, the program is skipped, and the surface renders with its *authored*
// material as though nothing were wrong. A material that was supposed to write emission simply does
// not, and the only way to find out is to look at a render and notice the colour is the one you
// typed rather than the one the program would have produced.
//
// Returned sorted and deduplicated, so a caller can log it or a test can assert on it.
//
// **This catches a name that does not resolve. It does not catch a name that resolves to nothing
// anybody draws with** -- and that is a sharper failure, because every check passes. A material
// program can be carried by the scene, bound by a modulation route, and named by no surface at all:
// the route binds, modulates a real program, and reaches nothing. Glowmere Valley 2 shipped one for
// two phases (`audio.bass -> material/paintedCrown/emissionIntensity`, after the heroes moved to
// their own cap program). **Resolving is not the same as reaching anything**, and the only way to see
// the second case is to ask which programs a surface actually names, which is a question about the
// scene rather than about the reference.
[[nodiscard]] std::vector<std::string> danglingMaterialPrograms(const Scene& scene);

struct Scene {
    Camera camera;                      // the active camera
    std::vector<Camera> cameras;        // imported cameras (the first becomes active on import)
    std::vector<PunctualLight> lights;
    Environment environment;
    std::vector<MeshData> meshes;
    std::vector<TextureData> textures;
    std::vector<Entity> entities;
    std::vector<ParticleSystem> particles;
    std::vector<ProceduralGeometry> procedurals; // ADR-023; evaluated by rendering::ProceduralRenderer
    spatial::FieldSet fields;                    // ADR-025; sampled by effectors, deformers, particles, materials
    CompositionData composition;                 // ADR-038; what the frame is about
    spatial::SplineSet splines;                  // ADR-026; distributions, path deformers, camera, emitters
    std::vector<SdfObject> sdfs;                 // ADR-027; rendering::SdfRenderer / meshed entities
    Ecosystem ecosystem;                         // ADR-1200; rendering::EcosystemRenderer (the first Environment)
    AstralForge astral;                          // ADR-1221; rendering::AstralRenderer (the second Environment)
    Clouds clouds;                           // ADR-1289; rendering::CloudRenderer (the third Environment)
    AttractorWorldBlock attractorWorld;      // ADR-1850 (drawn as engine geometry since ADR-1857/1861)
    MeshWire meshWire;                       // ADR-1862; rendering::MeshWireRenderer, pass 1's blended section
    Corruption corruption;                   // ADR-1873; the entity vertex stage and shading, the mesh wire
    // ADR-1879: a portal view -- another world, drawn from its own (virtual) camera by the renderer's portal renderer
    // and composited where the camera's ray meets the corruption's opening (or over the whole frame once crossed).
    // `world` is owned by the composition that owns this scene; null is no portal.
    struct PortalView {
        const Scene* world = nullptr;
        bool crossed = false;
        [[nodiscard]] bool active() const { return world != nullptr; }
    } portal;
    // Gate C 2: this scene seen as a portal's destination through an exit in its own geometry (a canyon wall): the
    // plane n.p + w = 0 and everything behind it (n.p + w < 0, the rock the exit is cut into) is not drawn by the
    // camera's passes -- the camera behind the wall sees out through the opening. Shadows keep it. Zero = none.
    glm::vec4 portalClip{0.0f};
    std::vector<MaterialProgram> materialPrograms; // ADR-030; referenced by Material::program
    // ADR-1642: the images the programs' texture ops read, decoded, one entry per (resolved path, colour space). Filled
    // by the composition from each program's `textures`; the renderer lays them into one array per colour space.
    std::vector<ProgramTexture> programTextures;
    std::uint64_t programTextureVersion = 0; // a digest of the table's keys: changes when an image is added or dropped
    // ADR-099: the water surfaces of this scene, one per distinct look. An entity drawn with
    // MeshStyle::Water finds its settings by the material-program name it carries, which is how a
    // water surface reaches rendering::WaterRenderer without an index on every Entity in a world.
    std::vector<WaterSurface> waters;
    // ADR-715: the terrain's height, baked once when the terrain was built and placed under its
    // node's transform. What a ground-following fog layer (`Environment::fogGroundFollow`) measures
    // its altitude from, on the GPU, without asking the CPU per frame. Invalid in a scene with no
    // terrain, and then the layer is the flat plane it always was. The field is shared, so copying
    // a Scene copies a pointer, and the renderer re-uploads only when the field's hash moves.
    world::TerrainGround terrainGround;
    // ADR-086: the skinned characters. An Entity names one through Entity::rig; scene::updateRigs
    // advances them from the controller's update, never from the renderer.
    std::vector<SkinnedRig> rigs;
    // ADR-186: the distance-based reductions in force for this frame. All on is live playback and
    // is the default; an offline render lifts them. Not serialised -- policy, not content.
    DetailLimits detailLimits{};
    PostSettings post;                // built-in post-processing (copied in by the Engine)
    TemporalSettings temporal;        // ADR-410: frame echo and the rest of the temporal family
    // ADR-702: the effects' RENDER CONTRIBUTIONS for this frame, one block per render stage that has
    // an integrator, already evaluated and packed by the Engine from the scene's one effect list.
    // The renderer copies them and executes its stages in frame order; it never evaluates an
    // effect, because resolving a source to a world position needs the hero table and the
    // director's cut, neither of which a renderer has any business knowing about. Not serialised --
    // the authored effects live on the Composition.
    //
    //   `waves`        RenderStage::Material   -- ADR-207's surface term, in the lit pass
    //   `atmospherics` RenderStage::Sky        -- comets and auroras, at the far plane
    //                  RenderStage::Volumetric -- placed media (`atmospherics.media`), in the march
    world::WaveFrame waves;
    world::AtmosphericFrame atmospherics;
    //   `distortion`   RenderStage::ScreenSpace -- DF proxies (Space Warp), resolved after the
    //                  volumetric composite; `count == 0` touches nothing (ADR-703)
    world::DistortionFrame distortion;
    //   `pulses`       ADR-2124: a Shockwave's fronts through the world -- read by the vertex stages, the
    //                  surface shading and the cloud march (`count == 0` changes nothing)
    world::PulseFrame pulses;
    //   `presses`      ADR-3235: what bodies press aside now, and what they did a frame ago -- drawn into the contact
    //                  map, which the plants' vertex stages read (both empty changes nothing)
    struct Presses {
        std::vector<contact::Press> now;
        std::vector<contact::Press> before;
        [[nodiscard]] bool any() const { return !now.empty() || !before.empty(); }
    } presses;
    //   `answers`      ADR-3238: what the scene's rules make of its contacts, to be drawn (empty changes nothing)
    ContactAnswers answers;
    //   `entityFx`     RenderStage::Material   -- ADR-703's per-entity lanes (FXL): Glow, Pulse, Bloom
    //                  Source; `entityFx.lights` is LIGHTMOD's pool (a Glow's spill light)
    world::EntityFxFrame entityFx;
    //   `ribbons`      RenderStage::Particles  -- ADR-703's camera-facing strips (a Trail), drawn in
    //                  pass 1's blended section; empty means no draw at all
    world::RibbonFrame ribbons;
    //   `stars`        RenderStage::Sky        -- Wave 2's star field (Stars), read by the background
    //                  pass in place of its fixed stars; `on == false` is the fixed field.
    world::StarField stars;
    //   `shells`       RenderStage::Particles  -- Wave 3's analytic proxy shells (Plasma, Energy Shield,
    //                  Force Field), drawn in pass 1's blended section; empty means no draw at all.
    //                  A plasma's core light is in `entityFx.lights`, LIGHTMOD's one pool.
    world::ShellFrame shells;
    // ADR-351: coarser rungs for the meshes that have them, by MeshId. Sparse and unordered -- a
    // scene with no LOD carries an empty vector, which is every scene that does not ask for it.
    // LOD0 is never in here; see MeshLodChain.
    std::vector<MeshLodChain> meshLods;
    std::uint64_t meshVersion = 0;    // incremented when meshes change (renderer re-uploads)
    std::uint64_t textureVersion = 0; // incremented when textures change
    // Who this scene is, as distinct from where it lives (see mintSceneIdentity above). Never 0:
    // that is the "no scene yet" value a cache starts at.
    std::uint64_t identity = mintSceneIdentity();

    MeshId addMesh(MeshData mesh);
    // A mesh's world-space-agnostic bounds, computed once per `meshVersion`. MeshData::bounds()
    // scans every vertex, and bounds() below is called every frame by the renderer to size the
    // shadow cascades; before terrain that was a handful of meshes and now it is a world's worth,
    // so the answer is cached against the version that already says when meshes changed.
    [[nodiscard]] const std::pair<glm::vec3, glm::vec3>& meshBounds(MeshId mesh) const;
    // ADR-1806: `MeshData::valid()` -- every index below the vertex count -- cached in the same table, because
    // `bounds()` below asks it of every lit entity every frame and it walks every index (5 ms of CPU a frame at
    // 8 M triangles). Out of range is false, exactly as `meshes[mesh].valid()` would refuse to be asked.
    [[nodiscard]] bool meshValid(MeshId mesh) const;
    // How many times that table has been rebuilt. Exposed for the same reason
    // `MeshMetricsCache::rebuilds()` is -- so a test can assert that a cache asked the same question
    // a hundred times answers it once -- and added after a caller that had the Scene in hand called
    // `MeshData::bounds()` instead and cost the Tree of Life 90 ms a frame. A timing test would have
    // caught that only on a quiet machine; a rebuild count catches it anywhere.
    [[nodiscard]] std::uint64_t meshBoundsRebuilds() const { return meshBoundsRebuilds_; }
    // ADR-1082: a skinned mesh's box in the rig's current pose (model space, unpadded), computed
    // once per pose rather than once per caller. The camera cull, the renderer's diagnostic and
    // anything else that asks within a frame used to skin the mesh again each time (up to four
    // times per character per frame, about 3 ms of Glowmere's CPU frame).
    //
    // ADR-2136: the box is no longer the per-vertex skin. It is built from one box per joint: at
    // the first ask (and again after a mesh edit) every vertex a joint weights goes into that
    // joint's box, held in the joint's own bind frame; per pose, each joint's box is carried by its
    // palette matrix and the boxes are unioned. A skinned vertex is a weighted average of its
    // joints' transforms of it, each of which lies in that joint's carried box, so the average lies
    // in the union's box: the result is never smaller than `skinnedVertexBounds` (tested over every
    // clip of the aliens, farm animals and a musician, plus random poses), and it is padded by a few
    // float ulps so rounding cannot make it so. It is looser (measured in ADR-2136). Neon Dreams'
    // ~2,000 skinned entities of up to 11.5k vertices cost 44 ms a frame to skin; this is a box per
    // influencing joint.
    //
    // The cache is keyed by (rig, mesh) and is valid while the mesh is at the same `meshVersion`
    // and the palette holds the same matrices. The palette is compared by content, not by
    // `SkinnedRig::paletteVersion` alone: `hold()` bumps the version without changing the pose (so
    // a rate-limited character would recompute for nothing), and a rig rebuilt in place starts its
    // count again, so an equal version is not proof of an equal pose. Comparing a few dozen
    // matrices is a few hundred nanoseconds; skinning the mesh is thousands of vertices times four
    // influences. `std::nullopt` when the rig has no palette or no vertex is weighted (the bind box
    // is the answer then, as before).
    struct PosedBox {
        glm::vec3 min{0.0f};
        glm::vec3 max{0.0f};
    };
    [[nodiscard]] std::optional<PosedBox> posedMeshBounds(MeshId mesh, RigId rig) const;
    // How many times the posed box was actually computed (cache misses). For the same reason as
    // `meshBoundsRebuilds`: a count catches a regression on a loaded machine where a timing cannot.
    [[nodiscard]] std::uint64_t posedBoundsComputes() const { return posedBoundsComputes_; }
    // ADR-2136: how many times a mesh's per-joint boxes were built (once per mesh, again after an
    // edit) -- the vertex scan that used to run per pose, counted so it cannot quietly return there.
    [[nodiscard]] std::uint64_t jointBoxBuilds() const { return jointBoxBuilds_; }
    TextureId addTexture(TextureData texture);
    Entity& addEntity(std::string name, MeshId mesh);
    PunctualLight& addLight(PunctualLight light);
    // World-space bounds over visible lit entities (their mesh bounds transformed by their matrix).
    [[nodiscard]] std::pair<glm::vec3, glm::vec3> bounds() const;
    void clear();

private:
    // ADR-1806: one entry per mesh -- its bounds, its index validity, and the fingerprint they were computed from. The
    // table is rebuilt when `meshVersion` moves (the contract every mesh edit already keeps for the renderer's
    // upload); each lookup also re-checks the entry's fingerprint (counts and data pointers), so a mesh resized,
    // reallocated or replaced without a version bump is recomputed rather than answered stale.
    struct MeshCacheEntry {
        std::pair<glm::vec3, glm::vec3> bounds{glm::vec3(0.0f), glm::vec3(0.0f)};
        bool valid = false;
        std::size_t vertexCount = 0;
        std::size_t indexCount = 0;
        const void* vertexData = nullptr;
        const void* indexData = nullptr;
    };
    const MeshCacheEntry& meshCacheEntry(MeshId mesh) const; // mesh < meshes.size()
    mutable std::vector<MeshCacheEntry> meshBoundsCache_;
    mutable std::uint64_t meshBoundsVersion_ = ~0ULL;
    mutable std::uint64_t meshBoundsRebuilds_ = 0;
    struct PosedBoundsEntry {
        std::uint64_t meshVersion = ~0ULL;
        std::vector<glm::mat4> palette;
        std::optional<PosedBox> box;
    };
    mutable std::unordered_map<std::uint64_t, PosedBoundsEntry> posedBoundsCache_; // ADR-1082
    mutable std::uint64_t posedBoundsComputes_ = 0;
    // ADR-2136: one mesh's per-joint boxes. Each box is held in `frame` (the inverse of the joint's
    // inverse bind, so the box hugs the bone at rest): it bounds `inverse(frame) * v` over the joint's
    // vertices, with `centre` already carried back to model space by `frame`. Posed, the box is
    // carried by `palette[joint] * frame`. That is right whatever `frame` is -- `palette * frame *
    // inverse(frame) * v` is `palette * v` -- so a frame taken from the first rig that asks is right
    // for every rig that draws the mesh; only the tightness depends on it.
    struct JointBox {
        std::uint32_t joint = 0; // palette index
        glm::mat3 frame{1.0f};
        glm::vec3 centre{0.0f}; // bind model space
        glm::vec3 half{0.0f};   // half extents, in `frame`
        // The same vertices' box in bind model space. Carried by the palette alone it is a second
        // box that holds them; the two are intersected, which beats either on a bone at a diagonal.
        glm::vec3 modelCentre{0.0f};
        glm::vec3 modelHalf{0.0f};
    };
    struct JointBoxTable {
        std::uint64_t meshVersion = ~0ULL;
        std::size_t vertexCount = 0;
        std::size_t skinCount = 0;
        const void* vertexData = nullptr;
        const void* skinData = nullptr;
        std::vector<JointBox> boxes;
    };
    const JointBoxTable& jointBoxes(MeshId mesh, const SkinnedRig& rig) const;
    mutable std::vector<JointBoxTable> jointBoxCache_;
    mutable std::uint64_t jointBoxBuilds_ = 0;
};

// ADR-2136: the exact posed box -- every vertex skinned by its weighted joints, the arithmetic the
// skinning shader does. What `posedMeshBounds` computed per pose before ADR-2136; kept as the
// reference the cheap box is tested against. `std::nullopt` when no vertex is weighted.
[[nodiscard]] std::optional<Scene::PosedBox> skinnedVertexBounds(const MeshData& mesh,
                                                                 std::span<const glm::mat4> palette);

// ---- culling bounds (ADR-046 culling, renderer forensics Phase 5.1) ----------------------------
//
// The world-space box the camera cull tests an entity against. Extracted from `Composition` because
// it was written out twice there -- once for EntityWorld-driven characters and once for authored
// mesh nodes -- and because the property it has to satisfy is not one a composition test can reach:
// *a posed skeleton may reach outside its bind-pose bounds, and the box must still contain it.*
//
// A bind pose is usually the widest a character gets (a T-pose has the arms out), so for most rigs
// bind-pose bounds are conservative and the distinction is invisible. It is a reach, a jump or a
// swing -- a pose that extends past bind -- where using the wrong one makes a limb disappear at a
// frustum edge, and that is what `tests/unit/test_skeleton.cpp` exercises.
//
// `padFraction` and `padAbsolute` are the conservative residual: interpolation between palette
// updates and numerical edge cases can put a vertex slightly outside the box computed from the
// palette this frame.
struct CullBounds {
    glm::vec3 min{0.0f};
    glm::vec3 max{0.0f};
    bool posed = false; // the palette was used; false means the mesh's own bind-pose bounds
};

[[nodiscard]] CullBounds entityCullBounds(const Scene& scene, const Entity& entity,
                                          float padFraction = 0.25f, float padAbsolute = 0.25f);

} // namespace avgen::scene
