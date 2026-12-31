#include "rendering/procedural_renderer.hpp"
#include "gpu/frame_input_hash.hpp"

#include "gpu/pipeline_compile.hpp"
#include "gpu/resource_stats.hpp"
#include "rendering/optics_pack.hpp"
#include "rendering/toon_pack.hpp"
#include "scene/wire_edges.hpp"

#include "rendering/face_culling.hpp"
#include "rendering/field_uniforms.hpp"
#include "scene/material_compiler.hpp"
#include "rendering/scene_renderer.hpp" // ObjectUniforms (the shared object slot layout)
#include "rendering/scene_targets.hpp"  // the five colour targets of the scene pass (ADR-035)
#include "rendering/spline_buffers.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "spatial/vegetation_sim.hpp"

#include <glm/gtc/matrix_inverse.hpp>

#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <thread>
#include <set>
#include <vector>
#include <limits>
#include <array>
#include <string_view>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>

namespace avgen::rendering {

namespace {
// The measurement arm for keeping the on-demand pipelines alive past their renderer (AVGEN_NO_PIPELINE_RETAIN=1): each
// renderer then makes its own, as it did before the keeping.
void retainOnDemand(const wgpu::Device& device, const wgpu::RenderPipeline& pipeline) {
    static const bool off = std::getenv("AVGEN_NO_PIPELINE_RETAIN") != nullptr;
    if (!off) {
        gpu::retainPipeline(device, pipeline);
    }
}
} // namespace

namespace {

// ADR-2101: 1024 (was 256). A kit-built town is many multi-material assets, and every material part is an object:
// Neon Dreams' Mooring flattens to about 600. Each slot is one 256-byte dynamic offset, so the buffers grow, not a binding.
constexpr std::uint32_t kMaxProceduralObjects = 2048; // ADR-2112 (Neon Dreams it9: 952+ parts before the per-formation split)
constexpr std::uint32_t kDraftCityMinTriangles = 240; // ADR-2421: a mesh smaller than this keeps its level 0 in Draft
// ADR-287: the shadow caster list's indirect-args and stats slots live in the same two buffers as
// the camera list's, offset by this. One buffer rather than two, because ADR-051 measured the cost
// per distinct indirect buffer a pass reads and this frame reads one in five passes; the slot is an
// offset and costs nothing per draw.
constexpr std::uint32_t kShadowSlotBase = kMaxProceduralObjects;
constexpr std::uint32_t kCullSlots = kMaxProceduralObjects * 2;
constexpr std::uint32_t kObjectStride = SceneRenderer::kObjectStride; // dynamic-offset alignment
constexpr std::uint32_t kInstanceStride = sizeof(scene::InstanceRecord); // 96
constexpr std::uint64_t kMirroredKey = 0x3365336533653365ull; // ADR-3365: a mirrored mesh's place in the mesh cache
constexpr std::uint32_t kStrandWorkgroup = 64;      // fiber_strands.wgsl cs_fiber_strands (ADR-1181)
// ADR-1181: the strand pass parameters (shaders/fiber_strands.wgsl `StrandParams`, 224 bytes).
struct FiberStrandUniforms {
    glm::mat4 model;
    glm::uvec4 info;           // x = record count, y = points per fiber, z = pulls
    glm::vec4 shape;           // x = segment length at scale 1
    glm::vec4 pulls[scene::kMaxDeformers]; // x = field slot, y = steering, z = stiffness, w = tension
};
static_assert(sizeof(FiberStrandUniforms) == 64 + 32 + 16 * scene::kMaxDeformers);
constexpr std::uint32_t kEffectorWorkgroup = 64;     // points.wgsl cs_effectors
constexpr std::uint32_t kCullWorkgroup = 64;        // cull.wgsl cs_cull_classify
constexpr std::uint32_t kCullScanBlock = 1024;      // cull.wgsl kScanBlock (256 threads x 4 elements)
constexpr std::uint32_t kCullStatsStride = 8;       // u32 per object slot in the shared stats buffer
constexpr std::uint32_t kIndirectStride = 20;       // drawIndexedIndirect args: five u32
static_assert(scene::kMaxLodLevels == 4, "shaders/cull.wgsl hardcodes kMaxLodLevels to stride the shared indirect buffer");
// Per-level slot in the object's deformer/time buffer. Uniform bind-group offsets must be a
// multiple of 256, so the 672-byte ProceduralUniforms is padded out to 768.
constexpr std::uint32_t kDeformerSlotStride = ((sizeof(ProceduralUniforms) + 255) / 256) * 256;
// Elements per level in the visible list. Storage bind-group offsets must also be 256-byte
// aligned, so each level's slice is a whole number of 64 u32 blocks.
constexpr std::uint32_t kVisibleAlign = 64;
static_assert(kInstanceStride == 96);
static_assert(kMaxShadowCullViews == kMaxShadowViews,
              "the cull pass tests every shadow view the atlas can hold; shaders/cull.wgsl "
              "kMaxShadowCullViews sizes the array");
static_assert(sizeof(ObjectUniforms) <= kObjectStride);
static_assert(kDeformerSlotStride % 256 == 0);

std::uint32_t alignUp(std::uint32_t value, std::uint32_t multiple) {
    return ((value + multiple - 1) / multiple) * multiple;
}

struct VertexLayoutStorage {
    std::array<wgpu::VertexAttribute, 3> attributes{};
    wgpu::VertexBufferLayout layout{};
    VertexLayoutStorage() {
        attributes[0].format = wgpu::VertexFormat::Float32x3;
        attributes[0].offset = offsetof(scene::Vertex, position);
        attributes[0].shaderLocation = 0;
        attributes[1].format = wgpu::VertexFormat::Float32x3;
        attributes[1].offset = offsetof(scene::Vertex, normal);
        attributes[1].shaderLocation = 1;
        attributes[2].format = wgpu::VertexFormat::Float32x2;
        attributes[2].offset = offsetof(scene::Vertex, uv);
        attributes[2].shaderLocation = 2;
        layout.arrayStride = sizeof(scene::Vertex);
        layout.stepMode = wgpu::VertexStepMode::Vertex;
        layout.attributeCount = attributes.size();
        layout.attributes = attributes.data();
    }
};
static_assert(sizeof(scene::Vertex) == 32);

glm::vec3 safeNormalize(glm::vec3 v, glm::vec3 fallback) {
    const float len2 = glm::dot(v, v);
    return len2 > 1e-12f ? v / std::sqrt(len2) : fallback;
}

// The scene's material program called `name`, or null. The GPU table holds the first eight (see
// MaterialPrograms), and a program past them never runs; asking about one is harmless, because the
// question asked of it (ADR-904's chroma.w) only matters where the program does run.
const scene::MaterialProgram* programNamed(const scene::Scene& scene, const std::string& name) {
    if (name.empty()) {
        return nullptr;
    }
    for (const scene::MaterialProgram& program : scene.materialPrograms) {
        if (program.name == name) {
            return &program;
        }
    }
    return nullptr;
}

// Packs one scene deformer into its uniform slot (see procedural.wgsl DeformerUniform).
// `fieldSlot` is the resolved slot of a Field deformer's field (-1 = unbound: the slot is
// disabled so the shader skips it); `splineSlot` and `pathScale` are the resolved spline slot
// and final scale of a Path deformer (unbound or world-space Path deformers are disabled).
DeformerUniform packDeformer(const scene::Deformer& d, int fieldSlot, int splineSlot, float pathScale) {
    DeformerUniform u{};
    if (!d.enabled || ((d.kind == scene::DeformerKind::Field || d.kind == scene::DeformerKind::Streamline) && fieldSlot < 0) ||
        (d.kind == scene::DeformerKind::Path && (splineSlot < 0 || d.space == scene::DeformSpace::World))) {
        u.axisKind = glm::vec4(0.0f, 1.0f, 0.0f, -1.0f);
        return u;
    }
    // ADR-1672: the world flag is 16 (it was 8, which the ninth kind, Hinge, would have collided with)
    const float code = static_cast<float>(d.kind) + (d.space == scene::DeformSpace::World ? 16.0f : 0.0f);
    u.axisKind = glm::vec4(safeNormalize(d.axis, glm::vec3(0.0f, 1.0f, 0.0f)), code);
    u.centerAmount = glm::vec4(d.center, d.amount);
    const float freqOrScale = d.kind == scene::DeformerKind::Sine ? d.frequency : d.scale;
    u.params = glm::vec4(freqOrScale, d.speed, d.phase, std::max(d.falloff, 0.0f));
    glm::vec3 extra{0.0f};
    switch (d.kind) {
    case scene::DeformerKind::Bend:
    case scene::DeformerKind::Sine:
        extra = d.displacementAxis;
        break;
    case scene::DeformerKind::Noise:
        extra = d.axisMask;
        break;
    case scene::DeformerKind::Field:
        u.params = glm::vec4(static_cast<float>(fieldSlot), d.alongNormal ? 1.0f : 0.0f, 0.0f, 0.0f);
        break;
    case scene::DeformerKind::Path:
        u.params = glm::vec4(static_cast<float>(splineSlot), pathScale, d.pathOffset, d.pathRoll);
        break;
    case scene::DeformerKind::Streamline:
        // ADR-1181: x = field slot, w = stiffness (the arc length over which the steering ramps in).
        u.params = glm::vec4(static_cast<float>(fieldSlot), 0.0f, 0.0f, std::max(d.falloff, 0.0f));
        extra = glm::vec3(std::max(d.tension, 0.0f), 0.0f, 0.0f); // x = tension
        break;
    case scene::DeformerKind::Twist:
    case scene::DeformerKind::Displacement:
        break;
    case scene::DeformerKind::Blocks:
        // ADR-1674: x = cells per metre (height), y = the width ratio, z = the epoch with the seed folded in (phase +
        // seed x 4096: its whole part is what the hash reads), w = the share; extra.xyz = the displacement axis, w = the
        // still band's ramp distance (speed) as a plain float
        u.params = glm::vec4(d.frequency, d.scale, d.phase + static_cast<float>(d.seed) * 4096.0f,
                             std::max(d.falloff, 0.0f));
        u.extra = glm::vec4(d.displacementAxis, std::max(d.speed, 0.0f));
        return u;
    case scene::DeformerKind::Hinge:
        // ADR-1672: x = the mask's half-width along the axis (frequency), w = its radius (falloff); extra.xyz =
        // forward, extra.w = the mask centre's offset along up (scale) as a plain float, not seed bits
        u.params = glm::vec4(d.frequency, d.speed, d.phase, std::max(d.falloff, 0.0f));
        // ... and the purse (tension) as the forward vector's length past 1 (the shader normalises forward anyway).
        // A purse of 0 sends the vector unchanged, so a deformer without one packs exactly as before.
        if (d.tension > 0.0f && glm::length(d.displacementAxis) > 1e-6f) {
            u.extra = glm::vec4(glm::normalize(d.displacementAxis) * (1.0f + d.tension), d.scale);
        } else {
            u.extra = glm::vec4(d.displacementAxis, d.scale);
        }
        return u;
    }
    u.extra = glm::vec4(extra, std::bit_cast<float>(d.seed));
    return u;
}

// The rotation-only part of a matrix (normalised columns; scale sign kept).
glm::mat3 rotationOf(const glm::mat4& m) {
    glm::mat3 r(1.0f);
    for (int c = 0; c < 3; ++c) {
        r[c] = safeNormalize(glm::vec3(m[c]), glm::vec3(c == 0 ? 1.0f : 0.0f, c == 1 ? 1.0f : 0.0f, c == 2 ? 1.0f : 0.0f));
    }
    return r;
}

// ADR-2237: the vertex-stage constant that selects the plain-mesh variant (procedural.wgsl PROC_DEFORMERS).
wgpu::ConstantEntry plainVertexConstant() {
    wgpu::ConstantEntry e{};
    e.key = "PROC_DEFORMERS";
    e.value = 0.0;
    return e;
}

// ADR-2510: the Draft city's batch. A member's source matrices (shaders/procedural_batch.wgsl `BatchMember`).
struct BatchMemberGpu {
    glm::mat4 source{1.0f};
    glm::mat4 sourceNormal{1.0f};
};
static_assert(sizeof(BatchMemberGpu) == 128);
constexpr std::uint32_t kBatchProcVariants = 16; // distinct per-draw uniform blocks a frame's batch draws may need
// `AVGEN_DRAFT_CITY_BATCH_OFF`: the batch off, for A/B timing (docs/help/reference-command-line.md).
bool draftCityBatchDisabled() {
    static const bool off = [] {
        const char* e = std::getenv("AVGEN_DRAFT_CITY_BATCH_OFF");
        return e != nullptr && *e != '\0' && std::string_view(e) != "0";
    }();
    return off;
}
// The batch pipelines' module: procedural.wgsl (or its compiled-materials splice, includes resolved) with the object
// uniform made a private copy the batch entries fill per record, `fs_proc_unlit` made callable, and
// procedural_batch.wgsl appended. Empty when a marker is missing (the batch then stays off and says so once).
std::string batchModuleSource(std::string source, const std::string& batch) {
    static constexpr std::string_view kObjectDecl = "@group(1) @binding(0) var<uniform> object: ObjectUniforms;";
    static constexpr std::string_view kUnlitEntry =
        "@fragment\nfn fs_proc_unlit(in: ProcVertexOut, @builtin(front_facing) frontFacing: bool)";
    const auto a = source.find(kObjectDecl);
    const auto b = source.find(kUnlitEntry);
    if (a == std::string::npos || b == std::string::npos || batch.empty()) {
        return {};
    }
    source.replace(b, kUnlitEntry.size(), "fn procShadeUnlitBatch(in: ProcVertexOut, frontFacing: bool)");
    source.replace(source.find(kObjectDecl), kObjectDecl.size(), "var<private> object: ObjectUniforms;");
    // `object` is now read from a flat varying (the batch slot), so the uniformity analysis
    // calls every textureSample under an `if (object...)` non-uniform. The slot is constant
    // across a primitive, so the derivatives a quad takes are well defined; the directive
    // only quiets the analysis, and only in this module. Directives must precede every
    // declaration, hence the front (the procedural sources carry no directives of their own).
    return "diagnostic(off, derivative_uniformity);\n" + source + "\n" + batch;
}

} // namespace

// The culling maths this file used to define -- frustumPlanes, cullProjScale, cullLodLevel,
// instanceBounds, objectFullyCulled -- moved to rendering/visibility.cpp. They need no device,
// and a decision that can only be checked by rendering something is a decision nobody checks;
// they are now in the unit suite rather than only in the GPU one. Every name is re-exported
// through procedural_renderer.hpp, so no caller changed.


struct ProceduralRenderer::Impl {
    struct CachedMesh {
        wgpu::Buffer vertices;
        wgpu::Buffer indices;
        std::uint32_t indexCount = 0;  // 0 = generation failed (kept so the error is logged once)
        std::uint32_t vertexCount = 0;
        float radius = 1.0f;           // half diagonal of the source bounds (normal epsilon scale)
        // The radius the *cull* uses: the sphere about the source's own origin, which is where
        // shaders/cull.wgsl centres it (rendering/visibility.hpp sourceCullRadius). Equal to
        // `radius` for geometry centred on its origin and larger for anything that stands on it --
        // a tree, a mushroom, a character -- which is the whole reason it is a second number.
        float cullRadius = 1.0f;
        // True when this level is a camera-facing impostor quad rather than geometry in the
        // source's own space (scene::lodLevelIsImpostor). The two are drawn by different vertex
        // paths, and the level index is not the answer: a Mesh source's levels 1-3 have been
        // simplified meshes since ADR-085.
        bool impostor = false;
        glm::vec3 boundsMin{0.0f};     // source mesh bounds (object space; Path deformer "fit" extent)
        glm::vec3 boundsMax{0.0f};
        std::uint64_t lastUsed = 0;
    };
    // ADR-1073: a source mesh's edge quads (scene/wire_edges.hpp), cached by (mesh, mode, crease).
    struct WireMesh {
        wgpu::Buffer vertices;
        wgpu::Buffer indices;
        std::uint32_t indexCount = 0;
        std::uint64_t lastUsed = 0;
    };
    struct ObjectState {
        std::uint64_t structureVersion = ~0ull; // of the uploaded instances
        std::size_t uploadedCount = 0;
        wgpu::Buffer instances;                 // base records
        std::uint64_t instanceBytes = 0;
        wgpu::Buffer live;                      // effector pass output (same layout), when used
        std::uint64_t liveBytes = 0;
        wgpu::Buffer deformers;                 // kMaxLodLevels slots of kDeformerSlotStride bytes
        wgpu::Buffer effectorUniforms;
        // Draw groups per LOD level, reading the base / live records. Level 0 of an object without
        // culling is exactly the pre-culling group (visible list = the shared inert placeholder).
        std::array<wgpu::BindGroup, scene::kMaxLodLevels> groups{};
        std::array<wgpu::BindGroup, scene::kMaxLodLevels> groupsLive{};
        // ADR-287: the same groups over the shadow caster list's slices of `visible`. A draw group
        // binds ONE level's slice, so the second list needs its own -- this is the "bind groups per
        // object" half of the cost the Shadow Lab priced.
        std::array<wgpu::BindGroup, scene::kMaxLodLevels> shadowGroups{};
        std::array<wgpu::BindGroup, scene::kMaxLodLevels> shadowGroupsLive{};
        wgpu::BindGroup computeGroup;           // effector pass
        bool usesLive = false;                  // this frame's draw reads the live buffer
        // Culling / LOD (ADR-029); allocated only for objects that use it.
        wgpu::Buffer cullUniforms;
        wgpu::Buffer lodIndex;                  // per record: level, or 0xFFFFFFFF when culled
        std::uint64_t lastCullFrame = 0;        // the frame this object's cull dispatches were encoded
        wgpu::Buffer blockSums;                 // kMaxLodLevels x scan blocks
        wgpu::Buffer visible;                   // kMaxLodLevels slices of visibleStride elements
        wgpu::BindGroup cullGroup;              // cull pass over the base records
        wgpu::BindGroup cullGroupLive;          // cull pass over the live records
        // Whole-object record bounds, rebuilt with the instance upload. Lets the CPU prove, before
        // encoding anything, that the cull pass would reject every record (see objectFullyCulled).
        InstanceBounds bounds;
        std::size_t mirroredRecords = 0; // ADR-3365: records whose scale mirrors them, counted with the bounds
        std::uint32_t cullCapacity = 0;         // records the cull buffers are sized for
        std::uint32_t cullLodCapacity = 0;      // levels the cull buffers are SIZED for (grow-only)
        std::uint32_t cullLodCount = 0;
        // Levels this frame's cull pass actually uses, which is where the shadow caster list's
        // slices begin (shaders/cull.wgsl `sliceOf` reads it out of `counts.y`). Kept apart from
        // the capacity above because the allocation is grow-only and this is not: an object that
        // loses a rung would otherwise have the shader writing its caster list at one slice base
        // while the draw groups read another, and its ecology shadows would quietly stop.
        std::uint32_t visibleStride = 0;        // elements per level in `visible`
        std::uint32_t statsSlot = 0;            // slot in the shared stats buffer
        // ADR-108. The visible lists the draw groups were built against: this object's own, or the
        // lead's when it is a material part sharing one cull. Recorded rather than assumed,
        // because both can change under it -- the lead's buffers are grow-only and are replaced
        // when its record set does, and a part can stop being one between frames. A mismatch here
        // is the invalidation rule: the draw groups are rebuilt, and nothing else has to notice.
        wgpu::Buffer groupVisible;
        std::uint32_t groupVisibleStride = 0;
        std::uint32_t groupVisibleLevels = 0;
        glm::mat4 prevModel{1.0f};              // last frame's object matrix (ADR-035 velocity)
        bool hasPrevModel = false;
        std::uint64_t lastUsed = 0;
        // ADR-056 Tier 1. One buffer holds both halves: the per-record slot map at offset 0 and the
        // compact per-slot bend array at `bendOffset` (256-aligned, because a bind group entry's
        // offset must be). It is bound twice, at bindings 6 and 7, because WGSL cannot read one
        // region as two types. `sim` is the level-of-detail decision and the integrator state; it is
        // keyed to the object's records and rebuilt only when those change.
        wgpu::Buffer dynamics;
        std::uint64_t dynamicsBytes = 0;
        std::uint64_t bendOffset = 0;
        std::uint64_t bendBytes = 0;
        std::uint64_t simVersion = ~0ull;   // structureVersion the sim's grid was built from
        spatial::VegetationSim sim;
        bool simActive = false;             // a live active set this frame
        // ADR-1117: a generator's kernel parameters and its group over `instances` (rebuilt when that
        // buffer is replaced), and the window it evaluated in `generatorFrame`.
        wgpu::Buffer generatorUniforms;
        wgpu::Buffer generatorTileUniforms; // ADR-1950
        wgpu::BindGroup generatorGroup;
        wgpu::Buffer generatorGroupTarget;
        scene::GeneratorWindow generatorWindow;
        std::uint64_t generatorFrame = 0;
        // ADR-1181: a Fiber object's centre lines, (segments + 1) points a record, written by the
        // strand pass and read by the vertex stage at group 1 binding 7 (the binding ADR-056's bend
        // array uses; a fiber layer is never a Tier 1 simulated plant layer, so the two never meet).
        wgpu::Buffer strands;
        std::uint64_t strandBytes = 0;
        wgpu::Buffer strandUniforms;
        wgpu::BindGroup strandGroup;
        wgpu::Buffer strandGroupRecords;    // the record buffer the strand group reads
        wgpu::Buffer strandGroupStrands;    // the strand buffer it writes
    };
    struct DrawItem {
        std::size_t objectIndex;        // into scene.procedurals
        std::array<const CachedMesh*, scene::kMaxLodLevels> meshes{};
        const ObjectState* state;
        std::uint32_t offset;           // dynamic offset into the object uniform buffer
        std::uint32_t instanceCount;
        std::uint32_t lodCount = 1;
        bool indirect = false;          // draw through the compacted visible lists
        // The cull pass would have zeroed every level's instance count, so nothing is recorded in
        // any pass. Provable on the CPU from the object's whole-record bounds (objectFullyCulled).
        bool fullyCulled = false;
        // The same proof for the shadow caster list, and it is a *different* proof: an object the
        // camera cannot see may still be inside a cascade, and an object the camera sees at 200 m
        // is past every cascade. Before ADR-265 there was one flag, which is exactly the bug -- the
        // camera's verdict standing in for a question nobody asked.
        bool shadowFullyCulled = true;
        // The levels the cull pass could possibly have put a record on, from the same bounds
        // (rendering::objectLevelRange). Levels outside it are provably empty and their indirect
        // draws are not recorded; every level inside it is recorded whether or not the last
        // readback said it was occupied, because that readback is one to three frames old and the
        // frame an instance *arrives* on a level is exactly the frame it is wrong about.
        LevelRange levels{};
        // Effect Library Wave 2 (FXL): the owner's clip is live, so its back faces are drawn, in the
        // prepass and the colour alike: through a dissolving saucer's holes its inside shows. The mesh
        // entities' `fxTwoSided`, for procedural nodes.
        bool fxTwoSided = false;
        // ADR-3365: some of its instances are mirrored and some are not, and one draw has one winding: both faces draw.
        bool mixedWinding = false;
        // ADR-1673: the lit pass may draw this object with fs_proc_unlit (scene::MaterialProgram::unlitFastEligible
        // and the material's own conditions; see update()).
        bool unlitFast = false;
        // ADR-1073: the edge list this object's wire lines draw (null: no lines this frame).
        const WireMesh* wire = nullptr;
        // ADR-1959: level 0 is the slab mesh and draws with the slab pipelines.
        bool slab = false;
        // ADR-2237: no enabled deformer, so the plain-mesh vertex variant (PROC_DEFORMERS false) draws it the same.
        bool plain = false;
        // ADR-2510: drawn by the Draft city batch this frame, in every pass (drawImpl skips it).
        bool batched = false;
    };
    struct ComputeItem {
        const ObjectState* state;
        std::uint32_t count;
    };
    struct StrandItem { // ADR-1181
        const ObjectState* state;
        std::uint32_t count;
    };
    struct GeneratorItem { // ADR-1117
        const ObjectState* state;
        std::uint32_t countX;
        std::uint32_t countZ;
        bool tiles = false; // ADR-1950: the "tiles" entry point
        bool contours = false; // ADR-1970: then the contour pass
    };
    struct CullItem {
        const ObjectState* state;
        std::uint32_t count;
        std::uint32_t lodCount;
        // The compaction's level axis: `lodCount`, or twice it when this object also builds the
        // shadow caster list. One dispatch chain, two lists.
        std::uint32_t levels;
        std::uint32_t blocks;
        bool usesLive;
    };
    // Asynchronous readback of the shared cull stats buffer (the UI numbers may lag a frame or
    // two; nothing in the render path ever waits for them).
    struct StatsSlot {
        wgpu::Buffer read;
        wgpu::Future mapFuture{};
        bool inFlight = false;
        bool ready = false;
        bool failed = false;
    };

    Impl(gpu::Context& c, gpu::ShaderLibrary& s) : context(c), shaders(s) {
        staging.resize(static_cast<std::size_t>(kMaxProceduralObjects) * kObjectStride);
        statsSnapshot.assign(static_cast<std::size_t>(kCullSlots) * kCullStatsStride, 0u);
    }
    ~Impl() {
        // A MapAsync callback carries a raw StatsSlot pointer; let every pending one complete
        // while the slots still exist (the same contract as gpu::FrameTimeline).
        for (StatsSlot& slot : statsSlots) {
            if (slot.inFlight) {
                context.waitFor(slot.mapFuture, 2'000'000'000ull);
                slot.inFlight = false;
            }
        }
    }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    // ADR-1562: with `startInto`, the compile is started into it (init() of the SceneRenderer waits) and an empty
    // pipeline is returned.
    Result<wgpu::RenderPipeline> createPipeline(const wgpu::ShaderModule& module, bool cull,
                                                bool depthOnly = false, wgpu::RenderPipeline* startInto = nullptr,
                                                const char* fragmentEntry = nullptr,
                                                std::shared_ptr<gpu::BackgroundPipeline> background = nullptr,
                                                const char* vertexEntry = nullptr, bool plain = false);
    // ADR-1805: the live editor compiles the on-demand pipelines (unlit fast path, refraction) in the background; the
    // surfaces draw their fallback until they land. Off (offline renders, tests): created where first needed.
    bool deferPipelines = false;
    std::array<std::shared_ptr<gpu::BackgroundPipeline>, 4> unlitBackground; // ADR-2237: [2], [3] the plain pair
    std::array<std::shared_ptr<gpu::BackgroundPipeline>, 4> refractBackground;
    bool backgroundFailed = false;
    // Starts `slots` the first time, then reports whether all landed; on a failure, warns and gives up for this module.
    template <std::size_t N>
    bool landed(std::array<std::shared_ptr<gpu::BackgroundPipeline>, N>& slots, const char* what);
    // ADR-1603: the refraction pipelines, built the first time a frame needs them (no cost to a scene without one).
    wgpu::ShaderModule litModule;
    wgpu::RenderPipeline pipelineRefractCull;
    wgpu::RenderPipeline pipelineRefractNoCull;
    // ADR-1673: the unlit fast path's pipelines, built the first time a frame has a draw that can take it.
    wgpu::RenderPipeline pipelineUnlitCull;
    wgpu::RenderPipeline pipelineUnlitNoCull;
    wgpu::RenderPipeline pipelineUnlitCullPlain;   // ADR-2237
    wgpu::RenderPipeline pipelineUnlitNoCullPlain; // ADR-2237
    bool unlitFastEnabled = true; // tests turn it off to compare
    bool ensureUnlitPipelines();
    // ADR-1603: the refractive surfaces' own depth, laid inside the scene pass before they shade (their colour targets
    // write-masked off), so each refracting pixel is shaded once however many crystals overlap it.
    wgpu::RenderPipeline pipelineRefractDepth;
    wgpu::RenderPipeline pipelineRefractDepthCull; // ADR-3365
    bool ensureRefractPipelines();
    // `start`: the five render pipelines are started rather than created (init); a reload creates them.
    Result<void> createPipelines(const wgpu::ShaderModule& module, bool start = false);
    Result<wgpu::RenderPipeline> createWirePipeline(const wgpu::ShaderModule& module, bool occlude,
                                                    wgpu::RenderPipeline* startInto = nullptr);
    bool startingPipelines = false; // ADR-1562: makeCompute starts into `computeStartInto` while set
    Result<void> createComputePipeline(const wgpu::ShaderModule& module);
    Result<void> createCullPipelines(const wgpu::ShaderModule& module);
    Result<void> createGeneratorPipeline(const wgpu::ShaderModule& module); // ADR-1117
    void ensureGeneratorState(ObjectState& state);
    Result<void> createStrandPipeline(const wgpu::ShaderModule& module); // ADR-1181
    void ensureStrandGroup(ObjectState& state, const wgpu::Buffer& records, std::uint64_t recordBytes);
    Result<wgpu::ComputePipeline> makeCompute(const wgpu::PipelineLayout& layout, const wgpu::ShaderModule& module,
                                              const char* entry, const char* label,
                                              wgpu::ComputePipeline* startInto = nullptr);
    CachedMesh uploadMesh(const Result<scene::MeshData>& mesh, const std::string& name);
    // `mirrored` (ADR-3365): the same triangles wound the other way, a mesh of its own in the cache.
    const CachedMesh* ensureMesh(const scene::ProceduralGeometry& object, bool mirrored = false);
    // ADR-1959: the three-quad slab mesh of a box source, cached beside the source meshes.
    const CachedMesh* ensureSlabMesh(const scene::ProceduralGeometry& object);
    const WireMesh* ensureWireMesh(const scene::ProceduralGeometry& object);
    // The mesh of one LOD level, cached under a key derived from the object's meshHash.
    const CachedMesh* ensureLodMesh(const scene::ProceduralGeometry& object, int level, bool mirrored = false);
    // ADR-1814: builds, across worker threads, the LOD chains of every mesh-sourced procedural whose level 1 is not
    // cached yet, so the frame's `ensureLodMesh` calls find them in makeLodMesh's memo instead of simplifying one
    // source after another on this thread. Same chains, same bytes; only where they are computed changes.
    void prefetchLodChains(const scene::Scene& scene, bool draftCity);
    std::set<std::uint64_t> draftPrefetched; // ADR-2421: mesh hashes whose chains the Draft city has already prefetched
    std::uint64_t lodMeshKey(const scene::ProceduralGeometry& object, int level) const;
    // Everything the object needs this frame, in dependency order: record/uniform buffers, the
    // cull buffers (when culling is on) and then every bind group that references them.
    // `sharedVisible` (ADR-108): non-null when this object is a material part whose cull is done
    // by another object -- its draws read that object's visible lists, and it allocates no cull
    // buffers of its own.
    void ensureObjectBuffers(ObjectState& state, std::uint64_t instanceBytes, bool needsLive, std::uint32_t lodCount,
                             bool cullActive, std::uint32_t count, std::uint32_t simRecords,
                             std::uint32_t simSlots, const wgpu::Buffer& sharedVisible = nullptr,
                             std::uint32_t sharedStride = 0, std::uint32_t sharedLevels = 0,
                             std::uint64_t strandBytes = 0);
    // Allocates (grow-only) the cull buffers; returns true when a buffer was replaced.
    bool ensureCullBuffers(ObjectState& state, std::uint32_t count, std::uint32_t lodCount);
    void pumpStats();

    gpu::Context& context;
    gpu::ShaderLibrary& shaders;
    wgpu::TextureFormat colorFormat = wgpu::TextureFormat::Undefined;
    wgpu::TextureFormat depthFormat = wgpu::TextureFormat::Undefined;
    std::uint32_t sampleCount = 1;
    wgpu::BindGroupLayout objectLayout;
    wgpu::PipelineLayout pipelineLayout;
    wgpu::RenderPipeline pipelineCull;
    wgpu::RenderPipeline pipelineDepth; // depth-only: the prepass and the shadow passes (ADR-034)
    // ADR-3365: the prepass of an object whose back faces the lit pass culls, and its plain-mesh twin
    wgpu::RenderPipeline pipelineDepthCull;
    wgpu::RenderPipeline pipelineDepthCullPlain;
    // ADR-1959: the slab fast path (vs_slab / vs_slab_depth / vs_slab_shadow; back-face culled in every pass).
    wgpu::RenderPipeline pipelineSlab;
    wgpu::RenderPipeline pipelineSlabDepth;
    wgpu::RenderPipeline pipelineSlabShadow;
    wgpu::RenderPipeline pipelineNoCull;
    // ADR-2237: the plain-mesh twins of the three above, built beside them at load (no compile on a frame).
    wgpu::RenderPipeline pipelineCullPlain;
    wgpu::RenderPipeline pipelineNoCullPlain;
    wgpu::RenderPipeline pipelineDepthPlain;
    bool plainEnabled = true; // tests turn it off to compare
    // ADR-1493: the lit pipelines of a compiled-materials variant, built on Dawn's workers.
    struct MaterialVariant {
        std::uint64_t key = 0;
        wgpu::RenderPipeline cull;
        wgpu::RenderPipeline noCull;
        wgpu::RenderPipeline unlitCull;   // ADR-1673
        wgpu::RenderPipeline unlitNoCull; // ADR-1673
        wgpu::RenderPipeline slab;        // ADR-1959
        // ADR-2237: the plain-mesh twins (the variant is active only when all nine have landed)
        wgpu::RenderPipeline cullPlain;
        wgpu::RenderPipeline noCullPlain;
        wgpu::RenderPipeline unlitCullPlain;
        wgpu::RenderPipeline unlitNoCullPlain;
        int pending = 0;
        bool failed = false;
        std::chrono::steady_clock::time_point started{};
        std::string source; // ADR-2510: the spliced module source, which the Draft city batch's variant is made from
    };
    bool compiledMaterials = false;
    bool compiledSuppressed = false; // ADR-1812: the `interpreted` diagnostic arm
    std::string procSource;                          // procedural.wgsl, includes resolved (the variants' base)
    std::shared_ptr<MaterialVariant> materialVariant; // the variant for this frame's key (null: none requested)
    // Every variant built this session, by structure key, so a scene visited again draws compiled from its first
    // frame (a live set switches between a handful of scenes). Bounded: past kMaxMaterialVariants the oldest goes.
    std::map<std::uint64_t, std::shared_ptr<MaterialVariant>> materialVariants;
    // ADR-2510: the Draft city's batch (shaders/procedural_batch.wgsl). The pipelines of one module: [0] lit,
    // [1] lit two-sided, [2] unlit, [3] unlit two-sided, [4] depth (prepass and shadow views; the base module's only).
    struct BatchPipelines {
        std::uint64_t key = 0; // the compiled-materials key, 0 for the base module
        std::array<wgpu::RenderPipeline, 6> p; // 0-3 lit, 4 depth (both faces), 5 depth without back faces (ADR-3365)
        int pending = 0;
        bool failed = false;
        [[nodiscard]] bool ready() const { return pending == 0 && !failed && p[0] && p[1]; }
    };
    // A mesh's place in the batch's shared buffers; holds the source buffers so the key cannot be reused.
    struct BatchRange {
        wgpu::Buffer vertices;
        wgpu::Buffer indices;
        std::uint32_t firstIndex = 0;
        std::int32_t baseVertex = 0;
        std::uint32_t indexCount = 0;
    };
    struct BatchMember {
        const void* owner = nullptr; // the ObjectState whose records these are
        std::uint64_t scene = 0;
        std::uint64_t structureVersion = ~0ull;
        std::uint32_t recordBase = 0;
        std::uint32_t recordCount = 0;
        std::uint32_t recordCap = 0;
        bool matricesWritten = false;
        BatchMemberGpu matrices{};
    };
    struct BatchDraw {
        std::uint32_t object = 0;
        const BatchRange* range = nullptr;
        std::uint32_t recordBase = 0;
        std::uint32_t recordCount = 0;
        std::uint32_t procVariant = 0;
        bool twoSided = false;
        bool unlitFast = false;
        bool camera = false; // drawn in the camera passes (prepass and lit)
        bool shadow = false; // drawn in the shadow views
    };
    struct Batch {
        bool failedLogged = false;
        wgpu::BindGroupLayout layout;
        wgpu::PipelineLayout pipelineLayout;
        std::shared_ptr<BatchPipelines> base;
        std::shared_ptr<BatchPipelines> compiled;
        wgpu::Buffer vertices;
        wgpu::Buffer indices;
        std::uint64_t vertexUsed = 0, vertexCap = 0, indexUsed = 0, indexCap = 0;
        std::map<const void*, BatchRange> ranges; // by the source mesh's vertex buffer
        wgpu::Buffer records;
        wgpu::Buffer recordMember;
        std::vector<std::uint8_t> recordsCpu;       // a mirror, re-uploaded whole when the buffer grows
        std::vector<std::uint32_t> recordMemberCpu;
        std::uint32_t recordUsed = 0, recordCap = 0;
        wgpu::Buffer members;
        std::vector<BatchMember> memberCpu;
        wgpu::Buffer slots;
        std::vector<std::uint32_t> slotCpu;
        wgpu::Buffer proc;
        std::vector<std::uint8_t> procStaging;
        std::uint32_t procCount = 0;
        wgpu::BindGroup group;
        bool groupDirty = true;
        std::vector<BatchDraw> draws;
        std::uint64_t scene = 0;
    };
    Batch batch;
    struct BatchEntry { // one member in one pass's draw list (ProceduralRenderer::drawBatch)
        std::uint32_t pipeline;
        const void* material;
        std::uint32_t variant;
        const void* range;
        std::uint32_t recordBase;
        const BatchDraw* draw;
        std::uint32_t group; // into batchGroups, which is in list order before the sort
    };
    std::vector<BatchEntry> batchList;
    std::vector<wgpu::BindGroup> batchGroups;
    wgpu::BindGroupLayout frameLayoutKept;    // ADR-2510: the batch's pipeline layout shares groups 0, 2 and 3
    wgpu::BindGroupLayout materialLayoutKept;
    wgpu::BindGroupLayout iblLayoutKept;
    // Starts the batch pipelines of the base module, or of the compiled variant `key`, the first time a frame asks.
    std::shared_ptr<BatchPipelines> startBatchPipelines(const std::string& source, std::uint64_t key);
    const BatchRange* batchRange(const CachedMesh& mesh, wgpu::CommandEncoder& encoder);
    bool batchRecords(std::size_t objectIndex, const scene::ProceduralGeometry& object, std::uint64_t sceneIdentity);
    std::uint32_t batchProcVariant(const std::uint8_t* uniforms);
    void batchUpload(std::size_t objectCount);
    std::vector<std::uint64_t> materialVariantOrder;
    static constexpr std::size_t kMaxMaterialVariants = 16;
    std::uint64_t materialKey = 0;                    // this frame's programs
    [[nodiscard]] const MaterialVariant* activeVariant() const {
        const MaterialVariant* v = materialVariant.get();
        return compiledMaterials && !compiledSuppressed && v != nullptr && v->key == materialKey && v->pending == 0 &&
                       !v->failed
                   ? v
                                                                                                          : nullptr;
    }
    void buildMaterialVariant(std::span<const scene::MaterialProgramGpu> programs, std::uint64_t key);
    wgpu::RenderPipeline pipelineWire;      // ADR-1073: depth-tested lines
    wgpu::RenderPipeline pipelineWireXray;  // ADR-1073: lines through everything
    wgpu::Buffer wireArgs;                  // ADR-1073: indirect args of culled objects' lines, one per slot
    wgpu::BindGroupLayout computeLayout;
    wgpu::PipelineLayout computePipelineLayout;
    wgpu::ComputePipeline effectorPipeline;
    wgpu::BindGroupLayout generatorLayout;          // ADR-1117
    wgpu::PipelineLayout generatorPipelineLayout;
    wgpu::ComputePipeline generatorPipeline;
    wgpu::ComputePipeline generatorTilesPipeline; // ADR-1950
    wgpu::ComputePipeline generatorContourPipeline; // ADR-1970: the second tiles pass (contour sides)
    wgpu::BindGroupLayout strandLayout;             // ADR-1181
    wgpu::PipelineLayout strandPipelineLayout;
    wgpu::ComputePipeline strandPipeline;
    wgpu::BindGroupLayout cullLayout;
    wgpu::PipelineLayout cullPipelineLayout;
    wgpu::ComputePipeline cullClassifyPipeline;
    wgpu::ComputePipeline cullReducePipeline;
    wgpu::ComputePipeline cullTopPipeline;
    wgpu::ComputePipeline cullScatterPipeline;
    wgpu::Buffer objectUniforms;
    // ADR-703 (FXL): this renderer's copy of the frame's per-owner effect records, bound at group 1
    // binding 8 of every object group. Sized for the whole record budget (1 MiB) and never
    // replaced, so the per-object groups cached across frames never go stale on its account.
    wgpu::Buffer entityFx;
    wgpu::Buffer fieldBlock;
    wgpu::Buffer splineTable;
    wgpu::Buffer gridTable; // the simulated-grid table fields.wgsl binds at group 0 binding 15
    wgpu::Buffer emptyVisible;      // inert placeholder at group 1 binding 5 for uncalled objects
    wgpu::Buffer cullStats;         // kMaxProceduralObjects slots of kCullStatsStride u32
    // Every object's drawIndexedIndirect args, kMaxLodLevels to a slot, indexed by the object's
    // stats slot. One buffer rather than one per object, because the cost measured per *buffer* and
    // not per draw (ADR-051): eleven layers issuing 72 indirect draws against eleven buffers cost
    // 1.2 ms more than the same 72 against one, and one layer -- one buffer either way -- costs the
    // same both ways. Whatever the backend does per distinct indirect buffer, it does it in every
    // pass that reads one, and this frame has five.
    wgpu::Buffer indirectArgs;
    // ADR-287: this frame's shadow views, as world-space plane sets, and the uniform the cull pass
    // reads them out of. Set by `setShadowViews` before update(); empty means no shadow maps.
    wgpu::Buffer shadowVolumes;
    std::vector<FrustumPlanes> shadowViewPlanes;
    gpu::FrameTimeline* timeline = nullptr;
    std::vector<std::uint8_t> staging;
    // Reused between objects: the object's LOD uniform slots, laid out contiguously for one write.
    std::vector<std::uint8_t> deformerStaging;
    std::vector<std::uint32_t> statsZero; // the cull-stats prefix cleared each frame
    std::map<std::uint64_t, CachedMesh> meshes;
    std::map<std::uint64_t, WireMesh> wireMeshes; // ADR-1073
    std::map<std::string, ObjectState> objects;
    std::uint64_t objectsScene = 0; // ADR-1394: the Scene::identity `objects` was filled from
    std::vector<DrawItem> items;
    std::vector<ComputeItem> computeItems;
    std::vector<GeneratorItem> generatorItems;
    std::vector<StrandItem> strandItems; // ADR-1181
    std::vector<CullItem> cullItems;
    // Parallel to cullItems. The uniforms are staged rather than written as they are built because
    // a material part reached later in the object loop appends itself to its lead's fanout list
    // (ADR-108); they all go up in one sweep after the loop, before the pass is encoded.
    std::vector<CullPassUniforms> cullUniformStaging;
    std::array<StatsSlot, 3> statsSlots{};
    std::vector<std::uint32_t> statsSnapshot; // latest completed stats readback
    int pendingStatsSlot = -1;
    double lastEffectorMs = -1.0;   // the latest completed effector-pass measurement
    double lastCullMs = -1.0;       // the latest completed cull-pass measurement
    double lastGeneratorMs = -1.0;  // ADR-1117: the latest completed generator-pass measurement
    bool passThisFrame = false;      // an effector pass was encoded in the current update()
    bool cullPassThisFrame = false;  // a cull pass was encoded in the current update()
    // ADR-056: the ceiling on how many plants may be simulated at once is frame-global, because what has to stay
    // bounded is the frame and not the meadow.
    int simRemaining = 0;
    std::uint32_t viewportWidth = 1920;
    std::uint32_t viewportHeight = 1080;
    std::uint64_t frame = 0;
    bool initialised = false;
    bool warnedLimit = false;
    // ADR-422: effector skips already reported, as "<object>/<field>/<op>/<reason>", so the log
    // says it once rather than sixty times a second. A message repeated at frame rate is a message
    // nobody reads, which is the same failure as no message at all seen from the other end.
    std::set<std::string> warnedEffectors;
};

ProceduralRenderer::ProceduralRenderer(gpu::Context& context, gpu::ShaderLibrary& shaders)
    : impl_(std::make_unique<Impl>(context, shaders)) {}

ProceduralRenderer::~ProceduralRenderer() = default;

Result<void> ProceduralRenderer::init(wgpu::TextureFormat colorFormat, wgpu::TextureFormat depthFormat,
                                      const wgpu::BindGroupLayout& frameLayout,
                                      const wgpu::BindGroupLayout& materialLayout,
                                      const wgpu::BindGroupLayout& iblLayout, std::uint32_t sampleCount,
                                      wgpu::Buffer fieldBlock, wgpu::Buffer splineTable,
                                      wgpu::Buffer gridTable) {
    Impl& im = *impl_;
    const auto& device = im.context.device();
    im.colorFormat = colorFormat;
    im.depthFormat = depthFormat;
    im.sampleCount = std::max<std::uint32_t>(sampleCount, 1);
    im.fieldBlock = std::move(fieldBlock);
    im.splineTable = std::move(splineTable);
    im.gridTable = std::move(gridTable);
    if (!im.gridTable) {
        // Standalone use without a SceneRenderer: an empty grid table (no Grid field can bind).
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-empty-grid-table";
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        desc.size = FieldUniforms::kGridBufferSize;
        im.gridTable = device.CreateBuffer(&desc);
    }
    if (!im.splineTable) {
        // Standalone use without a SceneRenderer: an empty spline table (every slot invalid).
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-empty-spline-table";
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        desc.size = SplineBuffers::kBufferSize;
        im.splineTable = device.CreateBuffer(&desc);
        const SplineInfoGpu zero{};
        gpu::writeBuffer(im.context.queue(), im.splineTable, 0, &zero, sizeof(zero));
    }
    if (!im.fieldBlock) {
        // Standalone use without a SceneRenderer: an empty field block (count 0).
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-empty-field-block";
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        desc.size = FieldUniforms::kBufferSize;
        im.fieldBlock = device.CreateBuffer(&desc);
        const FieldBlock zero{};
        gpu::writeBuffer(im.context.queue(), im.fieldBlock, 0, &zero, sizeof(zero));
    }
    {
        // Group 1: 0 = object uniforms (dynamic offset, 256-byte slots), 1 = instance records
        // (read-only storage), 2 = deformer/time block, 3 = field block, 4 = spline tables,
        // 5 = the LOD level's compacted visible list (ADR-029; inert when the object is not culled).
        std::array<wgpu::BindGroupLayoutEntry, 9> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.hasDynamicOffset = true;
        entries[0].buffer.minBindingSize = sizeof(ObjectUniforms);
        // ADR-703 (FXL): the per-owner effect records, read by `fs_proc` at `entityFx[fxA.w]` -- and
        // (Wave 2) by `vs_proc` for the owner's displacement.
        entries[8].binding = 8;
        entries[8].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[8].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[8].buffer.minBindingSize = sizeof(world::EntityFxRecord);
        entries[1].binding = 1;
        entries[1].visibility = wgpu::ShaderStage::Vertex;
        entries[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[1].buffer.minBindingSize = kInstanceStride;
        entries[2].binding = 2;
        entries[2].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[2].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[2].buffer.minBindingSize = sizeof(ProceduralUniforms);
        entries[3].binding = 3;
        entries[3].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[3].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[3].buffer.minBindingSize = FieldUniforms::kBufferSize;
        entries[4].binding = 4;
        entries[4].visibility = wgpu::ShaderStage::Vertex;
        entries[4].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[4].buffer.minBindingSize = SplineBuffers::kBufferSize;
        entries[5].binding = 5;
        entries[5].visibility = wgpu::ShaderStage::Vertex;
        entries[5].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[5].buffer.minBindingSize = 4;
        // ADR-056: the Tier 1 slot map and the compact bend array. Objects with no simulated
        // specimens bind the same inert placeholder the visible list uses, and the vertex stage
        // never reads either (ProceduralUniforms::prevInfo.y is 0).
        entries[6].binding = 6;
        entries[6].visibility = wgpu::ShaderStage::Vertex;
        entries[6].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[6].buffer.minBindingSize = 4;
        entries[7].binding = 7;
        entries[7].visibility = wgpu::ShaderStage::Vertex;
        entries[7].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[7].buffer.minBindingSize = 16;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "procedural-object-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        im.objectLayout = device.CreateBindGroupLayout(&desc);
    }
    {
        std::array<wgpu::BindGroupLayout, 4> layouts = {frameLayout, im.objectLayout, materialLayout, iblLayout};
        wgpu::PipelineLayoutDescriptor desc{};
        desc.label = "procedural-pipeline-layout";
        desc.bindGroupLayoutCount = layouts.size();
        desc.bindGroupLayouts = layouts.data();
        im.pipelineLayout = device.CreatePipelineLayout(&desc);
    }
    {
        // ADR-2510: the Draft city batch's group 1 (shaders/procedural_batch.wgsl): 0 = every object slot as storage, 1 =
        // the batch's records, 2 = the per-draw block (dynamic offset), 3 = field block, 4 = spline tables, 8 = effect
        // records, 9 = the members' source matrices, 10 = each record's object, 11 = each object's slot this frame.
        im.frameLayoutKept = frameLayout;
        im.materialLayoutKept = materialLayout;
        im.iblLayoutKept = iblLayout;
        const auto storage = [](std::uint32_t binding, wgpu::ShaderStage stages, std::uint64_t min) {
            wgpu::BindGroupLayoutEntry e{};
            e.binding = binding;
            e.visibility = stages;
            e.buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
            e.buffer.minBindingSize = min;
            return e;
        };
        const auto vf = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        std::array<wgpu::BindGroupLayoutEntry, 9> entries{};
        entries[0] = storage(0, vf, kObjectStride);
        entries[1] = storage(1, wgpu::ShaderStage::Vertex, kInstanceStride);
        entries[2].binding = 2;
        entries[2].visibility = vf;
        entries[2].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[2].buffer.hasDynamicOffset = true;
        entries[2].buffer.minBindingSize = sizeof(ProceduralUniforms);
        entries[3].binding = 3;
        entries[3].visibility = vf;
        entries[3].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[3].buffer.minBindingSize = FieldUniforms::kBufferSize;
        entries[4] = storage(4, wgpu::ShaderStage::Vertex, SplineBuffers::kBufferSize);
        entries[5] = storage(8, vf, sizeof(world::EntityFxRecord));
        entries[6] = storage(9, wgpu::ShaderStage::Vertex, sizeof(BatchMemberGpu));
        entries[7] = storage(10, wgpu::ShaderStage::Vertex, 4);
        entries[8] = storage(11, wgpu::ShaderStage::Vertex, 4);
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "procedural-batch-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        im.batch.layout = device.CreateBindGroupLayout(&desc);
        std::array<wgpu::BindGroupLayout, 4> layouts = {frameLayout, im.batch.layout, materialLayout, iblLayout};
        wgpu::PipelineLayoutDescriptor pdesc{};
        pdesc.label = "procedural-batch-pipeline-layout";
        pdesc.bindGroupLayoutCount = layouts.size();
        pdesc.bindGroupLayouts = layouts.data();
        im.batch.pipelineLayout = device.CreatePipelineLayout(&pdesc);
    }
    {
        // Effector pass: 0 = params, 1 = base records, 2 = live records, 3 = field block,
        // 15 = the simulated-grid table (declared by fields.wgsl; ADR-032).
        std::array<wgpu::BindGroupLayoutEntry, 5> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Compute;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.minBindingSize = sizeof(EffectorPassUniforms);
        entries[1].binding = 1;
        entries[1].visibility = wgpu::ShaderStage::Compute;
        entries[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[1].buffer.minBindingSize = kInstanceStride;
        entries[2].binding = 2;
        entries[2].visibility = wgpu::ShaderStage::Compute;
        entries[2].buffer.type = wgpu::BufferBindingType::Storage;
        entries[2].buffer.minBindingSize = kInstanceStride;
        entries[3].binding = 3;
        entries[3].visibility = wgpu::ShaderStage::Compute;
        entries[3].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[3].buffer.minBindingSize = FieldUniforms::kBufferSize;
        entries[4].binding = 15;
        entries[4].visibility = wgpu::ShaderStage::Compute;
        entries[4].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "procedural-effector-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        im.computeLayout = device.CreateBindGroupLayout(&desc);
        wgpu::PipelineLayoutDescriptor pdesc{};
        pdesc.label = "procedural-effector-pipeline-layout";
        pdesc.bindGroupLayoutCount = 1;
        pdesc.bindGroupLayouts = &im.computeLayout;
        im.computePipelineLayout = device.CreatePipelineLayout(&pdesc);
    }
    {
        // Cull pass (ADR-029): 0 = params, 1 = records, 2 = lod index, 3 = block sums,
        // 4 = visible lists, 5 = indirect args, 6 = the shared stats buffer, 7 = the frame's shadow
        // volumes (ADR-287).
        std::array<wgpu::BindGroupLayoutEntry, 8> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Compute;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.minBindingSize = sizeof(CullPassUniforms);
        entries[1].binding = 1;
        entries[1].visibility = wgpu::ShaderStage::Compute;
        entries[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[1].buffer.minBindingSize = kInstanceStride;
        entries[7].binding = 7;
        entries[7].visibility = wgpu::ShaderStage::Compute;
        entries[7].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[7].buffer.minBindingSize = sizeof(ShadowVolumeUniforms);
        for (std::size_t i = 2; i < 7; ++i) {
            entries[i].binding = static_cast<std::uint32_t>(i);
            entries[i].visibility = wgpu::ShaderStage::Compute;
            entries[i].buffer.type = wgpu::BufferBindingType::Storage;
            entries[i].buffer.minBindingSize = 4;
        }
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "procedural-cull-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        im.cullLayout = device.CreateBindGroupLayout(&desc);
        wgpu::PipelineLayoutDescriptor pdesc{};
        pdesc.label = "procedural-cull-pipeline-layout";
        pdesc.bindGroupLayoutCount = 1;
        pdesc.bindGroupLayouts = &im.cullLayout;
        im.cullPipelineLayout = device.CreatePipelineLayout(&pdesc);
    }
    {
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-object-uniforms";
        // ADR-2510: and storage, which is how the Draft city's batch reads every slot at once
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        desc.size = static_cast<std::uint64_t>(kMaxProceduralObjects) * kObjectStride;
        im.objectUniforms = device.CreateBuffer(&desc);
        // A new buffer is zero-filled: record 0 is neutral without an upload.
        desc.label = "procedural-entity-fx";
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        desc.size = static_cast<std::uint64_t>(world::kMaxEntityFxRecords) * sizeof(world::EntityFxRecord);
        im.entityFx = device.CreateBuffer(&desc);
    }
    {
        // The inert visible list bound to every uncalled object: never read (fieldInfo.w is 0).
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-empty-visible";
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        desc.size = 256;
        im.emptyVisible = device.CreateBuffer(&desc);
        const std::array<std::uint32_t, 64> zero{};
        gpu::writeBuffer(im.context.queue(), im.emptyVisible, 0, zero.data(), zero.size() * sizeof(std::uint32_t));
    }
    {
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-cull-stats";
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc;
        desc.size = static_cast<std::uint64_t>(kCullSlots) * kCullStatsStride * sizeof(std::uint32_t);
        im.cullStats = device.CreateBuffer(&desc);
        wgpu::BufferDescriptor idesc{};
        idesc.label = "procedural-cull-indirect";
        idesc.usage = wgpu::BufferUsage::Indirect | wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst |
                      wgpu::BufferUsage::CopySrc;
        idesc.size = static_cast<std::uint64_t>(kCullSlots) * scene::kMaxLodLevels * kIndirectStride;
        im.indirectArgs = device.CreateBuffer(&idesc);
        wgpu::BufferDescriptor wdesc{};
        wdesc.label = "procedural-wire-indirect";
        wdesc.usage = wgpu::BufferUsage::Indirect | wgpu::BufferUsage::CopyDst;
        wdesc.size = static_cast<std::uint64_t>(kCullSlots) * kIndirectStride;
        im.wireArgs = device.CreateBuffer(&wdesc);
        wgpu::BufferDescriptor sdesc{};
        sdesc.label = "procedural-cull-shadow-volumes";
        sdesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        sdesc.size = sizeof(ShadowVolumeUniforms);
        im.shadowVolumes = device.CreateBuffer(&sdesc);
        // Zeroed: a frame that never calls setShadowViews has no shadow views, and an object whose
        // cull group is built before the first write must read "no views" rather than whatever the
        // driver left there.
        const ShadowVolumeUniforms empty{};
        gpu::writeBuffer(im.context.queue(), im.shadowVolumes, 0, &empty, sizeof(empty));
        for (Impl::StatsSlot& slot : im.statsSlots) {
            wgpu::BufferDescriptor readDesc{};
            readDesc.label = "procedural-cull-stats-read";
            readDesc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
            readDesc.size = desc.size;
            slot.read = device.CreateBuffer(&readDesc);
        }
    }
    auto module = im.shaders.load("procedural.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    im.startingPipelines = true; // ADR-1562: the lit, depth, wire, effector and strand pipelines compile in parallel
    if (auto r = im.createPipelines(*module, true); !r) {
        im.startingPipelines = false;
        return r;
    }
    im.procSource = im.shaders.loadSource("procedural.wgsl").value_or(std::string()); // ADR-1493
    im.materialVariant.reset();
    im.materialVariants.clear();
    im.materialVariantOrder.clear();
    auto points = im.shaders.load("points.wgsl");
    if (!points) {
        return std::unexpected(points.error());
    }
    if (auto r = im.createComputePipeline(*points); !r) {
        return r;
    }
    auto cull = im.shaders.load("cull.wgsl");
    if (!cull) {
        return std::unexpected(cull.error());
    }
    if (auto r = im.createCullPipelines(*cull); !r) {
        return r;
    }
    {
        // ADR-1117: the generator kernel. 0 = params, 1 = the object's record buffer (written), 2 = the "tiles"
        // kernel's block (ADR-1950; zeros for "cells").
        std::array<wgpu::BindGroupLayoutEntry, 3> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Compute;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.minBindingSize = sizeof(GeneratorUniforms);
        entries[1].binding = 1;
        entries[1].visibility = wgpu::ShaderStage::Compute;
        entries[1].buffer.type = wgpu::BufferBindingType::Storage;
        entries[1].buffer.minBindingSize = kInstanceStride;
        entries[2].binding = 2;
        entries[2].visibility = wgpu::ShaderStage::Compute;
        entries[2].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[2].buffer.minBindingSize = sizeof(GeneratorTileUniforms);
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "procedural-generator-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        im.generatorLayout = im.context.device().CreateBindGroupLayout(&desc);
        wgpu::PipelineLayoutDescriptor pdesc{};
        pdesc.label = "procedural-generator-pipeline-layout";
        pdesc.bindGroupLayoutCount = 1;
        pdesc.bindGroupLayouts = &im.generatorLayout;
        im.generatorPipelineLayout = im.context.device().CreatePipelineLayout(&pdesc);
    }
    auto generator = im.shaders.load("generator.wgsl");
    if (!generator) {
        return std::unexpected(generator.error());
    }
    if (auto r = im.createGeneratorPipeline(*generator); !r) {
        return r;
    }
    {
        // ADR-1181: the strand pass. 0 = params, 1 = records (read), 2 = strands (written),
        // 3 = field block, 15 = the simulated-grid table (declared by fields.wgsl).
        std::array<wgpu::BindGroupLayoutEntry, 5> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Compute;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.minBindingSize = sizeof(FiberStrandUniforms);
        entries[1].binding = 1;
        entries[1].visibility = wgpu::ShaderStage::Compute;
        entries[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[1].buffer.minBindingSize = kInstanceStride;
        entries[2].binding = 2;
        entries[2].visibility = wgpu::ShaderStage::Compute;
        entries[2].buffer.type = wgpu::BufferBindingType::Storage;
        entries[2].buffer.minBindingSize = 16;
        entries[3].binding = 3;
        entries[3].visibility = wgpu::ShaderStage::Compute;
        entries[3].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[3].buffer.minBindingSize = FieldUniforms::kBufferSize;
        entries[4].binding = 15;
        entries[4].visibility = wgpu::ShaderStage::Compute;
        entries[4].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "procedural-strand-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        im.strandLayout = im.context.device().CreateBindGroupLayout(&desc);
        wgpu::PipelineLayoutDescriptor pdesc{};
        pdesc.label = "procedural-strand-pipeline-layout";
        pdesc.bindGroupLayoutCount = 1;
        pdesc.bindGroupLayouts = &im.strandLayout;
        im.strandPipelineLayout = im.context.device().CreatePipelineLayout(&pdesc);
    }
    auto strandModule = im.shaders.load("fiber_strands.wgsl");
    if (!strandModule) {
        return std::unexpected(strandModule.error());
    }
    if (auto r = im.createStrandPipeline(*strandModule); !r) {
        im.startingPipelines = false;
        return r;
    }
    im.startingPipelines = false;
    im.initialised = true;
    return {};
}

void ProceduralRenderer::setCompiledMaterials(bool on) {
    impl_->compiledMaterials = on;
}

void ProceduralRenderer::setCompiledMaterialsSuppressed(bool suppressed) {
    impl_->compiledSuppressed = suppressed;
}

void ProceduralRenderer::noteMaterialPrograms(std::span<const scene::MaterialProgramGpu> programs) {
    Impl& im = *impl_;
    if (!im.compiledMaterials || !im.initialised) {
        return;
    }
    im.materialKey = scene::materialStructureKey(programs);
    if (programs.empty() || im.procSource.empty() || (im.materialVariant && im.materialVariant->key == im.materialKey)) {
        return;
    }
    if (const auto it = im.materialVariants.find(im.materialKey); it != im.materialVariants.end()) {
        im.materialVariant = it->second; // built on an earlier visit (or still building)
        return;
    }
    im.buildMaterialVariant(programs, im.materialKey);
}

std::size_t ProceduralRenderer::pendingCompiles() const {
    return impl_->materialVariant && impl_->materialVariant->pending > 0 ? 1 : 0;
}

void ProceduralRenderer::retainOnDemandPipelines() {
    // What the background builds have finished (the unlit fast path's, refraction's): kept alive on the device past this
    // renderer, so the next renderer's identical request (a render job's own, after its warm-up renderer is gone) is
    // Dawn's at once instead of a compile on the calling thread.
    const auto keep = [&](const auto& slots) {
        for (const auto& slot : slots) {
            if (slot && slot->done && !slot->failed) {
                retainOnDemand(impl_->context.device(), slot->pipeline);
            }
        }
    };
    keep(impl_->unlitBackground);
    keep(impl_->refractBackground);
}

std::size_t ProceduralRenderer::pendingPipelines() const {
    std::size_t n = 0;
    for (const auto& slot : impl_->unlitBackground) {
        n += slot && !slot->done ? 1 : 0;
    }
    for (const auto& slot : impl_->refractBackground) {
        n += slot && !slot->done ? 1 : 0;
    }
    return n;
}

bool ProceduralRenderer::compiledMaterialsActive() const {
    return impl_->activeVariant() != nullptr;
}

void ProceduralRenderer::Impl::buildMaterialVariant(std::span<const scene::MaterialProgramGpu> programs,
                                                    std::uint64_t key) {
    auto slot = std::make_shared<MaterialVariant>();
    slot->key = key;
    slot->started = std::chrono::steady_clock::now();
    materialVariant = slot; // a callback still running holds its own slot
    materialVariants[key] = slot;
    materialVariantOrder.push_back(key);
    if (materialVariantOrder.size() > kMaxMaterialVariants) {
        materialVariants.erase(materialVariantOrder.front());
        materialVariantOrder.erase(materialVariantOrder.begin());
    }
    const std::string source = scene::spliceCompiledMaterials(procSource, scene::compiledMaterialLibraryWgsl(programs));
    if (source.empty()) {
        slot->failed = true;
        log::warn("procedural: material.wgsl has no compiled-materials markers; programs stay interpreted");
        return;
    }
    slot->source = source; // ADR-2510
    const auto moduleStart = std::chrono::steady_clock::now();
    auto module = shaders.compile(source, "procedural-compiled-materials");
    log::info("procedural: compiled-materials module created in {:.1f} ms on the calling thread (ADR-1812)",
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - moduleStart).count());
    if (!module) {
        slot->failed = true;
        log::warn("procedural: compiling the material programs failed, they stay interpreted: {}",
                  module.error().message);
        return;
    }
    VertexLayoutStorage vertex;
    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, colorFormat, nullptr);
    wgpu::FragmentState fragment{};
    fragment.module = *module;
    fragment.entryPoint = "fs_proc";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = colorTargets.data();
    wgpu::DepthStencilState depth{};
    depth.format = depthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::True;
    depth.depthCompare = wgpu::CompareFunction::LessEqual;
    wgpu::RenderPipelineDescriptor desc{};
    desc.layout = pipelineLayout;
    desc.vertex.module = *module;
    desc.vertex.entryPoint = "vs_proc";
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex.layout;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    desc.depthStencil = &depth;
    desc.multisample.count = sampleCount;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    slot->pending = 9;
    wgpu::ConstantEntry plainConstant = plainVertexConstant();
    const auto make = [&](wgpu::CullMode cull, const char* label, wgpu::RenderPipeline MaterialVariant::* member) {
        desc.label = label;
        desc.vertex.entryPoint = member == &MaterialVariant::slab ? "vs_slab" : "vs_proc"; // ADR-1959
        // ADR-1673: the unlit fast path's pair is the same descriptor with the slim fragment entry
        fragment.entryPoint = (member == &MaterialVariant::unlitCull || member == &MaterialVariant::unlitNoCull ||
                               member == &MaterialVariant::unlitCullPlain ||
                               member == &MaterialVariant::unlitNoCullPlain)
                                  ? "fs_proc_unlit" : "fs_proc";
        // ADR-2237: the plain twins are the same descriptor with the deformer loop specialised out
        const bool plain = member == &MaterialVariant::cullPlain || member == &MaterialVariant::noCullPlain ||
                           member == &MaterialVariant::unlitCullPlain || member == &MaterialVariant::unlitNoCullPlain;
        desc.vertex.constantCount = plain ? 1 : 0;
        desc.vertex.constants = plain ? &plainConstant : nullptr;
        desc.primitive.cullMode = cull;
        static_cast<void>(gpu::pipelineCountersNoteAsync());
        context.device().CreateRenderPipelineAsync(
            &desc, wgpu::CallbackMode::AllowProcessEvents,
            [slot, member, device = context.device()](wgpu::CreatePipelineAsyncStatus status, wgpu::RenderPipeline pipeline,
                                                      wgpu::StringView msg) {
                if (status == wgpu::CreatePipelineAsyncStatus::Success && pipeline) {
                    gpu::retainPipeline(device, pipeline); // the next render job's identical variant is Dawn's at once
                    (*slot).*member = std::move(pipeline);
                } else {
                    slot->failed = true;
                    log::warn("procedural: a compiled-materials pipeline failed, programs stay interpreted: {}",
                              gpu::Context::toString(msg));
                }
                if (--slot->pending == 0 && !slot->failed) {
                    log::info("procedural: compiled material programs ready after {:.1f} ms (on Dawn's workers)",
                              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - slot->started)
                                  .count());
                }
            });
    };
    make(wgpu::CullMode::Back, "procedural-opaque-compiled", &MaterialVariant::cull);
    make(wgpu::CullMode::None, "procedural-opaque-twosided-compiled", &MaterialVariant::noCull);
    make(wgpu::CullMode::Back, "procedural-unlit-compiled", &MaterialVariant::unlitCull);
    make(wgpu::CullMode::None, "procedural-unlit-twosided-compiled", &MaterialVariant::unlitNoCull);
    make(wgpu::CullMode::Back, "procedural-slab-compiled", &MaterialVariant::slab);
    make(wgpu::CullMode::Back, "procedural-opaque-compiled-plain", &MaterialVariant::cullPlain);
    make(wgpu::CullMode::None, "procedural-opaque-twosided-compiled-plain", &MaterialVariant::noCullPlain);
    make(wgpu::CullMode::Back, "procedural-unlit-compiled-plain", &MaterialVariant::unlitCullPlain);
    make(wgpu::CullMode::None, "procedural-unlit-twosided-compiled-plain", &MaterialVariant::unlitNoCullPlain);
}

Result<void> ProceduralRenderer::reload() {
    auto module = impl_->shaders.load("procedural.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    if (auto r = impl_->createPipelines(*module); !r) {
        return r;
    }
    impl_->procSource = impl_->shaders.loadSource("procedural.wgsl").value_or(std::string()); // ADR-1493
    impl_->materialVariant.reset(); // a reload changes the source every variant was spliced into
    impl_->materialVariants.clear();
    impl_->materialVariantOrder.clear();
    // The pipelines kept alive for the next renderer were made from the source this reload replaced: let them go now
    // rather than at the cap (any still wanted is made again from the new source).
    gpu::releaseRetainedPipelines(impl_->context.device());
    auto points = impl_->shaders.load("points.wgsl");
    if (!points) {
        return std::unexpected(points.error());
    }
    if (auto r = impl_->createComputePipeline(*points); !r) {
        return r;
    }
    auto cull = impl_->shaders.load("cull.wgsl");
    if (!cull) {
        return std::unexpected(cull.error());
    }
    if (auto r = impl_->createCullPipelines(*cull); !r) {
        return r;
    }
    auto generator = impl_->shaders.load("generator.wgsl");
    if (!generator) {
        return std::unexpected(generator.error());
    }
    if (auto r = impl_->createGeneratorPipeline(*generator); !r) {
        return r;
    }
    auto strandModule = impl_->shaders.load("fiber_strands.wgsl");
    if (!strandModule) {
        return std::unexpected(strandModule.error());
    }
    return impl_->createStrandPipeline(*strandModule);
}

Result<void> ProceduralRenderer::Impl::createStrandPipeline(const wgpu::ShaderModule& module) {
    if (startingPipelines) {
        return makeCompute(strandPipelineLayout, module, "cs_fiber_strands", "procedural-fiber-strands", &strandPipeline)
            .transform([](auto&&) {});
    }
    auto pipeline = makeCompute(strandPipelineLayout, module, "cs_fiber_strands", "procedural-fiber-strands");
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    strandPipeline = *pipeline;
    return {};
}

void ProceduralRenderer::Impl::ensureStrandGroup(ObjectState& state, const wgpu::Buffer& records,
                                                 std::uint64_t recordBytes) {
    const auto& device = context.device();
    if (!state.strandUniforms) {
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-fiber-strand-params";
        desc.size = sizeof(FiberStrandUniforms);
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        state.strandUniforms = device.CreateBuffer(&desc);
        state.strandGroup = nullptr;
    }
    if (state.strandGroup && state.strandGroupRecords.Get() == records.Get() &&
        state.strandGroupStrands.Get() == state.strands.Get()) {
        return;
    }
    std::array<wgpu::BindGroupEntry, 5> entries{};
    entries[0].binding = 0;
    entries[0].buffer = state.strandUniforms;
    entries[0].size = sizeof(FiberStrandUniforms);
    entries[1].binding = 1;
    entries[1].buffer = records;
    entries[1].size = recordBytes;
    entries[2].binding = 2;
    entries[2].buffer = state.strands;
    entries[2].size = state.strandBytes;
    entries[3].binding = 3;
    entries[3].buffer = fieldBlock;
    entries[3].size = FieldUniforms::kBufferSize;
    entries[4].binding = 15;
    entries[4].buffer = gridTable;
    entries[4].size = FieldUniforms::kGridBufferSize;
    wgpu::BindGroupDescriptor desc{};
    desc.label = "procedural-fiber-strand-group";
    desc.layout = strandLayout;
    desc.entryCount = entries.size();
    desc.entries = entries.data();
    state.strandGroup = device.CreateBindGroup(&desc);
    state.strandGroupRecords = records;
    state.strandGroupStrands = state.strands;
}

Result<void> ProceduralRenderer::Impl::createGeneratorPipeline(const wgpu::ShaderModule& module) {
    auto pipeline = makeCompute(generatorPipelineLayout, module, "cs_generate", "procedural-generator");
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    generatorPipeline = *pipeline;
    auto tiles = makeCompute(generatorPipelineLayout, module, "cs_generate_tiles", "procedural-generator-tiles");
    if (!tiles) {
        return std::unexpected(tiles.error());
    }
    generatorTilesPipeline = *tiles; // ADR-1950
    auto contours = makeCompute(generatorPipelineLayout, module, "cs_tile_contours", "procedural-generator-contours");
    if (!contours) {
        return std::unexpected(contours.error());
    }
    generatorContourPipeline = *contours; // ADR-1970
    return {};
}

void ProceduralRenderer::Impl::ensureGeneratorState(ObjectState& state) {
    const auto& device = context.device();
    if (!state.generatorUniforms) {
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-generator-params";
        desc.size = sizeof(GeneratorUniforms);
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        state.generatorUniforms = device.CreateBuffer(&desc);
        desc.label = "procedural-generator-tile-params";
        desc.size = sizeof(GeneratorTileUniforms);
        state.generatorTileUniforms = device.CreateBuffer(&desc);
        state.generatorGroup = nullptr;
    }
    if (!state.generatorGroup || state.generatorGroupTarget.Get() != state.instances.Get()) {
        std::array<wgpu::BindGroupEntry, 3> entries{};
        entries[0].binding = 0;
        entries[0].buffer = state.generatorUniforms;
        entries[0].size = sizeof(GeneratorUniforms);
        entries[1].binding = 1;
        entries[1].buffer = state.instances;
        entries[1].size = state.instanceBytes;
        entries[2].binding = 2;
        entries[2].buffer = state.generatorTileUniforms;
        entries[2].size = sizeof(GeneratorTileUniforms);
        wgpu::BindGroupDescriptor desc{};
        desc.label = "procedural-generator-group";
        desc.layout = generatorLayout;
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        state.generatorGroup = device.CreateBindGroup(&desc);
        state.generatorGroupTarget = state.instances;
    }
}

GeneratorUniforms packGenerator(const scene::ProceduralGeometry& object, const scene::GeneratorWindow& window) {
    const scene::GeneratorSpec& g = object.distribution.generator;
    const scene::GeneratorVariation v = object.generatorVariation();
    GeneratorUniforms u{};
    u.genToObject = object.distributionTransform.matrix();
    const glm::quat r = object.distributionTransform.rotation;
    u.rotation = glm::vec4(r.x, r.y, r.z, r.w);
    u.scaleInfo = glm::vec4(object.distributionTransform.scale, 0.0f);
    u.window = glm::ivec4(window.originX, window.originZ, window.countX, window.countZ);
    const scene::GeneratorRegionCells cells = scene::generatorRegionCells(g);
    u.region = glm::ivec4(cells.minX, cells.minZ, cells.maxX, cells.maxZ);
    const auto presence = static_cast<std::uint32_t>(std::lround(std::clamp(g.presence, 0.0f, 1.0f) * 65535.0f));
    const auto contrast =
        static_cast<std::uint32_t>(std::lround(std::clamp(g.clusterContrast, 0.0f, 1.0f) * 65535.0f));
    u.hashing = glm::uvec4(object.variation.seed, presence, static_cast<std::uint32_t>(scene::generatorClusterCells(g)),
                           contrast);
    u.flags = glm::uvec4(g.bounded ? 1u : 0u, (g.bounded && g.regionRadius > 0.0f) ? 1u : 0u, 0u, 0u);
    u.cell = glm::vec4(g.cellSize, g.jitter, g.sizeMin, g.sizeMax);
    u.shape = glm::vec4(g.tilt, v.valueRandom, v.emissiveRandom, v.emissiveSparsity);
    u.ground = glm::vec4(g.groundHeight, g.groundAmplitude, g.groundFrequency, std::bit_cast<float>(g.groundSeed));
    u.disc = glm::vec4((g.regionMin.x + g.regionMax.x) * 0.5f, (g.regionMin.y + g.regionMax.y) * 0.5f, g.regionRadius,
                       0.0f);
    return u;
}

GeneratorTileUniforms packGeneratorTiles(const scene::ProceduralGeometry& object, const glm::vec3& cameraGen,
                                         float reach, const scene::TileDynamics& dyn, float time) {
    const scene::GeneratorSpec& g = object.distribution.generator;
    const scene::TileTerrainSpec& t = g.tiles;
    GeneratorTileUniforms u{};
    u.a = glm::vec4(t.continentWavelength, t.landThreshold, t.shoreBand, t.inlandBand);
    u.b = glm::vec4(t.seaLevel, t.seaDepth, t.shoreRise, t.hillWavelength);
    u.c = glm::vec4(t.hillHeight, static_cast<float>(t.hillOctaves), t.hillWarp, t.warpWavelength);
    u.d = glm::vec4(t.hillLow, t.hillHigh, t.crownThreshold, t.crownFlatten);
    u.e = glm::vec4(t.regionWavelength, t.regionVariation, t.pathWidth, t.pathLift);
    const scene::GeneratorTileHole hole = scene::generatorTileHole(g, cameraGen, reach);
    const auto points = static_cast<std::uint32_t>(std::min(t.path.size(), scene::kMaxTilePathPoints));
    u.info = glm::uvec4(t.seed, points, static_cast<std::uint32_t>(scene::generatorTileChildren(g)),
                        hole.valid ? 1u : 0u);
    u.hole = glm::ivec4(hole.minX, hole.minZ, hole.maxX, hole.maxZ);
    // ADR-1995: the morph toward the coarser ring, by the camera's distance (generatorTileMorph). The samples per side
    // at the morph pitch are 0 when that pitch is the tile's own sampling pitch (the tile itself is its contribution).
    std::int32_t morphRatio = 0;
    std::int32_t morphSamples = 0;
    if (g.morphWidth > 0.0f) {
        morphRatio = g.morphRatio;
        const std::int32_t own = scene::generatorTileChildren(g);
        const float ownPitch = g.cellSize / static_cast<float>(own);
        if (g.morphPitch > 0.0f && std::abs(g.morphPitch - ownPitch) > 1e-4f * ownPitch) {
            morphSamples = static_cast<std::int32_t>(std::lround(g.cellSize / g.morphPitch));
        }
        const float half = g.viewDistance * std::clamp(reach, 0.0f, 1.0f);
        const float r1 = (std::ceil(half / g.cellSize) - 0.5f) * g.cellSize;
        u.morphBand = glm::vec4(r1 - g.morphWidth, r1, cameraGen.x, cameraGen.z);
        u.morph2.x = g.morphPitch > 0.0f ? g.morphPitch : ownPitch;
    }
    u.morph = glm::ivec4(morphRatio, morphSamples, g.childrenMin ? 1 : 0, 0); // z: ADR-1953 children at the lowest
    u.skirt = glm::vec4(g.skirt, std::max(object.source.size.y * object.sourceTransform.scale.y, 1e-4f),
                        g.omitWater ? 1.0f : 0.0f, g.omitBelow); // zw: ADR-1966 omit water cells, omit below
    // ADR-1965: the rivers, ponds and dry valleys. The spec is validated against these caps; the min()s only guard.
    const auto put = [](auto& pool, std::uint32_t i, glm::vec2 p) {
        glm::vec4& lane = pool[i / 2];
        if ((i & 1u) == 0u) {
            lane.x = p.x;
            lane.y = p.y;
        } else {
            lane.z = p.x;
            lane.w = p.y;
        }
    };
    const auto widened = [](const std::vector<glm::vec2>& line, float half) {
        glm::vec2 lo(1e30f);
        glm::vec2 hi(-1e30f);
        for (const glm::vec2& p : line) {
            lo = glm::min(lo, p);
            hi = glm::max(hi, p);
        }
        return glm::vec4(lo.x - half, lo.y - half, hi.x + half, hi.y + half);
    };
    const std::size_t rivers = std::min(t.rivers.size(), scene::kMaxTileRivers);
    std::uint32_t pool = 0;
    std::size_t riverCount = 0;
    for (std::size_t i = 0; i < rivers; ++i) {
        const scene::TileRiver& r = t.rivers[i];
        const auto n = static_cast<std::uint32_t>(std::min(r.points.size(), scene::kMaxTileRiverPoints));
        if (pool + n > scene::kMaxTileRiverPool) break;
        u.riverInfo[i] = glm::vec4(static_cast<float>(pool), static_cast<float>(n), r.width, r.valleyWidth);
        u.riverLevel[i] = glm::vec4(scene::tileRiverSourceLevel(t, i), scene::tileRiverMouthLevel(t),
                                    scene::tileRiverLength(t, i), r.lip);
        u.riverStep[static_cast<glm::length_t>(i)] = r.step; // ADR-1999
        u.riverBounds[i] = widened(r.points, 0.5f * r.valleyWidth + 1.0f);
        for (std::uint32_t k = 0; k < n; ++k) put(u.riverPts, pool + k, r.points[k]);
        pool += n;
        riverCount = i + 1;
    }
    const std::size_t ponds = std::min(t.ponds.size(), scene::kMaxTilePonds);
    for (std::size_t i = 0; i < ponds; ++i) {
        const scene::TilePond& p = t.ponds[i];
        u.ponds[i] = glm::vec4(p.centre.x, p.centre.y, p.radius, p.basinWidth);
        u.pondB[i] = glm::vec4(scene::tilePondLevel(t, i), p.shoreNoise, p.lip, p.step); // ADR-1999: the bank
    }
    const std::size_t valleys = std::min(t.valleys.size(), scene::kMaxTileValleys);
    pool = 0;
    std::size_t valleyCount = 0;
    for (std::size_t i = 0; i < valleys; ++i) {
        const scene::TileValley& v = t.valleys[i];
        const auto n = static_cast<std::uint32_t>(v.points.size());
        if (pool + n > scene::kMaxTileValleyPool) break;
        u.valleyInfo[i] = glm::vec4(static_cast<float>(pool), static_cast<float>(n), v.valleyWidth, v.depth);
        u.valleyB[i] = widened(v.points, 0.5f * v.valleyWidth + 1.0f);
        u.valleyFrac[i / 4][static_cast<glm::length_t>(i % 4)] = v.depthFraction;
        for (std::uint32_t k = 0; k < n; ++k) put(u.valleyPts, pool + k, v.points[k]);
        pool += n;
        valleyCount = i + 1;
    }
    u.water0 = glm::vec4(static_cast<float>(riverCount), static_cast<float>(ponds), static_cast<float>(valleyCount),
                         t.heightScale);
    // ADR-1992: the ridges and rises
    pool = 0;
    std::size_t ridgeCount = 0;
    for (std::size_t i = 0; i < std::min(t.ridges.size(), scene::kMaxTileRidges); ++i) {
        const scene::TileRidge& r = t.ridges[i];
        const auto n = static_cast<std::uint32_t>(std::min(r.points.size(), scene::kMaxTileRidgePoints));
        if (pool + n > scene::kMaxTileRidgePool) break;
        u.ridgeInfo[i] = glm::vec4(static_cast<float>(pool), static_cast<float>(n), r.width, r.height);
        u.ridgeNoise[i / 4][static_cast<glm::length_t>(i % 4)] = r.noise; // ADR-1994
        u.ridgeB[i] = widened(r.points, 0.5f * r.width + 1.0f);
        for (std::uint32_t k = 0; k < n; ++k) put(u.ridgePts, pool + k, r.points[k]);
        pool += n;
        ridgeCount = i + 1;
    }
    const std::size_t rises = std::min(t.rises.size(), scene::kMaxTileRises);
    for (std::size_t i = 0; i < rises; ++i) {
        const scene::TileRise& r = t.rises[i];
        u.rises[i] = glm::vec4(r.centre.x, r.centre.y, r.radius, r.edge);
        u.riseH[i / 4][static_cast<glm::length_t>(i % 4)] = r.height;
        u.riseNoise[i / 4][static_cast<glm::length_t>(i % 4)] = r.noise; // ADR-1994
    }
    u.land0 = glm::vec4(static_cast<float>(ridgeCount), static_cast<float>(rises), t.bankWidth, 0.0f);
    for (std::uint32_t i = 0; i < points; ++i) {
        glm::vec4& lane = u.path[i / 2];
        if ((i & 1u) == 0u) {
            lane.x = t.path[i].x;
            lane.y = t.path[i].y;
        } else {
            lane.z = t.path[i].x;
            lane.w = t.path[i].y;
        }
    }
    // ADR-1970: the contour edges (the second kernel runs when the interval is above 0).
    u.ring1.z = g.contours ? dyn.contourInterval : 0.0f; // ADR-1966: a layer's opt-out
    u.ring1.w = dyn.contourOffset;
    u.morph2.y = dyn.contourFade; // ADR-1995
    // ADR-1953: the moving ground. Inactive, every lane stays 0 and the kernel skips it: the static ground.
    if (dyn.active()) {
        const std::size_t waveCount = std::min(dyn.waves.size(), scene::kMaxTileWaves);
        const std::vector<scene::TileEvent> events = dyn.eventsAt(time);
        u.dyn = glm::vec4(time, dyn.amplitude, static_cast<float>(waveCount), static_cast<float>(events.size()));
        u.breath = glm::vec4(dyn.breathingAmplitude, dyn.breathingPeriod, dyn.breathingWavelength, 1.0f);
        u.roll = glm::vec4(dyn.rolling.x, dyn.rolling.y, 0.0f, 0.0f);
        u.ring0 = glm::vec4(dyn.rings.amplitude, dyn.rings.speed, dyn.rings.wavelength, dyn.rings.width);
        u.ring1.x = dyn.rings.decay;
        u.ring1.y = dyn.rings.crest;
        u.waterMotion = glm::vec4(dyn.riverWaves, dyn.pondWaves, dyn.riverDriftAmplitude, dyn.riverDriftWavelength);
        u.waterMotion2 = glm::vec4(dyn.riverDriftSpeed, 0.0f, 0.0f, 0.0f); // ADR-1965
        for (std::size_t i = 0; i < waveCount; ++i) {
            const scene::TileWave& w = dyn.waves[i];
            const float a = w.direction * (6.28318530717958647692f / 360.0f);
            u.waves[i * 3] = glm::vec4(w.circular ? 1.0f : 0.0f, w.amplitude, w.wavelength, w.speed);
            u.waves[i * 3 + 1] = w.circular ? glm::vec4(w.centre.x, w.centre.y, w.sharpness, w.crest)
                                            : glm::vec4(std::cos(a), std::sin(a), w.sharpness, w.crest);
            u.waves[i * 3 + 2] = glm::vec4(w.onLand, w.onWater, w.phase, 0.0f);
        }
        for (std::size_t i = 0; i < events.size(); ++i) {
            u.events[i] = glm::vec4(events[i].position.x, events[i].position.y, events[i].time, events[i].strength);
        }
        const std::vector<scene::TileEvent> springs = dyn.springsAt(time); // ADR-1954
        u.spring0 = glm::vec4(dyn.spring.depth, dyn.spring.frequency, dyn.spring.damping, dyn.spring.rippleSpeed);
        u.spring1 = glm::vec4(dyn.spring.rippleRadius, static_cast<float>(springs.size()),
                              std::clamp(dyn.spring.glowRadius, 1e-3f, dyn.spring.rippleRadius), 0.0f); // ADR-1960
        for (std::size_t i = 0; i < springs.size(); ++i) {
            u.springs[i] = glm::vec4(springs[i].position.x, springs[i].position.y, springs[i].time, springs[i].strength);
        }
    }
    return u;
}

glm::vec3 generatorCameraSpace(const scene::ProceduralGeometry& object, const glm::mat4& objectMatrix,
                               const glm::vec3& cameraWorld) {
    const glm::mat4 toWorld = objectMatrix * object.distributionTransform.matrix();
    return glm::vec3(glm::inverse(toWorld) * glm::vec4(cameraWorld, 1.0f));
}

scene::GeneratorWindow ProceduralRenderer::generatorWindow(const std::string& name) const {
    const auto it = impl_->objects.find(name);
    if (it == impl_->objects.end() || it->second.generatorFrame != impl_->frame) {
        return {};
    }
    return it->second.generatorWindow;
}

void ProceduralRenderer::setViewport(std::uint32_t width, std::uint32_t height) {
    impl_->viewportWidth = std::max(width, 1u);
    impl_->viewportHeight = std::max(height, 1u);
}

void ProceduralRenderer::setShadowViews(std::span<const FrustumPlanes> views) {
    // Kept rather than uploaded here: update() has to know the count before it decides which
    // objects build a shadow list at all, and the upload is one write it can make beside the rest.
    impl_->shadowViewPlanes.assign(views.begin(),
                                   views.begin() + static_cast<std::ptrdiff_t>(
                                                       std::min<std::size_t>(views.size(), kMaxShadowCullViews)));
}

template <std::size_t N>
bool ProceduralRenderer::Impl::landed(std::array<std::shared_ptr<gpu::BackgroundPipeline>, N>& slots, const char* what) {
    for (const auto& slot : slots) {
        if (!slot->done) {
            return false;
        }
    }
    for (const auto& slot : slots) {
        if (slot->failed) {
            if (!backgroundFailed) {
                log::warn("procedural: the {} pipelines failed in the background ({}); those surfaces keep their fallback",
                          what, slot->error);
            }
            backgroundFailed = true;
            return false;
        }
    }
    return true;
}

bool ProceduralRenderer::Impl::ensureUnlitPipelines() {
    if (pipelineUnlitCull && pipelineUnlitNoCull && pipelineUnlitCullPlain && pipelineUnlitNoCullPlain) {
        return true;
    }
    if (!litModule) {
        return false;
    }
    if (deferPipelines) { // ADR-1805: the surfaces take the full path (the same colour within a level) meanwhile
        if (!unlitBackground[0]) {
            for (auto& slot : unlitBackground) {
                slot = std::make_shared<gpu::BackgroundPipeline>();
            }
            static_cast<void>(createPipeline(litModule, true, false, nullptr, "fs_proc_unlit", unlitBackground[0]));
            static_cast<void>(createPipeline(litModule, false, false, nullptr, "fs_proc_unlit", unlitBackground[1]));
            static_cast<void>(createPipeline(litModule, true, false, nullptr, "fs_proc_unlit", unlitBackground[2],
                                             nullptr, true)); // ADR-2237
            static_cast<void>(createPipeline(litModule, false, false, nullptr, "fs_proc_unlit", unlitBackground[3],
                                             nullptr, true));
            return false;
        }
        if (!landed(unlitBackground, "unlit fast-path")) {
            return false;
        }
        pipelineUnlitCull = unlitBackground[0]->pipeline;
        pipelineUnlitNoCull = unlitBackground[1]->pipeline;
        pipelineUnlitCullPlain = unlitBackground[2]->pipeline;
        pipelineUnlitNoCullPlain = unlitBackground[3]->pipeline;
        return true;
    }
    auto cull = createPipeline(litModule, true, false, nullptr, "fs_proc_unlit");
    auto noCull = createPipeline(litModule, false, false, nullptr, "fs_proc_unlit");
    auto cullPlain = createPipeline(litModule, true, false, nullptr, "fs_proc_unlit", nullptr, nullptr, true);
    auto noCullPlain = createPipeline(litModule, false, false, nullptr, "fs_proc_unlit", nullptr, nullptr, true);
    for (const auto* r : {&cull, &noCull, &cullPlain, &noCullPlain}) {
        if (!*r) {
            log::warn("procedural: the unlit fast-path pipelines failed ({}); unlit surfaces take the full path",
                      r->error().message);
            unlitFastEnabled = false;
            return false;
        }
    }
    pipelineUnlitCull = *cull;
    pipelineUnlitNoCull = *noCull;
    pipelineUnlitCullPlain = *cullPlain;
    pipelineUnlitNoCullPlain = *noCullPlain;
    for (const auto& p : {pipelineUnlitCull, pipelineUnlitNoCull, pipelineUnlitCullPlain, pipelineUnlitNoCullPlain}) {
        retainOnDemand(context.device(), p); // the next renderer's identical pipeline is Dawn's at once
    }
    return true;
}

bool ProceduralRenderer::Impl::ensureRefractPipelines() {
    if (pipelineRefractCull && pipelineRefractNoCull && pipelineRefractDepth && pipelineRefractDepthCull) {
        return true;
    }
    if (!litModule) {
        return false;
    }
    // The depth lay-down: the depth prepass's stages, inside a pass with the scene's colour targets, writing none.
    VertexLayoutStorage vertex;
    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, colorFormat, nullptr, wgpu::ColorWriteMask::None, wgpu::ColorWriteMask::None);
    wgpu::FragmentState fragment{};
    fragment.module = litModule;
    fragment.entryPoint = "fs_proc_depth";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = colorTargets.data();
    wgpu::DepthStencilState depth{};
    depth.format = depthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::True;
    depth.depthCompare = wgpu::CompareFunction::Less;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "procedural-refract-depth";
    desc.layout = pipelineLayout;
    desc.vertex.module = litModule;
    desc.vertex.entryPoint = "vs_proc_depth";
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex.layout;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = sampleCount;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    if (deferPipelines) { // ADR-1805: the refraction phase stays off (the surfaces draw opaque, as at Low) meanwhile
        if (!refractBackground[0]) {
            for (auto& slot : refractBackground) {
                slot = std::make_shared<gpu::BackgroundPipeline>();
            }
            static_cast<void>(createPipeline(litModule, true, false, nullptr, "fs_proc_refract", refractBackground[0]));
            static_cast<void>(createPipeline(litModule, false, false, nullptr, "fs_proc_refract", refractBackground[1]));
            gpu::startBackgroundRenderPipeline(context.device(), &desc, refractBackground[2]);
            desc.label = "procedural-refract-depth-cull"; // ADR-3365
            desc.primitive.cullMode = wgpu::CullMode::Back;
            gpu::startBackgroundRenderPipeline(context.device(), &desc, refractBackground[3]);
            return false;
        }
        if (!landed(refractBackground, "refraction")) {
            return false;
        }
        pipelineRefractCull = refractBackground[0]->pipeline;
        pipelineRefractNoCull = refractBackground[1]->pipeline;
        pipelineRefractDepth = refractBackground[2]->pipeline;
        pipelineRefractDepthCull = refractBackground[3]->pipeline;
        return true;
    }
    auto cull = createPipeline(litModule, true, false, nullptr, "fs_proc_refract");
    auto noCull = createPipeline(litModule, false, false, nullptr, "fs_proc_refract");
    if (!cull || !noCull) {
        log::warn("procedural: the refraction pipelines failed ({}); refractive surfaces draw opaque",
                  !cull ? cull.error().message : noCull.error().message);
        return false;
    }
    pipelineRefractCull = *cull;
    pipelineRefractNoCull = *noCull;
    retainOnDemand(context.device(), pipelineRefractCull);
    retainOnDemand(context.device(), pipelineRefractNoCull);
    context.device().PushErrorScope(wgpu::ErrorFilter::Validation);
    pipelineRefractDepth = gpu::createRenderPipeline(context.device(), &desc);
    desc.label = "procedural-refract-depth-cull"; // ADR-3365
    desc.primitive.cullMode = wgpu::CullMode::Back;
    pipelineRefractDepthCull = gpu::createRenderPipeline(context.device(), &desc);
    std::string error;
    auto future = context.device().PopErrorScope(
        wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
            if (type != wgpu::ErrorType::NoError) {
                error = gpu::Context::toString(msg);
            }
        });
    context.waitFor(future);
    if (!error.empty() || !pipelineRefractDepth || !pipelineRefractDepthCull) {
        log::warn("procedural: the refraction depth pipeline failed ({}); refractive surfaces draw opaque", error);
        pipelineRefractDepth = nullptr;
        pipelineRefractDepthCull = nullptr;
        return false;
    }
    return true;
}

Result<void> ProceduralRenderer::Impl::createPipelines(const wgpu::ShaderModule& module, bool start) {
    litModule = module; // ADR-1603: the refraction pipelines are built from it on demand
    unlitBackground = {}; // ADR-1805: a background build for the old module lands in its own slots, unread
    refractBackground = {};
    backgroundFailed = false;
    pipelineUnlitCull = nullptr; // ADR-1673: likewise
    pipelineUnlitNoCull = nullptr;
    pipelineUnlitCullPlain = nullptr; // ADR-2237
    pipelineUnlitNoCullPlain = nullptr;
    pipelineRefractCull = nullptr;
    pipelineRefractNoCull = nullptr;
    pipelineRefractDepth = nullptr;
    pipelineRefractDepthCull = nullptr;
    if (start) {
        // ADR-1562: the heaviest pipelines in the renderer; compiled in parallel with everything after them.
        for (auto r : {createPipeline(module, true, false, &pipelineCull), createPipeline(module, false, false, &pipelineNoCull),
                       createPipeline(module, false, true, &pipelineDepth),
                       createPipeline(module, true, true, &pipelineDepthCull), // ADR-3365
                       createPipeline(module, true, true, &pipelineDepthCullPlain, nullptr, nullptr, nullptr, true),
                       // ADR-2237: the plain-mesh twins
                       createPipeline(module, true, false, &pipelineCullPlain, nullptr, nullptr, nullptr, true),
                       createPipeline(module, false, false, &pipelineNoCullPlain, nullptr, nullptr, nullptr, true),
                       createPipeline(module, false, true, &pipelineDepthPlain, nullptr, nullptr, nullptr, true),
                       createWirePipeline(module, true, &pipelineWire),
                       createWirePipeline(module, false, &pipelineWireXray),
                       createPipeline(module, true, false, &pipelineSlab, nullptr, nullptr, "vs_slab"),
                       createPipeline(module, true, true, &pipelineSlabDepth, nullptr, nullptr, "vs_slab_depth"),
                       createPipeline(module, true, true, &pipelineSlabShadow, nullptr, nullptr, "vs_slab_shadow")}) {
            if (!r) return std::unexpected(r.error());
        }
        return {};
    }
    auto cull = createPipeline(module, true);
    if (!cull) return std::unexpected(cull.error());
    auto noCull = createPipeline(module, false);
    if (!noCull) return std::unexpected(noCull.error());
    auto depthOnly = createPipeline(module, false, true);
    if (!depthOnly) return std::unexpected(depthOnly.error());
    pipelineCull = *cull;
    pipelineNoCull = *noCull;
    pipelineDepth = *depthOnly;
    // ADR-3365
    auto depthCull = createPipeline(module, true, true);
    if (!depthCull) return std::unexpected(depthCull.error());
    auto depthCullPlain = createPipeline(module, true, true, nullptr, nullptr, nullptr, nullptr, true);
    if (!depthCullPlain) return std::unexpected(depthCullPlain.error());
    pipelineDepthCull = *depthCull;
    pipelineDepthCullPlain = *depthCullPlain;
    // ADR-2237: the plain-mesh twins
    auto cullPlain = createPipeline(module, true, false, nullptr, nullptr, nullptr, nullptr, true);
    if (!cullPlain) return std::unexpected(cullPlain.error());
    auto noCullPlain = createPipeline(module, false, false, nullptr, nullptr, nullptr, nullptr, true);
    if (!noCullPlain) return std::unexpected(noCullPlain.error());
    auto depthPlain = createPipeline(module, false, true, nullptr, nullptr, nullptr, nullptr, true);
    if (!depthPlain) return std::unexpected(depthPlain.error());
    pipelineCullPlain = *cullPlain;
    pipelineNoCullPlain = *noCullPlain;
    pipelineDepthPlain = *depthPlain;
    auto wire = createWirePipeline(module, true);
    if (!wire) return std::unexpected(wire.error());
    auto xray = createWirePipeline(module, false);
    if (!xray) return std::unexpected(xray.error());
    pipelineWire = *wire;
    pipelineWireXray = *xray;
    // ADR-1959: the slab fast path's three
    auto slab = createPipeline(module, true, false, nullptr, nullptr, nullptr, "vs_slab");
    if (!slab) return std::unexpected(slab.error());
    auto slabDepth = createPipeline(module, true, true, nullptr, nullptr, nullptr, "vs_slab_depth");
    if (!slabDepth) return std::unexpected(slabDepth.error());
    auto slabShadow = createPipeline(module, true, true, nullptr, nullptr, nullptr, "vs_slab_shadow");
    if (!slabShadow) return std::unexpected(slabShadow.error());
    pipelineSlab = *slab;
    pipelineSlabDepth = *slabDepth;
    pipelineSlabShadow = *slabShadow;
    return {};
}

// ADR-1073: the line pipeline. Its own vertex layout (scene::WireEdgeVertex), the surface's bind groups.
// Colour and emission blend; the normal, velocity and identifier targets keep the surface's.
Result<wgpu::RenderPipeline> ProceduralRenderer::Impl::createWirePipeline(const wgpu::ShaderModule& module,
                                                                          bool occlude,
                                                                          wgpu::RenderPipeline* startInto) {
    std::array<wgpu::VertexAttribute, 5> attributes{};
    const std::array<std::pair<wgpu::VertexFormat, std::uint64_t>, 5> fields{{
        {wgpu::VertexFormat::Float32x3, offsetof(scene::WireEdgeVertex, position)},
        {wgpu::VertexFormat::Float32x3, offsetof(scene::WireEdgeVertex, normal)},
        {wgpu::VertexFormat::Float32x2, offsetof(scene::WireEdgeVertex, corner)},
        {wgpu::VertexFormat::Float32x3, offsetof(scene::WireEdgeVertex, otherPosition)},
        {wgpu::VertexFormat::Float32x3, offsetof(scene::WireEdgeVertex, otherNormal)},
    }};
    for (std::uint32_t i = 0; i < attributes.size(); ++i) {
        attributes[i].format = fields[i].first;
        attributes[i].offset = fields[i].second;
        attributes[i].shaderLocation = i;
    }
    wgpu::VertexBufferLayout layout{};
    layout.arrayStride = sizeof(scene::WireEdgeVertex);
    layout.stepMode = wgpu::VertexStepMode::Vertex;
    layout.attributeCount = attributes.size();
    layout.attributes = attributes.data();

    wgpu::BlendState blend{};
    blend.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
    blend.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    blend.color.operation = wgpu::BlendOperation::Add;
    blend.alpha.srcFactor = wgpu::BlendFactor::One;
    blend.alpha.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    blend.alpha.operation = wgpu::BlendOperation::Add;
    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, colorFormat, &blend, wgpu::ColorWriteMask::None);
    colorTargets[3].writeMask = wgpu::ColorWriteMask::All; // the emission target: the line blooms
    colorTargets[3].blend = &blend;
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = "fs_proc_wire";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = colorTargets.data();
    wgpu::DepthStencilState depth{};
    depth.format = depthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::False;
    depth.depthCompare = occlude ? wgpu::CompareFunction::LessEqual : wgpu::CompareFunction::Always;

    const char* label = occlude ? "procedural-wire" : "procedural-wire-xray";
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = label;
    desc.layout = pipelineLayout;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_proc_wire";
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &layout;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = sampleCount;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    const auto& device = context.device();
    if (startInto != nullptr) {
        gpu::startRenderPipeline(device, &desc, startInto);
        return wgpu::RenderPipeline{};
    }
    device.PushErrorScope(wgpu::ErrorFilter::Validation);
    wgpu::RenderPipeline pipeline = gpu::createRenderPipeline(device, &desc);
    std::string error;
    auto future = device.PopErrorScope(
        wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
            if (type != wgpu::ErrorType::NoError) {
                error = gpu::Context::toString(msg);
            }
        });
    context.waitFor(future);
    if (!error.empty() || !pipeline) {
        return fail("pipeline '{}' creation failed: {}", label, error);
    }
    return pipeline;
}

Result<wgpu::ComputePipeline> ProceduralRenderer::Impl::makeCompute(const wgpu::PipelineLayout& layout,
                                                                   const wgpu::ShaderModule& module,
                                                                   const char* entry, const char* label,
                                                                   wgpu::ComputePipeline* startInto) {
    wgpu::ComputePipelineDescriptor desc{};
    desc.label = label;
    desc.layout = layout;
    desc.compute.module = module;
    desc.compute.entryPoint = entry;
    const auto& device = context.device();
    if (startInto != nullptr) {
        gpu::startComputePipeline(device, &desc, startInto); // ADR-1562
        return wgpu::ComputePipeline{};
    }
    device.PushErrorScope(wgpu::ErrorFilter::Validation);
    wgpu::ComputePipeline pipeline = gpu::createComputePipeline(device, &desc);
    std::string error;
    auto future = device.PopErrorScope(
        wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
            if (type != wgpu::ErrorType::NoError) {
                error = gpu::Context::toString(msg);
            }
        });
    context.waitFor(future);
    if (!error.empty() || !pipeline) {
        return fail("pipeline '{}' creation failed: {}", label, error);
    }
    return pipeline;
}

Result<void> ProceduralRenderer::Impl::createComputePipeline(const wgpu::ShaderModule& module) {
    if (startingPipelines) {
        return makeCompute(computePipelineLayout, module, "cs_effectors", "procedural-effectors", &effectorPipeline)
            .transform([](auto&&) {});
    }
    auto pipeline = makeCompute(computePipelineLayout, module, "cs_effectors", "procedural-effectors");
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    effectorPipeline = *pipeline;
    return {};
}

// The four stages of shaders/cull.wgsl; all four are replaced together so a failed hot reload
// leaves the previous set in place.
Result<void> ProceduralRenderer::Impl::createCullPipelines(const wgpu::ShaderModule& module) {
    auto classify = makeCompute(cullPipelineLayout, module, "cs_cull_classify", "procedural-cull-classify");
    if (!classify) return std::unexpected(classify.error());
    auto reduce = makeCompute(cullPipelineLayout, module, "cs_cull_reduce", "procedural-cull-reduce");
    if (!reduce) return std::unexpected(reduce.error());
    auto top = makeCompute(cullPipelineLayout, module, "cs_cull_top", "procedural-cull-top");
    if (!top) return std::unexpected(top.error());
    auto scatter = makeCompute(cullPipelineLayout, module, "cs_cull_scatter", "procedural-cull-scatter");
    if (!scatter) return std::unexpected(scatter.error());
    cullClassifyPipeline = *classify;
    cullReducePipeline = *reduce;
    cullTopPipeline = *top;
    cullScatterPipeline = *scatter;
    return {};
}

Result<wgpu::RenderPipeline> ProceduralRenderer::Impl::createPipeline(const wgpu::ShaderModule& module, bool cull,
                                                                      bool depthOnly,
                                                                      wgpu::RenderPipeline* startInto,
                                                                      const char* fragmentEntry,
                                                                      std::shared_ptr<gpu::BackgroundPipeline> background,
                                                                      const char* vertexEntry, bool plain) {
    VertexLayoutStorage vertex;
    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, colorFormat, nullptr);
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = fragmentEntry != nullptr ? fragmentEntry : (depthOnly ? "fs_proc_depth" : "fs_proc");
    fragment.targetCount = depthOnly ? 0 : kSceneTargetCount;
    fragment.targets = depthOnly ? nullptr : colorTargets.data();
    wgpu::DepthStencilState depth{};
    depth.format = depthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::True;
    depth.depthCompare = depthOnly ? wgpu::CompareFunction::Less : wgpu::CompareFunction::LessEqual;

    const bool unlitEntry = fragmentEntry != nullptr && std::string_view(fragmentEntry) == "fs_proc_unlit";
    const char* label = vertexEntry != nullptr ? vertexEntry
                        : unlitEntry ? (cull ? "procedural-unlit" : "procedural-unlit-twosided")
                        : fragmentEntry != nullptr ? (cull ? "procedural-refract" : "procedural-refract-twosided")
                        : depthOnly                ? (cull ? "procedural-depth-cull" : "procedural-depth")
                        : (cull ? "procedural-opaque" : "procedural-opaque-twosided");
    const std::string plainLabel = plain ? std::string(label) + "-plain" : std::string(); // ADR-2237
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = plain ? plainLabel.c_str() : label;
    desc.layout = pipelineLayout;
    desc.vertex.module = module;
    // ADR-1491: the depth prepass and shadow passes skip the normal's and the velocity's extra chain evaluations.
    desc.vertex.entryPoint = vertexEntry != nullptr ? vertexEntry : (depthOnly ? "vs_proc_depth" : "vs_proc");
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex.layout;
    const wgpu::ConstantEntry plainConstant = plainVertexConstant(); // ADR-2237
    desc.vertex.constantCount = plain ? 1 : 0;
    desc.vertex.constants = plain ? &plainConstant : nullptr;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    desc.primitive.cullMode = cull ? wgpu::CullMode::Back : wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = depthOnly ? 1 : sampleCount;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;

    const auto& device = context.device();
    if (startInto != nullptr) {
        gpu::startRenderPipeline(device, &desc, startInto);
        return wgpu::RenderPipeline{};
    }
    if (background != nullptr) {
        gpu::startBackgroundRenderPipeline(device, &desc, std::move(background));
        return wgpu::RenderPipeline{};
    }
    device.PushErrorScope(wgpu::ErrorFilter::Validation);
    wgpu::RenderPipeline pipeline = gpu::createRenderPipeline(device, &desc);
    std::string error;
    auto future = device.PopErrorScope(
        wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
            if (type != wgpu::ErrorType::NoError) {
                error = gpu::Context::toString(msg);
            }
        });
    context.waitFor(future);
    if (!error.empty() || !pipeline) {
        return fail("pipeline '{}' creation failed: {}", label, error);
    }
    return pipeline;
}

ProceduralRenderer::Impl::CachedMesh ProceduralRenderer::Impl::uploadMesh(const Result<scene::MeshData>& mesh,
                                                                         const std::string& name) {
    CachedMesh cached;
    if (!mesh) {
        log::warn("procedural '{}': source mesh not generated: {}", name, mesh.error().message);
        return cached;
    }
    if (!mesh->valid()) {
        log::warn("procedural '{}': generated source mesh is invalid", name);
        return cached;
    }
    const auto& device = context.device();
    wgpu::BufferDescriptor vdesc{};
    vdesc.label = "procedural-vertices";
    vdesc.size = mesh->vertices.size() * sizeof(scene::Vertex);
    vdesc.usage = wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc; // ADR-2510
    cached.vertices = device.CreateBuffer(&vdesc);
    gpu::writeBuffer(context.queue(), cached.vertices, 0, mesh->vertices.data(), vdesc.size);
    wgpu::BufferDescriptor idesc{};
    idesc.label = "procedural-indices";
    idesc.size = mesh->indices.size() * sizeof(std::uint32_t);
    idesc.usage = wgpu::BufferUsage::Index | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc; // ADR-2510
    cached.indices = device.CreateBuffer(&idesc);
    gpu::writeBuffer(context.queue(), cached.indices, 0, mesh->indices.data(), idesc.size);
    cached.indexCount = static_cast<std::uint32_t>(mesh->indices.size());
    cached.vertexCount = static_cast<std::uint32_t>(mesh->vertices.size());
    const auto [lo, hi] = mesh->bounds();
    cached.radius = std::max(0.5f * glm::length(hi - lo), 1e-4f);
    cached.cullRadius = sourceCullRadius(lo, hi);
    cached.boundsMin = lo;
    cached.boundsMax = hi;
    return cached;
}

const ProceduralRenderer::Impl::CachedMesh* ProceduralRenderer::Impl::ensureMesh(const scene::ProceduralGeometry& object,
                                                                                 bool mirrored) {
    const std::uint64_t key = object.meshHash ^ (mirrored ? kMirroredKey : 0u);
    auto it = meshes.find(key);
    if (it == meshes.end()) {
        // Point sources are the billboard quad regardless of the generator (the vertex shader
        // builds the camera-facing quad from its XY); everything else goes through makeSourceMesh.
        Result<scene::MeshData> mesh = object.source.kind == scene::PrimitiveKind::Point
                                           ? Result<scene::MeshData>(scene::makePointQuad(object.source.pointSize))
                                           : scene::makeSourceMesh(object.source);
        if (mirrored && mesh) {
            mesh->indices = mirroredWinding(mesh->indices);
        }
        it = meshes.emplace(key, uploadMesh(mesh, object.name)).first;
    }
    it->second.lastUsed = frame;
    return it->second.indexCount > 0 ? &it->second : nullptr;
}

const ProceduralRenderer::Impl::CachedMesh* ProceduralRenderer::Impl::ensureSlabMesh(
    const scene::ProceduralGeometry& object) {
    // Keyed apart from the source meshes: the same box drawn the general way keeps its own six-face mesh.
    const std::uint64_t key = (object.meshHash * 0x9E3779B97F4A7C15ull) ^ 0x51AB51AB51AB51ABull;
    auto it = meshes.find(key);
    if (it == meshes.end()) {
        it = meshes.emplace(key, uploadMesh(Result<scene::MeshData>(scene::makeSlabMesh(object.source.size)),
                                            object.name + "-slab"))
                 .first;
    }
    it->second.lastUsed = frame;
    return it->second.indexCount > 0 ? &it->second : nullptr;
}

const ProceduralRenderer::Impl::WireMesh* ProceduralRenderer::Impl::ensureWireMesh(
    const scene::ProceduralGeometry& object) {
    const scene::WireLines& w = object.material.wire;
    const int mode = w.modeIndex();
    const auto creaseKey = static_cast<std::uint64_t>(std::lround(std::clamp(w.crease, 0.0f, 180.0f) * 10.0f));
    const std::uint64_t key =
        (object.meshHash * 0x9E3779B97F4A7C15ull) ^ (static_cast<std::uint64_t>(mode) << 20) ^ creaseKey;
    auto it = wireMeshes.find(key);
    if (it == wireMeshes.end()) {
        WireMesh wm;
        if (auto mesh = scene::makeSourceMesh(object.source); mesh) {
            const scene::WireEdgeMesh edges = scene::buildWireEdges(*mesh, mode, w.crease);
            if (edges.edgeCount > 0) {
                const auto& device = context.device();
                wgpu::BufferDescriptor vdesc{};
                vdesc.label = "procedural-wire-vertices";
                vdesc.size = edges.vertices.size() * sizeof(scene::WireEdgeVertex);
                vdesc.usage = wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst;
                wm.vertices = device.CreateBuffer(&vdesc);
                gpu::writeBuffer(context.queue(), wm.vertices, 0, edges.vertices.data(), vdesc.size);
                wgpu::BufferDescriptor idesc{};
                idesc.label = "procedural-wire-indices";
                idesc.size = edges.indices.size() * sizeof(std::uint32_t);
                idesc.usage = wgpu::BufferUsage::Index | wgpu::BufferUsage::CopyDst;
                wm.indices = device.CreateBuffer(&idesc);
                gpu::writeBuffer(context.queue(), wm.indices, 0, edges.indices.data(), idesc.size);
                wm.indexCount = static_cast<std::uint32_t>(edges.indices.size());
            }
        } else {
            log::warn("procedural '{}': wire lines: source mesh not generated: {}", object.name,
                      mesh.error().message);
        }
        it = wireMeshes.emplace(key, std::move(wm)).first;
    }
    it->second.lastUsed = frame;
    return it->second.indexCount > 0 ? &it->second : nullptr;
}

std::uint64_t ProceduralRenderer::Impl::lodMeshKey(const scene::ProceduralGeometry& object, int level) const {
    std::uint64_t key = object.meshHash;
    const auto mix = [&key](std::uint64_t v) { key ^= v + 0x9E3779B97F4A7C15ull + (key << 6) + (key >> 2); };
    mix(0x10D0000ull + static_cast<std::uint64_t>(level));
    mix(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(object.lod.impostorSize)));
    mix(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(object.sourceTransform.scale.x)));
    mix(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(object.sourceTransform.scale.y)));
    mix(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(object.sourceTransform.scale.z)));
    return key;
}

void ProceduralRenderer::Impl::prefetchLodChains(const scene::Scene& scene, bool draftCity) {
    std::vector<const scene::ProceduralGeometry*> todo;
    for (const scene::ProceduralGeometry& object : scene.procedurals) {
        if (object.source.kind == scene::PrimitiveKind::Mesh && object.source.assetMesh &&
            object.lod.lodCount > 1 && !meshes.contains(lodMeshKey(object, 1))) {
            todo.push_back(&object);
        } else if (draftCity && object.source.kind == scene::PrimitiveKind::Mesh && object.source.assetMesh &&
                   object.lod.lodCount == 1 && !object.isGenerator() && object.meshHash != 0 &&
                   draftPrefetched.insert(lodMeshKey(object, 1)).second) {
            // ADR-2421: the Draft city's levels, once a mesh, in parallel, before the frame asks for them one at a time.
            todo.push_back(&object);
        }
    }
    if (todo.size() < 2) {
        return; // nothing to overlap; the frame builds it as before
    }
    const auto start = std::chrono::steady_clock::now();
    const unsigned workers =
        std::min<unsigned>(static_cast<unsigned>(todo.size()), std::max(2u, std::thread::hardware_concurrency()));
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (unsigned w = 0; w < workers; ++w) {
        threads.emplace_back([&] {
            for (std::size_t i = next++; i < todo.size(); i = next++) {
                const scene::ProceduralGeometry& o = *todo[i];
                // The result is dropped: the call fills makeLodMesh's chain memo, which the frame reads.
                static_cast<void>(scene::makeLodMesh(o.source, 1, o.lod.impostorSize, o.sourceTransform.scale,
                                                     o.lod.lockBorder, o.lod.thinning));
            }
        });
    }
    for (std::thread& t : threads) {
        t.join();
    }
    log::info("procedural: {} LOD chain(s) built on {} thread(s) in {:.0f} ms (ADR-1814)", todo.size(), workers,
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

const ProceduralRenderer::Impl::CachedMesh* ProceduralRenderer::Impl::ensureLodMesh(const scene::ProceduralGeometry& object,
                                                                                    int level, bool mirrored) {
    if (level <= 0) {
        return ensureMesh(object, mirrored);
    }
    // A cache key of its own: the level and (for the impostor levels) the billboard size are what
    // make the reduced mesh differ from the source's -- and so is the source transform's scale,
    // which is what the impostor is now built at. Two scatter layers over the same asset differ in
    // exactly that: `Composition::flatten` normalises the asset's height onto `sourceTransform`, so
    // a 0.45 m fern layer and a 14 m canopy layer share a `meshHash` and must not share a quad.
    const std::uint64_t key = lodMeshKey(object, level) ^ (mirrored ? kMirroredKey : 0u);
    auto it = meshes.find(key);
    if (it == meshes.end()) {
        // What the level actually comes back as, against the level above it. A LOD level is only
        // worth selecting if it is smaller than its predecessor, and the decimator that builds
        // these is a vertex clustering with no way to guarantee its target: on the Quaternius trees
        // it returns most of the source (ADR-078 predicted exactly this of the preserving
        // simplifier, and it holds for this one too). A ladder whose rungs are all the same height
        // is invisible in every counter the frame prints -- `lod=2/30/124/0` reads like a working
        // LOD system either way -- so the achieved size is logged where a reader can see it. Taken
        // before the emplace: ensureMesh() inserts into the same map.
        const CachedMesh* base = ensureMesh(object);
        const std::uint32_t sourceTris = base != nullptr ? base->indexCount / 3 : 0;
        Result<scene::MeshData> reduced = scene::makeLodMesh(object.source, level, object.lod.impostorSize,
                                                             object.sourceTransform.scale, object.lod.lockBorder,
                                                             object.lod.thinning);
        // An impostor is a quad the shader turns to the camera: no transform mirrors it.
        if (mirrored && reduced && !scene::lodLevelIsImpostor(object.source, level)) {
            reduced->indices = mirroredWinding(reduced->indices);
        }
        const CachedMesh uploaded = uploadMesh(reduced, object.name);
        log::debug("procedural '{}': lod {} = {} triangles, {:.0f}% of the source mesh's {}",
                   object.name, level, uploaded.indexCount / 3,
                   sourceTris > 0 ? 100.0 * static_cast<double>(uploaded.indexCount / 3) /
                                        static_cast<double>(sourceTris)
                                  : 0.0,
                   sourceTris);
        it = meshes.emplace(key, uploaded).first;
        it->second.impostor = scene::lodLevelIsImpostor(object.source, level);
    }
    it->second.lastUsed = frame;
    return it->second.indexCount > 0 ? &it->second : nullptr;
}

// ---- ADR-2510: the Draft city's batch ----

std::shared_ptr<ProceduralRenderer::Impl::BatchPipelines>
ProceduralRenderer::Impl::startBatchPipelines(const std::string& base, std::uint64_t key) {
    auto slot = std::make_shared<BatchPipelines>();
    slot->key = key;
    const Result<std::string> file = shaders.loadSource("procedural_batch.wgsl");
    const std::string source = batchModuleSource(base, file ? *file : std::string());
    if (source.empty()) {
        slot->failed = true;
        if (!batch.failedLogged) {
            batch.failedLogged = true;
            log::warn("procedural: the Draft city batch is off: procedural_batch.wgsl or a marker it replaces is missing");
        }
        return slot;
    }
    auto module = shaders.compile(source, key == 0 ? "procedural-batch" : "procedural-batch-compiled");
    if (!module) {
        slot->failed = true;
        log::warn("procedural: the Draft city batch is off: its module did not compile: {}", module.error().message);
        return slot;
    }
    VertexLayoutStorage vertex;
    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, colorFormat, nullptr);
    wgpu::FragmentState fragment{};
    fragment.module = *module;
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = colorTargets.data();
    wgpu::DepthStencilState depth{};
    depth.format = depthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::True;
    wgpu::RenderPipelineDescriptor desc{};
    desc.layout = batch.pipelineLayout;
    desc.vertex.module = *module;
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex.layout;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    desc.depthStencil = &depth;
    desc.multisample.mask = 0xFFFFFFFFu;
    static constexpr std::array<const char*, 6> kLabels = {"procedural-batch-opaque", "procedural-batch-opaque-twosided",
                                                           "procedural-batch-unlit", "procedural-batch-unlit-twosided",
                                                           "procedural-batch-depth", "procedural-batch-depth-cull"};
    const int count = key == 0 ? 6 : 4; // the depth pipelines run no program: the base module's serve every variant
    slot->pending = count;
    for (int k = 0; k < count; ++k) {
        const bool depthOnly = k >= 4;
        // As the ordinary depth pipelines: the shadow views draw both faces, the prepass those the colour draws.
        const bool twoSided = k == 1 || k == 3 || k == 4;
        desc.label = kLabels[static_cast<std::size_t>(k)];
        desc.vertex.entryPoint = depthOnly ? "vs_proc_batch_depth" : "vs_proc_batch";
        fragment.entryPoint = k >= 2 ? "fs_proc_batch_unlit" : "fs_proc_batch";
        desc.fragment = depthOnly ? nullptr : &fragment;
        desc.primitive.cullMode = twoSided ? wgpu::CullMode::None : wgpu::CullMode::Back;
        depth.depthCompare = depthOnly ? wgpu::CompareFunction::Less : wgpu::CompareFunction::LessEqual;
        desc.multisample.count = depthOnly ? 1 : sampleCount;
        static_cast<void>(gpu::pipelineCountersNoteAsync());
        context.device().CreateRenderPipelineAsync(
            &desc, wgpu::CallbackMode::AllowProcessEvents,
            [slot, k](wgpu::CreatePipelineAsyncStatus status, wgpu::RenderPipeline pipeline, wgpu::StringView msg) {
                if (status == wgpu::CreatePipelineAsyncStatus::Success && pipeline) {
                    slot->p[static_cast<std::size_t>(k)] = std::move(pipeline);
                } else {
                    slot->failed = true;
                    log::warn("procedural: a Draft city batch pipeline failed, the city draws unbatched: {}",
                              gpu::Context::toString(msg));
                }
                --slot->pending;
            });
    }
    return slot;
}

// Where `mesh` is in the batch's shared buffers, copying it there (on the GPU, in this frame's encoder) the first time.
// The shared buffers only grow, by a copy of what they hold, so a range once given stays valid.
const ProceduralRenderer::Impl::BatchRange* ProceduralRenderer::Impl::batchRange(const CachedMesh& mesh,
                                                                                 wgpu::CommandEncoder& encoder) {
    if (const auto it = batch.ranges.find(mesh.vertices.Get()); it != batch.ranges.end()) {
        return &it->second;
    }
    if (!mesh.vertices || !mesh.indices || mesh.indexCount == 0 ||
        !(mesh.vertices.GetUsage() & wgpu::BufferUsage::CopySrc) ||
        !(mesh.indices.GetUsage() & wgpu::BufferUsage::CopySrc)) {
        return nullptr;
    }
    const std::uint64_t vertexBytes = static_cast<std::uint64_t>(mesh.vertexCount) * sizeof(scene::Vertex);
    const std::uint64_t indexBytes = static_cast<std::uint64_t>(mesh.indexCount) * sizeof(std::uint32_t);
    const auto grow = [&](wgpu::Buffer& buffer, std::uint64_t used, std::uint64_t& cap, std::uint64_t need,
                          wgpu::BufferUsage usage, const char* label) {
        if (buffer && used + need <= cap) {
            return;
        }
        const std::uint64_t size = (std::max({cap * 2, used + need, std::uint64_t{8} << 20}) + 3) & ~std::uint64_t{3};
        wgpu::BufferDescriptor desc{};
        desc.label = label;
        desc.usage = usage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc;
        desc.size = size;
        wgpu::Buffer grown = context.device().CreateBuffer(&desc);
        if (buffer && used > 0) {
            encoder.CopyBufferToBuffer(buffer, 0, grown, 0, used);
        }
        buffer = grown;
        cap = size;
    };
    grow(batch.vertices, batch.vertexUsed, batch.vertexCap, vertexBytes, wgpu::BufferUsage::Vertex,
         "procedural-batch-vertices");
    grow(batch.indices, batch.indexUsed, batch.indexCap, indexBytes, wgpu::BufferUsage::Index,
         "procedural-batch-indices");
    encoder.CopyBufferToBuffer(mesh.vertices, 0, batch.vertices, batch.vertexUsed, vertexBytes);
    encoder.CopyBufferToBuffer(mesh.indices, 0, batch.indices, batch.indexUsed, indexBytes);
    BatchRange range;
    range.vertices = mesh.vertices;
    range.indices = mesh.indices;
    range.firstIndex = static_cast<std::uint32_t>(batch.indexUsed / sizeof(std::uint32_t));
    range.baseVertex = static_cast<std::int32_t>(batch.vertexUsed / sizeof(scene::Vertex));
    range.indexCount = mesh.indexCount;
    batch.vertexUsed += vertexBytes;
    batch.indexUsed += indexBytes;
    return &batch.ranges.emplace(mesh.vertices.Get(), std::move(range)).first->second;
}

// The object's records in the batch's record buffer, rewritten when they change (a new scatter, a new scene). The
// buffer and its two mirrors only grow; a range outgrown is abandoned and the whole is re-uploaded when it grows.
bool ProceduralRenderer::Impl::batchRecords(std::size_t objectIndex, const scene::ProceduralGeometry& object,
                                            std::uint64_t sceneIdentity) {
    const auto count = static_cast<std::uint32_t>(object.instances.size());
    if (count == 0 || objectIndex >= batch.memberCpu.size()) {
        return false;
    }
    BatchMember& m = batch.memberCpu[objectIndex];
    if (m.scene == sceneIdentity && m.structureVersion == object.structureVersion && m.recordCount == count) {
        return true;
    }
    if (m.scene != sceneIdentity || count > m.recordCap) {
        m.recordBase = batch.recordUsed;
        m.recordCap = count;
        batch.recordUsed += count;
    }
    m.scene = sceneIdentity;
    m.structureVersion = object.structureVersion;
    m.recordCount = count;
    batch.recordsCpu.resize(static_cast<std::size_t>(batch.recordUsed) * kInstanceStride);
    batch.recordMemberCpu.resize(batch.recordUsed);
    std::memcpy(batch.recordsCpu.data() + static_cast<std::size_t>(m.recordBase) * kInstanceStride,
                object.instances.data(), static_cast<std::size_t>(count) * kInstanceStride);
    std::fill_n(batch.recordMemberCpu.begin() + m.recordBase, count, static_cast<std::uint32_t>(objectIndex));
    auto& queue = context.queue();
    if (!batch.records || batch.recordUsed > batch.recordCap) {
        const std::uint32_t cap = std::max({batch.recordCap * 2, batch.recordUsed, 4096u});
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-batch-records";
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        desc.size = static_cast<std::uint64_t>(cap) * kInstanceStride;
        batch.records = context.device().CreateBuffer(&desc);
        desc.label = "procedural-batch-record-members";
        desc.size = static_cast<std::uint64_t>(cap) * sizeof(std::uint32_t);
        batch.recordMember = context.device().CreateBuffer(&desc);
        batch.recordCap = cap;
        batch.groupDirty = true;
        gpu::writeBuffer(queue, batch.records, 0, batch.recordsCpu.data(), batch.recordsCpu.size());
        gpu::writeBuffer(queue, batch.recordMember, 0, batch.recordMemberCpu.data(),
                          batch.recordMemberCpu.size() * sizeof(std::uint32_t));
        return true;
    }
    gpu::writeBuffer(queue, batch.records, static_cast<std::uint64_t>(m.recordBase) * kInstanceStride,
                      batch.recordsCpu.data() + static_cast<std::size_t>(m.recordBase) * kInstanceStride,
                      static_cast<std::size_t>(count) * kInstanceStride);
    gpu::writeBuffer(queue, batch.recordMember, static_cast<std::uint64_t>(m.recordBase) * sizeof(std::uint32_t),
                      batch.recordMemberCpu.data() + m.recordBase, count * sizeof(std::uint32_t));
    return true;
}

// The per-draw block a member draws with: its own, less what a batch draw never reads (the deformers, the source
// matrices, which travel per member, the normal epsilon and the wire). Members that agree share one; ~0u when the
// frame already has kBatchProcVariants (the member then draws unbatched).
std::uint32_t ProceduralRenderer::Impl::batchProcVariant(const std::uint8_t* uniforms) {
    ProceduralUniforms u;
    std::memcpy(&u, uniforms, sizeof(u));
    u.timeInfo.y = 0.0f;
    u.timeInfo.z = 0.0f;
    u.prevInfo.w = 0.0f;
    u.sourceMatrix = glm::mat4(1.0f);
    u.sourceNormalMatrix = glm::mat4(1.0f);
    std::memset(static_cast<void*>(u.deformers), 0, sizeof(u.deformers));
    u.wire = glm::vec4(0.0f);
    for (std::uint32_t v = 0; v < batch.procCount; ++v) {
        if (std::memcmp(batch.procStaging.data() + static_cast<std::size_t>(v) * kDeformerSlotStride, &u, sizeof(u)) ==
            0) {
            return v;
        }
    }
    if (batch.procCount >= kBatchProcVariants) {
        return ~0u;
    }
    std::memcpy(batch.procStaging.data() + static_cast<std::size_t>(batch.procCount) * kDeformerSlotStride, &u,
                sizeof(u));
    return batch.procCount++;
}

// After the object loop: this frame's slots and per-draw blocks, and the group if a buffer it binds was replaced.
void ProceduralRenderer::Impl::batchUpload(std::size_t objectCount) {
    auto& queue = context.queue();
    gpu::writeBuffer(queue, batch.slots, 0, batch.slotCpu.data(), std::max<std::size_t>(objectCount, 1) * sizeof(std::uint32_t));
    gpu::writeBuffer(queue, batch.proc, 0, batch.procStaging.data(),
                      static_cast<std::size_t>(std::max(batch.procCount, 1u)) * kDeformerSlotStride);
    if (!batch.groupDirty && batch.group) {
        return;
    }
    std::array<wgpu::BindGroupEntry, 9> entries{};
    const auto bind = [&](std::size_t at, std::uint32_t binding, const wgpu::Buffer& buffer, std::uint64_t size) {
        entries[at].binding = binding;
        entries[at].buffer = buffer;
        entries[at].size = size;
    };
    bind(0, 0, objectUniforms, objectUniforms.GetSize());
    bind(1, 1, batch.records, batch.records.GetSize());
    bind(2, 2, batch.proc, sizeof(ProceduralUniforms));
    bind(3, 3, fieldBlock, FieldUniforms::kBufferSize);
    bind(4, 4, splineTable, SplineBuffers::kBufferSize);
    bind(5, 8, entityFx, entityFx.GetSize());
    bind(6, 9, batch.members, batch.members.GetSize());
    bind(7, 10, batch.recordMember, batch.recordMember.GetSize());
    bind(8, 11, batch.slots, batch.slots.GetSize());
    wgpu::BindGroupDescriptor desc{};
    desc.label = "procedural-batch-group";
    desc.layout = batch.layout;
    desc.entryCount = entries.size();
    desc.entries = entries.data();
    batch.group = context.device().CreateBindGroup(&desc);
    batch.groupDirty = false;
}

void ProceduralRenderer::Impl::ensureObjectBuffers(ObjectState& state, std::uint64_t instanceBytes, bool needsLive,
                                                  std::uint32_t lodCount, bool cullActive, std::uint32_t count,
                                                  std::uint32_t simRecords, std::uint32_t simSlots,
                                                  const wgpu::Buffer& sharedVisible, std::uint32_t sharedStride,
                                                  std::uint32_t sharedLevels, std::uint64_t strandBytes) {
    const auto& device = context.device();
    const std::uint32_t levels = std::clamp(lodCount, 1u, static_cast<std::uint32_t>(scene::kMaxLodLevels));
    // Missing group for the top level this frame needs (a fresh object, or lodCount grew).
    bool rebuildGroup = !state.groups[levels - 1];
    if (!state.instances || state.instanceBytes < instanceBytes) {
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-instances";
        desc.size = instanceBytes;
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc;
        state.instances = device.CreateBuffer(&desc);
        state.instanceBytes = instanceBytes;
        state.structureVersion = ~0ull; // force an upload into the new buffer
        state.uploadedCount = 0;
        rebuildGroup = true;
    }
    if (needsLive && (!state.live || state.liveBytes < instanceBytes)) {
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-instances-live";
        desc.size = instanceBytes;
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc;
        state.live = device.CreateBuffer(&desc);
        state.liveBytes = instanceBytes;
        rebuildGroup = true;
    }
    // ADR-1181: grow-only, like the records; the draw groups bind it, so a new one rebuilds them.
    if (strandBytes > 0 && (!state.strands || state.strandBytes < strandBytes)) {
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-fiber-strands";
        desc.size = strandBytes;
        desc.usage = wgpu::BufferUsage::Storage;
        state.strands = device.CreateBuffer(&desc);
        state.strandBytes = strandBytes;
        rebuildGroup = true;
    }
    if (!state.deformers) {
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-deformers";
        desc.size = static_cast<std::uint64_t>(scene::kMaxLodLevels) * kDeformerSlotStride;
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        state.deformers = device.CreateBuffer(&desc);
        rebuildGroup = true;
    }
    if (needsLive && !state.effectorUniforms) {
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-effectors";
        desc.size = sizeof(EffectorPassUniforms);
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        state.effectorUniforms = device.CreateBuffer(&desc);
        rebuildGroup = true;
    }
    const bool ownsCull = cullActive && !sharedVisible;
    if (ownsCull && ensureCullBuffers(state, count, lodCount)) {
        rebuildGroup = true; // the draw groups slice `visible`
    }
    // ADR-108: whose visible lists the draws read. `state.visible` for an object that culls itself,
    // the lead's for a material part. Either can be replaced under this object between frames, so
    // the groups carry what they were built from and are rebuilt when it no longer matches.
    const wgpu::Buffer& visibleBuffer = sharedVisible ? sharedVisible : state.visible;
    const std::uint32_t visibleStride = sharedVisible ? sharedStride : state.visibleStride;
    const std::uint32_t visibleLevels = sharedVisible ? sharedLevels : state.cullLodCount;
    if (visibleBuffer.Get() != state.groupVisible.Get() || visibleStride != state.groupVisibleStride ||
        visibleLevels != state.groupVisibleLevels) {
        rebuildGroup = true;
    }
    // ADR-056: one grow-only buffer holding the slot map and the bend array. Allocated only for a
    // layer that asked to be simulated, so a world without Tier 1 has the buffers it always had.
    if (simRecords > 0 && simSlots > 0) {
        const std::uint64_t slotBytes = (static_cast<std::uint64_t>(simRecords) * 4 + 255) / 256 * 256;
        const std::uint64_t bendBytes = std::max<std::uint64_t>(static_cast<std::uint64_t>(simSlots) * 16, 256);
        if (!state.dynamics || state.dynamicsBytes < slotBytes + bendBytes) {
            wgpu::BufferDescriptor desc{};
            desc.label = "procedural-plant-dynamics";
            desc.size = slotBytes + bendBytes;
            desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
            state.dynamics = device.CreateBuffer(&desc);
            state.dynamicsBytes = slotBytes + bendBytes;
            state.bendOffset = slotBytes;
            state.bendBytes = bendBytes;
            state.simVersion = ~0ull; // the slot map in the new buffer is not the one we mirrored
            rebuildGroup = true;
        }
    }
    if (rebuildGroup) {
        // One draw group per (record buffer, LOD level): the level picks its deformer/time slot
        // and its slice of the visible list. Uncalled objects bind the inert placeholder, which
        // the vertex shader never reads (ProceduralUniforms::fieldInfo.w is 0).
        // `listLevel` is the slice of `visible` this group reads: `level` for the camera list and
        // `visibleLevels + level` for the shadow caster list, which is the same layout the cull
        // pass's doubled level axis writes (shaders/cull.wgsl `sliceOf`).
        auto drawGroup = [&](const wgpu::Buffer& records, std::uint64_t bytes, std::uint32_t level,
                             std::uint32_t listLevel, const char* label) {
            std::array<wgpu::BindGroupEntry, 9> entries{};
            entries[0].binding = 0;
            entries[0].buffer = objectUniforms;
            entries[0].size = sizeof(ObjectUniforms);
            entries[8].binding = 8;
            entries[8].buffer = entityFx;
            entries[8].size = entityFx.GetSize();
            entries[1].binding = 1;
            entries[1].buffer = records;
            entries[1].size = bytes;
            entries[2].binding = 2;
            entries[2].buffer = state.deformers;
            entries[2].offset = static_cast<std::uint64_t>(level) * kDeformerSlotStride;
            entries[2].size = sizeof(ProceduralUniforms);
            entries[3].binding = 3;
            entries[3].buffer = fieldBlock;
            entries[3].size = FieldUniforms::kBufferSize;
            entries[4].binding = 4;
            entries[4].buffer = splineTable;
            entries[4].size = SplineBuffers::kBufferSize;
            entries[5].binding = 5;
            if (cullActive && visibleBuffer && level < visibleLevels) {
                entries[5].buffer = visibleBuffer;
                entries[5].offset = static_cast<std::uint64_t>(listLevel) * visibleStride * sizeof(std::uint32_t);
                entries[5].size = static_cast<std::uint64_t>(visibleStride) * sizeof(std::uint32_t);
            } else {
                entries[5].buffer = emptyVisible;
                entries[5].size = 256;
            }
            entries[6].binding = 6;
            entries[7].binding = 7;
            if (state.strands) {
                // ADR-1181: a fiber's centre lines at binding 7; binding 6 stays inert.
                entries[6].buffer = emptyVisible;
                entries[6].size = 256;
                entries[7].buffer = state.strands;
                entries[7].size = state.strandBytes;
            } else if (state.dynamics) {
                entries[6].buffer = state.dynamics;
                entries[6].size = state.bendOffset;
                entries[7].buffer = state.dynamics;
                entries[7].offset = state.bendOffset;
                entries[7].size = state.bendBytes;
            } else {
                entries[6].buffer = emptyVisible;
                entries[6].size = 256;
                entries[7].buffer = emptyVisible;
                entries[7].size = 256;
            }
            wgpu::BindGroupDescriptor desc{};
            desc.label = label;
            desc.layout = objectLayout;
            desc.entryCount = entries.size();
            desc.entries = entries.data();
            return device.CreateBindGroup(&desc);
        };
        state.groups = {};
        state.groupsLive = {};
        state.shadowGroups = {};
        state.shadowGroupsLive = {};
        for (std::uint32_t level = 0; level < levels; ++level) {
            state.groups[level] =
                drawGroup(state.instances, state.instanceBytes, level, level, "procedural-object-group");
            if (state.live) {
                state.groupsLive[level] =
                    drawGroup(state.live, state.liveBytes, level, level, "procedural-object-group-live");
            }
            // ADR-287's second list. Built unconditionally for a culled object: whether it casts is
            // a per-frame property and these are cached across frames, so building them only for a
            // caster would rebuild every group the frame a light is switched on.
            if (cullActive && visibleBuffer && level < visibleLevels) {
                state.shadowGroups[level] = drawGroup(state.instances, state.instanceBytes, level,
                                                      visibleLevels + level, "procedural-object-group-shadow");
                if (state.live) {
                    state.shadowGroupsLive[level] =
                        drawGroup(state.live, state.liveBytes, level, visibleLevels + level,
                                  "procedural-object-group-shadow-live");
                }
            }
        }
        state.computeGroup = nullptr;
        if (state.live) {
            std::array<wgpu::BindGroupEntry, 5> entries{};
            entries[0].binding = 0;
            entries[0].buffer = state.effectorUniforms;
            entries[0].size = sizeof(EffectorPassUniforms);
            entries[1].binding = 1;
            entries[1].buffer = state.instances;
            entries[1].size = state.instanceBytes;
            entries[2].binding = 2;
            entries[2].buffer = state.live;
            entries[2].size = state.liveBytes;
            entries[3].binding = 3;
            entries[3].buffer = fieldBlock;
            entries[3].size = FieldUniforms::kBufferSize;
            entries[4].binding = 15;
            entries[4].buffer = gridTable;
            entries[4].size = FieldUniforms::kGridBufferSize;
            wgpu::BindGroupDescriptor desc{};
            desc.label = "procedural-effector-group";
            desc.layout = computeLayout;
            desc.entryCount = entries.size();
            desc.entries = entries.data();
            state.computeGroup = device.CreateBindGroup(&desc);
        }
        state.groupVisible = visibleBuffer;
        state.groupVisibleStride = visibleStride;
        state.groupVisibleLevels = visibleLevels;
        // The cull groups reference the record buffers, so they are rebuilt with them.
        state.cullGroup = nullptr;
        state.cullGroupLive = nullptr;
    }
    if (!ownsCull) {
        return;
    }
    auto cullGroup = [&](const wgpu::Buffer& records, std::uint64_t bytes, const char* label) {
        std::array<wgpu::BindGroupEntry, 8> entries{};
        entries[0].binding = 0;
        entries[0].buffer = state.cullUniforms;
        entries[0].size = sizeof(CullPassUniforms);
        entries[1].binding = 1;
        entries[1].buffer = records;
        entries[1].size = bytes;
        entries[2].binding = 2;
        entries[2].buffer = state.lodIndex;
        entries[2].size = state.lodIndex.GetSize();
        entries[3].binding = 3;
        entries[3].buffer = state.blockSums;
        entries[3].size = state.blockSums.GetSize();
        entries[4].binding = 4;
        entries[4].buffer = state.visible;
        entries[4].size = state.visible.GetSize();
        entries[5].binding = 5;
        entries[5].buffer = indirectArgs;
        entries[5].size = indirectArgs.GetSize();
        entries[6].binding = 6;
        entries[6].buffer = cullStats;
        entries[6].size = cullStats.GetSize();
        // The frame's shadow volumes: one buffer, bound by every object's cull group, rewritten
        // once per frame. Nothing here has to be invalidated when the views move.
        entries[7].binding = 7;
        entries[7].buffer = shadowVolumes;
        entries[7].size = sizeof(ShadowVolumeUniforms);
        wgpu::BindGroupDescriptor desc{};
        desc.label = label;
        desc.layout = cullLayout;
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        return device.CreateBindGroup(&desc);
    };
    if (!state.cullGroup) {
        state.cullGroup = cullGroup(state.instances, state.instanceBytes, "procedural-cull-group");
    }
    if (state.live && !state.cullGroupLive) {
        state.cullGroupLive = cullGroup(state.live, state.liveBytes, "procedural-cull-group-live");
    }
}

// Allocates the culling buffers for `count` records over `lodCount` levels. Grow-only: they are
// replaced when the object needs more room, and `state.visibleStride`/`cullLodCount` then describe
// what they hold. Returns true when a buffer was replaced (the bind groups must follow).
bool ProceduralRenderer::Impl::ensureCullBuffers(ObjectState& state, std::uint32_t count, std::uint32_t lodCount) {
    const auto& device = context.device();
    const std::uint32_t stride = alignUp(std::max(count, 1u), kVisibleAlign);
    const std::uint32_t blocks = std::max((count + kCullScanBlock - 1) / kCullScanBlock, 1u);
    // ADR-287: every one of these holds two lists. `lodIndex` carries the camera classification at
    // [0, count) and the shadow one at [count, 2 * count); `blockSums` and `visible` are indexed by
    // a level axis that runs 0..2 * lodCount - 1. Allocated for both whether or not this frame's
    // object casts, because whether it does is a per-frame question and these buffers are grow-only
    // -- a scatter that starts casting must not cost a reallocation and a frame of empty lists.
    bool grew = false;
    if (count > state.cullCapacity || lodCount > state.cullLodCapacity || !state.visible) {
        const std::uint32_t levels = std::max(lodCount, state.cullLodCapacity);
        const auto storage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc;
        wgpu::BufferDescriptor desc{};
        desc.usage = storage;
        desc.label = "procedural-lod-index";
        desc.size = static_cast<std::uint64_t>(stride) * 2 * sizeof(std::uint32_t);
        state.lodIndex = device.CreateBuffer(&desc);
        // Zeroed, because classification now reads last frame's level out of this buffer before
        // overwriting it (ADR-082) and a fresh allocation otherwise holds whatever the driver left
        // there -- which would be read as "this instance was already at level 4 billion" and drop
        // the whole object to its coarsest mesh for one frame after every grow.
        {
            const std::vector<std::uint32_t> zeros(static_cast<std::size_t>(stride) * 2, 0u);
            gpu::writeBuffer(context.queue(), state.lodIndex, 0, zeros.data(),
                                        static_cast<std::size_t>(stride) * 2 * sizeof(std::uint32_t));
        }
        desc.label = "procedural-cull-blocksums";
        desc.size = static_cast<std::uint64_t>(blocks) * levels * 2 * sizeof(std::uint32_t);
        state.blockSums = device.CreateBuffer(&desc);
        desc.label = "procedural-visible";
        desc.size = static_cast<std::uint64_t>(stride) * levels * 2 * sizeof(std::uint32_t);
        state.visible = device.CreateBuffer(&desc);
        state.cullCapacity = count;
        state.cullLodCapacity = levels;
        state.visibleStride = stride;
        state.cullGroup = nullptr;
        state.cullGroupLive = nullptr;
        grew = true;
    }
    // Not grow-only, and deliberately: this is the number the shader lays its two lists out with,
    // so the draw groups have to be rebuilt against it whenever it moves in either direction.
    if (state.cullLodCount != lodCount) {
        state.cullLodCount = lodCount;
        grew = true;
    }
    if (!state.cullUniforms) {
        wgpu::BufferDescriptor desc{};
        desc.label = "procedural-cull-params";
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        desc.size = sizeof(CullPassUniforms);
        state.cullUniforms = device.CreateBuffer(&desc);
    }
    return grew;
}

// Starts the pending stats copy's map and harvests whatever finished. Never blocks.
void ProceduralRenderer::Impl::pumpStats() {
    if (pendingStatsSlot >= 0) {
        StatsSlot& slot = statsSlots[static_cast<std::size_t>(pendingStatsSlot)];
        slot.inFlight = true;
        slot.ready = false;
        slot.failed = false;
        StatsSlot* raw = &slot;
        slot.mapFuture = slot.read.MapAsync(
            wgpu::MapMode::Read, 0, slot.read.GetSize(), wgpu::CallbackMode::AllowProcessEvents,
            [](wgpu::MapAsyncStatus status, wgpu::StringView, StatsSlot* target) {
                target->ready = status == wgpu::MapAsyncStatus::Success;
                target->failed = status != wgpu::MapAsyncStatus::Success;
            },
            raw);
        pendingStatsSlot = -1;
    }
    bool anyInFlight = false;
    for (const StatsSlot& slot : statsSlots) {
        anyInFlight = anyInFlight || slot.inFlight;
    }
    if (!anyInFlight) {
        return;
    }
    context.processEvents();
    for (StatsSlot& slot : statsSlots) {
        if (!slot.inFlight) {
            continue;
        }
        if (slot.ready) {
            const std::uint64_t bytes = slot.read.GetSize();
            const void* data = slot.read.GetConstMappedRange(0, bytes);
            if (data != nullptr) {
                std::memcpy(statsSnapshot.data(), data, static_cast<std::size_t>(bytes));
            }
            slot.read.Unmap();
            slot.inFlight = false;
            slot.ready = false;
        } else if (slot.failed) {
            slot.inFlight = false;
            slot.failed = false;
        }
    }
}

// The tier value the shader compares against, mirrored in the header so it need not include
// render_quality.hpp. Pinned here, where both are visible.
static_assert(ProceduralRenderer::MaterialTierFlatValue == static_cast<int>(MaterialTier::Flat),
              "the mirrored flat-tier value drifted from the enum");

void ProceduralRenderer::setFlatTierFromRung(int rung) { flatTierFromRung_ = rung; }

void ProceduralRenderer::setLodHysteresisAllowed(bool allowed) { lodHysteresisAllowed_ = allowed; }

void ProceduralRenderer::setLiveLevers(float lodBias, float drawDistanceScale) {
    liveLodBias_ = std::max(lodBias, 0.25f);
    liveDrawDistance_ = std::clamp(drawDistanceScale, 0.05f, 1.0f);
}

void ProceduralRenderer::setTimeline(gpu::FrameTimeline* timeline) { impl_->timeline = timeline; }

void ProceduralRenderer::collectTimings() {
    Impl& im = *impl_;
    if (im.timeline != nullptr) {
        const double effector = im.timeline->msFor("effectors");
        if (effector >= 0.0) {
            im.lastEffectorMs = effector;
        }
        const double cull = im.timeline->msFor("cull");
        if (cull >= 0.0) {
            im.lastCullMs = cull;
        }
        const double generators = im.timeline->msFor("generators"); // ADR-1117
        if (generators >= 0.0) {
            im.lastGeneratorMs = generators;
        }
    }
    im.pumpStats();
    stats_.effectorPassMs = im.passThisFrame ? im.lastEffectorMs : -1.0;
    stats_.cullMs = im.cullPassThisFrame ? im.lastCullMs : -1.0;
    stats_.generatorMs = im.generatorItems.empty() ? -1.0 : im.lastGeneratorMs;
}

void ProceduralRenderer::update(wgpu::CommandEncoder& encoder, const scene::Scene& scene,
                                const std::vector<glm::mat4>& objectMatrices, const FrameTime& time,
                                const FieldUniforms* fields, const SplineBuffers* splines) {
    const auto start = std::chrono::steady_clock::now();
    Impl& im = *impl_;
    stats_ = ProceduralStats{};
    // ADR-1394: per-object state is keyed by NAME and re-uploaded when `structureVersion` moves -- and both are
    // per scene. A project opened after another has its own "floor", its counters start where the last one's did, and
    // on a match the previous project's instance records stayed on the GPU: the alien project opened after the
    // Character Animation Lab drew the lab's 46 m floor under its aliens (tests/rendering/test_project_switch_gpu.cpp,
    // 9,787 pixels). A different scene drops every object's state; the source meshes are keyed by content and stay.
    if (scene.identity != im.objectsScene) {
        im.objects.clear();
        im.objectsScene = scene.identity;
    }
    im.prefetchLodChains(scene, draftCity_);
    im.items.clear();
    im.computeItems.clear();
    im.generatorItems.clear();
    im.strandItems.clear();
    im.cullItems.clear();
    im.cullUniformStaging.clear();
    im.passThisFrame = false;
    // ADR-703 (FXL): the frame's effect records, before any object slot names one. Nothing is
    // written on a frame with no lane effect: no object's `fxA` points into the buffer then.
    if (!scene.entityFx.empty()) {
        const std::size_t count = std::min<std::size_t>(scene.entityFx.records.size(), world::kMaxEntityFxRecords);
        gpu::writeBuffer(im.context.queue(), im.entityFx, 0, scene.entityFx.records.data(),
                                       count * sizeof(world::EntityFxRecord));
    }
    im.cullPassThisFrame = false;
    if (!im.initialised) {
        return;
    }
    ++im.frame;
    // ADR-2510: the Draft city's batch. Its pipelines are started the first frame the Draft city is on (the compiled
    // variant's when one is active), and it draws once the base module's have landed; until then, and with
    // AVGEN_DRAFT_CITY_BATCH_OFF, the city draws as ADR-2421 left it.
    im.batch.draws.clear();
    im.batch.procCount = 0;
    bool batchOn = false;
    if (draftCity_ && draftCityBatch_ && !draftCityBatchDisabled() && !im.procSource.empty()) {
        if (!im.batch.base) {
            im.batch.base = im.startBatchPipelines(im.procSource, 0);
        }
        if (const Impl::MaterialVariant* variant = im.activeVariant();
            variant != nullptr && !variant->source.empty() &&
            (!im.batch.compiled || im.batch.compiled->key != variant->key)) {
            im.batch.compiled = im.startBatchPipelines(variant->source, variant->key);
        }
        batchOn = im.batch.base->ready();
    }
    if (batchOn) {
        Impl::Batch& b = im.batch;
        if (!b.members) {
            const auto make = [&](const char* label, std::uint64_t size) {
                wgpu::BufferDescriptor desc{};
                desc.label = label;
                desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
                desc.size = size;
                return im.context.device().CreateBuffer(&desc);
            };
            b.members = make("procedural-batch-members", std::uint64_t{kMaxProceduralObjects} * sizeof(BatchMemberGpu));
            b.slots = make("procedural-batch-slots", std::uint64_t{kMaxProceduralObjects} * sizeof(std::uint32_t));
            wgpu::BufferDescriptor desc{};
            desc.label = "procedural-batch-uniforms";
            desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
            desc.size = std::uint64_t{kBatchProcVariants} * kDeformerSlotStride;
            b.proc = im.context.device().CreateBuffer(&desc);
            b.procStaging.assign(static_cast<std::size_t>(kBatchProcVariants) * kDeformerSlotStride, 0);
            b.slotCpu.assign(kMaxProceduralObjects, 0u);
            b.memberCpu.assign(kMaxProceduralObjects, Impl::BatchMember{});
            b.groupDirty = true;
        }
        if (b.scene != scene.identity) {
            // A new scene: its records start again from the top (the meshes' ranges stay: they are keyed by buffer).
            b.scene = scene.identity;
            b.memberCpu.assign(kMaxProceduralObjects, Impl::BatchMember{});
            b.recordsCpu.clear();
            b.recordMemberCpu.clear();
            b.recordUsed = 0;
        }
    }
    // Harvest the previous frame's effector/cull timings (their command buffer was submitted by
    // now) and whatever cull-stats readback completed.
    collectTimings();
    const auto& queue = im.context.queue();
    // The frustum of this frame's camera (ADR-029). Free unless an object actually culls.
    const float aspect = static_cast<float>(im.viewportWidth) / static_cast<float>(std::max(im.viewportHeight, 1u));
    const glm::mat4 viewProj = scene.camera.projection(aspect) * scene.camera.view();
    const FrustumPlanes planes = frustumPlanes(viewProj);
    CullCamera cullCamera;
    cullCamera.position = scene.camera.position;
    cullCamera.projScale = cullProjScale(scene.camera.effectiveFovY(), im.viewportHeight);
    // ADR-287: this frame's shadow views, uploaded once for every object's cull. `SceneRenderer`
    // hands over the plane sets it built for the entity second cull, so the two caster rules are
    // asking about the same volumes and not about two fits of them (§37).
    const std::span<const FrustumPlanes> shadowViewPlanes(im.shadowViewPlanes);
    {
        ShadowVolumeUniforms volumes{};
        volumes.info.x = static_cast<std::uint32_t>(shadowViewPlanes.size());
        for (std::size_t v = 0; v < shadowViewPlanes.size(); ++v) {
            for (std::size_t k = 0; k < 6; ++k) {
                volumes.planes[v * 6 + k] = shadowViewPlanes[v][k];
            }
        }
        gpu::writeBuffer(queue, im.shadowVolumes, 0, &volumes, sizeof(volumes));
    }

    // ---- ADR-056: the wind field and the frame's simulation budget ----
    const wind::WindUniforms frameWind = wind::packWind(scene.environment.wind);
    im.simRemaining = std::max(scene.environment.wind.simBudget, 0);

    // ---- ADR-108: the material parts of one asset are ONE spatial instance set ----------------
    // A multi-material glTF arrives here as several objects over the same cloud, the same seed and
    // the same placements, differing only in mesh, material and per-instance colour. Culling each
    // of them separately does the same arithmetic several times and counts one tree as two.
    // `leadOf[i]` names the object whose cull decision object i takes; the rest of this function
    // then culls the lead once and writes every part's indirect args from that one result.
    //
    // A part only joins its lead when the two really are the same placement, because the whole
    // claim rests on that: the same record count, the same object matrix, the same LOD ladder, and
    // neither moving its records on the GPU (an effector pass rewrites positions after the CPU has
    // stopped looking, so a lead's decision would be about records the part does not have).
    // Anything that fails a check culls itself, exactly as it did before this existed.
    constexpr std::size_t kNoLead = static_cast<std::size_t>(-1);
    const std::size_t objectCount = scene.procedurals.size();
    std::vector<std::size_t> leadOf(objectCount, kNoLead);
    std::vector<float> groupRadius(objectCount, 0.0f); // the lead's bound must cover every part
    // The same, for the radius the LOD ladder measures size with. A separate array because it is a
    // separate quantity: `groupRadius` must contain every part about the record position and this
    // one describes how large the asset looks.
    std::vector<float> groupLodRadius(objectCount, 0.0f);
    // A cached mesh's radius is measured on the *uploaded* mesh, which is the source before the
    // object's own `sourceTransform`. That transform is where a scatter layer's size actually lives
    // -- composition.cpp puts the "make this 0.45 m tall" normalisation there deliberately, because
    // `distributionTransform` would scale the placements along with the mesh -- and the draw applies
    // it (`u.sourceMatrix`). The ladder did not, so it compared a projected radius it was not
    // actually computing: only three of Glowmere's thirty procedurals have a unit source scale, and
    // `elder-crown` was sized 8.2x too small (ADR-152). The wind code already travels its bounds
    // through this same matrix for the same reason.
    const auto sourceScaleOf = [](const scene::ProceduralGeometry& g) {
        const glm::mat4 m = g.sourceTransform.matrix();
        return std::max({glm::length(glm::vec3(m[0])), glm::length(glm::vec3(m[1])),
                         glm::length(glm::vec3(m[2]))});
    };
    {
        std::map<std::string, std::size_t> byName;
        bool anyPart = false;
        for (std::size_t i = 0; i < objectCount; ++i) {
            byName.emplace(scene.procedurals[i].name, i);
            anyPart = anyPart || !scene.procedurals[i].partOf.empty();
        }
        std::vector<std::uint32_t> fanoutUsed(objectCount, 0);
        for (std::size_t i = 0; anyPart && i < objectCount; ++i) {
            const auto& part = scene.procedurals[i];
            if (part.partOf.empty()) {
                continue;
            }
            const auto found = byName.find(part.partOf);
            if (found == byName.end() || found->second == i) {
                continue;
            }
            const std::size_t lead = found->second;
            const auto& head = scene.procedurals[lead];
            const glm::mat4 partModel = i < objectMatrices.size() ? objectMatrices[i] : glm::mat4(1.0f);
            const glm::mat4 headModel = lead < objectMatrices.size() ? objectMatrices[lead] : glm::mat4(1.0f);
            if (!head.partOf.empty() || head.instances.size() != part.instances.size() ||
                part.instances.empty() || partModel != headModel || !head.effectors.empty() ||
                !part.effectors.empty() || head.lod.lodCount != part.lod.lodCount ||
                head.lod.cull != part.lod.cull || head.lod.lodByScreenSize != part.lod.lodByScreenSize ||
                head.lod.maxDistance != part.lod.maxDistance ||
                head.lod.minScreenRadius != part.lod.minScreenRadius ||
                !std::equal(std::begin(head.lod.lodDistances), std::end(head.lod.lodDistances),
                            std::begin(part.lod.lodDistances)) ||
                head.lod.lodSpread != part.lod.lodSpread ||
                head.lod.lodHysteresis != part.lod.lodHysteresis ||
                fanoutUsed[lead] >= kMaxCullFanout) {
                continue;
            }
            ++fanoutUsed[lead];
            leadOf[i] = lead;
            // The shared bounding sphere has to contain every part, not just the one that happens
            // to be part 0: a trunk's radius would cull a canopy that is still on screen. Resolved
            // here rather than in the loop below because the lead is reached first.
            if (const Impl::CachedMesh* partMesh = im.ensureMesh(part); partMesh != nullptr) {
                groupRadius[lead] = std::max(groupRadius[lead], partMesh->cullRadius * sourceScaleOf(part));
                groupLodRadius[lead] = std::max(groupLodRadius[lead], partMesh->radius * sourceScaleOf(part));
            }
        }
    }
    // Per-object bookkeeping for the pass below, by index into scene.procedurals.
    std::vector<Impl::ObjectState*> stateOf(objectCount, nullptr);
    std::vector<std::size_t> cullItemOf(objectCount, kNoLead);
    std::vector<char> fullyCulledOf(objectCount, 0);
    std::vector<char> shadowFullyCulledOf(objectCount, 1);
    // ADR-2421: the Draft city's decision per object -- whether it applied, and the level it chose -- so a part takes
    // its lead's (the parts of one asset are one placement, and must be at one level).
    std::vector<char> draftOkOf(objectCount, 0);
    std::vector<std::int8_t> draftLevelOf(objectCount, 0);
    std::vector<LevelRange> levelRangeOf(objectCount);
    // ADR-038's depth bands move the ladder per band; `objectLevelRange` needs the extremes over
    // every band the scene declares. 1.0 seeds them because it is the value a scene with no bands
    // uses, and keeping it in when there are bands only widens the range -- which can make the
    // proof less tight but never wrong, and the shader's band search never returns to 1.0 once a
    // scene declares one.
    float bandDetailMin = 1.0f;
    float bandDetailMax = 1.0f;
    for (const scene::DepthLayer& layer : scene.composition.layers) {
        bandDetailMin = std::min(bandDetailMin, layer.detail);
        bandDetailMax = std::max(bandDetailMax, layer.detail);
    }

    std::uint32_t slot = 0;
    for (std::size_t i = 0; i < scene.procedurals.size(); ++i) {
        const auto& object = scene.procedurals[i];
        // ADR-1117: a generator has no CPU records; its kernel writes them below.
        const bool generated = object.isGenerator();
        if (!object.visible || (object.instances.empty() && !generated) || object.meshHash == 0) {
            continue;
        }
        if (slot >= kMaxProceduralObjects) {
            if (!im.warnedLimit) {
                log::warn("more than {} visible procedural objects; extra objects skipped", kMaxProceduralObjects);
                im.warnedLimit = true;
            }
            break;
        }
        const Impl::CachedMesh* mesh = im.ensureMesh(object);
        if (mesh == nullptr) {
            continue;
        }
        // ---- culling / LOD (ADR-029) ----
        // ADR-1094: the live levers on the authored ladder, weighted by the object's importance. A copy, so the scene's
        // own settings (and what an offline render reads) are untouched; at 1, 1 it is the authored ladder exactly.
        scene::LodSettings liveLod = object.lod;
        // ADR-1117: a generator's records are only ever drawn through the cull pass (an empty cell is a
        // zero-scale record the pass rejects), and its window shrinks with the draw-distance lever.
        float generatorReach = 1.0f;
        if (generated) {
            liveLod.cull = true;
        }
        if (liveLodBias_ != 1.0f || liveDrawDistance_ != 1.0f) {
            const float weight = scene::importanceLeverWeight(object.importance);
            const float bias = std::max(0.25f, 1.0f + (liveLodBias_ - 1.0f) * weight);
            const float reach = std::clamp(1.0f - (1.0f - liveDrawDistance_) * weight, 0.05f, 1.0f);
            generatorReach = reach;
            if (liveLod.maxDistance > 0.0f) {
                liveLod.maxDistance *= reach;
            }
            for (float& d : liveLod.lodDistances) {
                // Screen-size thresholds are radii in pixels: a larger one switches sooner. Distances: a smaller one.
                d = liveLod.lodByScreenSize ? d * bias : d / bias;
            }
        }
        const scene::LodSettings& lodSettings = liveLod;
        const std::uint32_t lodCount =
            static_cast<std::uint32_t>(std::clamp(lodSettings.lodCount, 1, scene::kMaxLodLevels));
        const glm::mat4 objectModel = i < objectMatrices.size() ? objectMatrices[i] : glm::mat4(1.0f);
        scene::GeneratorWindow genWindow;
        std::uint64_t genCapacity = 0;
        if (generated) {
            genWindow = scene::generatorWindow(object.distribution.generator,
                                               generatorCameraSpace(object, objectModel, scene.camera.position),
                                               generatorReach);
            genCapacity = scene::generatorCapacity(object.distribution.generator).cells();
            if (genWindow.cells() == 0 || genCapacity == 0) {
                continue; // the camera's window misses the region: nothing exists this frame
            }
        }
        const std::uint32_t instanceCount = generated ? static_cast<std::uint32_t>(genWindow.cells())
                                                      : static_cast<std::uint32_t>(object.instances.size());
        const bool cullActive = lodSettings.cull || lodCount > 1;
        // ADR-108. Resolved here rather than in the pre-pass because it needs the lead's GPU state,
        // which exists only once the lead has been through this loop -- and a part whose lead was
        // skipped this frame (invisible, no mesh, past the object limit) must fall back to culling
        // itself rather than read buffers nobody filled.
        const std::size_t leadIndex = leadOf[i];
        const bool isPart = leadIndex != kNoLead && stateOf[leadIndex] != nullptr;
        const bool sharesCull = isPart && cullActive && cullItemOf[leadIndex] != kNoLead;
        const Impl::ObjectState* leadState = sharesCull ? stateOf[leadIndex] : nullptr;
        std::array<const Impl::CachedMesh*, scene::kMaxLodLevels> lodMeshes{};
        lodMeshes[0] = mesh;
        for (std::uint32_t level = 1; level < lodCount; ++level) {
            const Impl::CachedMesh* reduced = im.ensureLodMesh(object, static_cast<int>(level));
            lodMeshes[level] = reduced != nullptr ? reduced : mesh; // a failed level falls back to the source
        }
        // ---- ADR-055 species response ----
        // Resolved here rather than with the rest of the uniforms because Tier 1 (ADR-056) needs the
        // same numbers, earlier: the two tiers must be driven by one transfer function, not two.
        const bool windActive = scene.environment.wind.active() && object.motion.active();
        wind::MotionResponse windResponse;
        float windBaseY = 0.0f;
        float windExtent = 1.0f;
        float halfWide = 0.0f; // from the copy's own origin, which is its root
        const float givesWay = object.pressGive * object.motion.givesWay;
        const bool leans = plantsLean_ && givesWay > 0.0f && scene.presses.any(); // ADR-3235
        if (windActive || leans) {
            if (windActive) {
                windResponse = wind::motionResponse(scene.environment.wind, object.motion);
            }
            // The height profile is measured in the space the deformer stack sees, which is after
            // the source transform (the layer's "make this thing 0.45 m tall" scale), so the bounds
            // have to travel through the same matrix.
            const glm::mat4 srcMatrix = object.sourceTransform.matrix();
            // A model drawn as one object per material bends about the whole model's frame (every part the same).
            const glm::vec3 frameMin = object.windFrame ? object.windFrame->first : mesh->boundsMin;
            const glm::vec3 frameMax = object.windFrame ? object.windFrame->second : mesh->boundsMax;
            float lo = std::numeric_limits<float>::max();
            float hi = std::numeric_limits<float>::lowest();
            for (int corner = 0; corner < 8; ++corner) {
                const glm::vec3 c((corner & 1) != 0 ? frameMax.x : frameMin.x,
                                  (corner & 2) != 0 ? frameMax.y : frameMin.y,
                                  (corner & 4) != 0 ? frameMax.z : frameMin.z);
                const glm::vec4 at = srcMatrix * glm::vec4(c, 1.0f);
                lo = std::min(lo, at.y);
                hi = std::max(hi, at.y);
                halfWide = std::max({halfWide, std::abs(at.x), std::abs(at.z)});
            }
            windBaseY = lo;
            windExtent = std::max(hi - lo, 1e-4f);
        }

        // ---- effectors: the usable ones (enabled, field bound to a slot), in order ----
        EffectorPassUniforms eff{};
        std::uint32_t effectorCount = 0;
        if (fields != nullptr) {
            for (const auto& e : object.effectors) {
                if (effectorCount >= static_cast<std::uint32_t>(spatial::kMaxEffectors)) {
                    break;
                }
                if (!e.enabled) {
                    continue;
                }
                // ADR-422. Three silent skips used to live on this line, and a silently skipped op
                // is the hook somebody reaches for first. `EffectorOp::Velocity` and
                // `::Attribute` exist, serialise, round-trip, appear in the World panel's effector
                // list and are implemented on the CPU path in `spatial::applyEffectors` -- and this
                // pass, which is the only one that runs in a rendered frame, drops them on the
                // floor. An author who sets one gets an effector that is listed, saved, and inert.
                //
                // They are still skipped, because making them work is a real piece of work -- a
                // velocity effector needs somewhere to put a velocity, which is the deformation
                // contract's whole subject (ADR-422's `VertexCorrespondence`) -- but they are no
                // longer skipped QUIETLY. That is the distinction ADR-225 draws: a setting the
                // application does not keep is not a setting, and the honest interim state of one
                // is a stated problem rather than a still picture.
                const auto skip = [&](const char* reason) {
                    const std::string key = object.name + "/" + e.field + "/" +
                                            spatial::effectorOpName(e.op) + "/" + reason;
                    if (im.warnedEffectors.insert(key).second) {
                        log::warn("procedural '{}': effector {} -> {} is skipped by the GPU pass: {}",
                                  object.name, e.field, spatial::effectorOpName(e.op), reason);
                    }
                };
                if (e.op == spatial::EffectorOp::Velocity || e.op == spatial::EffectorOp::Attribute) {
                    skip("this op has no GPU implementation; it runs only on the CPU effector path, "
                         "which no rendered frame takes");
                    continue;
                }
                const int fieldSlot = fields->slotOf(e.field);
                if (fieldSlot < 0) {
                    skip("no field of that name reached the GPU field table");
                    continue;
                }
                spatial::EffectorGpu& g = eff.effectors[effectorCount++];
                g.op = static_cast<std::uint32_t>(e.op);
                g.blend = static_cast<std::uint32_t>(e.blend);
                g.fieldSlot = fieldSlot;
                g.strength = e.strength;
                g.axisWeight = glm::vec4(e.axis, e.weight);
                g.scaleAxisPad = glm::vec4(e.scaleAxis, e.local ? 1.0f : 0.0f); // w: ADR-1500 local axis
            }
        }
        const bool usesLive = effectorCount > 0;

        // ---- ADR-1181: a Fiber object's streamlines are integrated once a record by the strand pass ----
        FiberStrandUniforms strandUniforms{};
        std::uint32_t strandPulls = 0;
        if (object.source.kind == scene::PrimitiveKind::Fiber && fields != nullptr) {
            for (const scene::Deformer& d : object.deformers) {
                if (!d.enabled || d.kind != scene::DeformerKind::Streamline || strandPulls >= scene::kMaxDeformers) {
                    continue;
                }
                const int slotOf = fields->slotOf(d.field);
                if (slotOf < 0) {
                    continue;
                }
                strandUniforms.pulls[strandPulls++] = glm::vec4(static_cast<float>(slotOf), d.amount,
                                                                std::max(d.falloff, 0.0f), std::max(d.tension, 0.0f));
            }
        }
        const std::uint32_t strandSegments =
            static_cast<std::uint32_t>(std::clamp(object.source.fiberSegments, 1, scene::kMaxFiberSegments));
        const bool strandsActive = strandPulls > 0;

        // Per-object state keyed by name; a duplicate name in the same frame gets its index appended.
        std::string key = object.name;
        if (auto existing = im.objects.find(key); existing != im.objects.end() && existing->second.lastUsed == im.frame) {
            key += "#" + std::to_string(i);
        }
        Impl::ObjectState& state = im.objects[key];
        state.lastUsed = im.frame;
        // A generator's buffer is sized for its largest window once, so the window can move and shrink
        // with no reallocation.
        const std::uint64_t instanceBytes =
            (generated ? genCapacity : static_cast<std::uint64_t>(object.instances.size())) * kInstanceStride;
        // ---- ADR-056 Tier 1: does this layer ask to be simulated, and is there room ----
        // An object with effectors is excluded: the GPU moves its records after this point, so the
        // CPU positions the level-of-detail decision reads would be the wrong ones.
        const wind::SimLod& simLod = object.motion.simulate;
        const int simShare = std::min(simLod.budget, im.simRemaining);
        const bool simWanted = simLod.enabled && windActive && !usesLive && !generated && simShare > 0;
        im.ensureObjectBuffers(state, instanceBytes, usesLive, lodCount, cullActive, instanceCount,
                               simWanted ? instanceCount : 0u,
                               simWanted ? static_cast<std::uint32_t>(simShare) : 0u,
                               leadState != nullptr ? leadState->visible : wgpu::Buffer(nullptr),
                               leadState != nullptr ? leadState->visibleStride : 0u,
                               leadState != nullptr ? leadState->cullLodCount : 0u,
                               strandsActive ? (instanceBytes / kInstanceStride) * (strandSegments + 1u) * 16u : 0u);
        state.usesLive = usesLive;
        state.statsSlot = slot;
        if (!generated &&
            (state.structureVersion != object.structureVersion || state.uploadedCount != object.instances.size())) {
            gpu::writeBuffer(queue, state.instances, 0, object.instances.data(), instanceBytes);
            state.structureVersion = object.structureVersion;
            state.uploadedCount = object.instances.size();
            // The records are what the bounds are made of, so they are rebuilt exactly here and
            // nowhere else: once per scatter, not once per frame.
            state.bounds = instanceBounds(object.instances);
            state.mirroredRecords = static_cast<std::size_t>(
                std::count_if(object.instances.begin(), object.instances.end(), [](const scene::InstanceRecord& r) {
                    return r.scale.x * r.scale.y * r.scale.z < 0.0f;
                }));
            ++stats_.uploads;
        }
        const glm::mat4 model = i < objectMatrices.size() ? objectMatrices[i] : glm::mat4(1.0f);
        // Empty work, eliminated before it is encoded: when the object's whole record set is
        // outside the frustum, past maxDistance or below minScreenRadius, every level's instance
        // count would come back zero. Its four cull dispatches and its indirect draws in every
        // pass -- prepass, lit, each shadow cascade -- are skipped. An object with effectors is
        // excluded because the GPU moves its records after these bounds were taken.
        // ADR-108: the bound has to cover every material part of the asset, or the trunk's radius
        // culls a canopy that is still on screen. `groupRadius` is zero for an object with no parts.
        const float cullRadius = std::max(mesh->cullRadius * sourceScaleOf(object), groupRadius[i]);
        // What the ladder measures with: the tight sphere about the source's box, in world units.
        // Not the cull's sphere -- see shaders/cull.wgsl's note above `lodRadius` and
        // rendering/visibility.hpp. In source units, because that is what the uniform carries and
        // what the shader multiplies by the record and object scales.
        const float lodSourceRadius = std::max(mesh->radius * sourceScaleOf(object),
                                               groupLodRadius[i]);
        // ADR-2421: the Draft city. A mesh object with nothing of its own to cull or simplify, and nothing that moves its
        // vertices or records on the GPU (no effector, deformer, wind or effect lane), is proved out of view on the
        // CPU and, if it is in view, drawn at the simplified level its nearest record's size calls for. Its draws stay
        // direct: no cull pass, no indirect draw, so what it saves is triangles and draws and it adds no dispatch.
        const bool castsShadow = object.castsShadow && !shadowViewPlanes.empty();
        bool draftOk = false;
        bool draftCulled = false;
        bool draftShadowCulled = false;
        int draftLevel = 0;
        if (draftCity_ && !generated && !cullActive && !usesLive && !windActive && state.bounds.valid &&
            object.source.kind == scene::PrimitiveKind::Mesh && object.source.assetMesh &&
            scene.entityFx.recordForProcedural(i) == 0 &&
            std::none_of(object.deformers.begin(), object.deformers.end(),
                         [](const scene::Deformer& d) { return d.enabled; })) {
            if (isPart) {
                draftOk = draftOkOf[leadIndex] != 0;
                draftLevel = draftLevelOf[leadIndex];
            } else {
                draftOk = true;
                scene::LodSettings proof;
                proof.cull = true;
                proof.minScreenRadius = kDraftCityMinScreenPixels;
                const bool limitDistance = scene.detailLimits.proceduralDistanceCull;
                draftCulled = objectFullyCulled(proof, planes, cullCamera, model, state.bounds, cullRadius, limitDistance);
                draftShadowCulled = castsShadow && objectFullyCulledForShadows(proof, shadowViewPlanes, cullCamera, model,
                                                                               state.bounds, cullRadius, limitDistance);
                draftLevel = draftCityLevel(cullCamera, model, state.bounds, lodSourceRadius, im.viewportHeight);
            }
        }
        draftOkOf[i] = draftOk ? 1 : 0;
        draftLevelOf[i] = static_cast<std::int8_t>(draftLevel);
        const bool fullyCulled = isPart ? fullyCulledOf[leadIndex] != 0
                                        : ((cullActive && !usesLive && !generated &&
                                            objectFullyCulled(lodSettings, planes, cullCamera, model,
                                                              state.bounds, cullRadius,
                                                              scene.detailLimits.proceduralDistanceCull)) ||
                                           draftCulled);
        if (fullyCulled) {
            ++stats_.culledObjects;
        }
        // ADR-287: does any shadow view reach this object at all? A separate question from the one
        // above and answered separately -- an object behind the camera can be inside a cascade, and
        // an object the camera sees at 200 m is past every cascade, because the cascades stop at the
        // shadow range. An object with effectors can prove nothing (the GPU moves its records after
        // these bounds were taken), so it builds the list rather than skipping it.
        const bool casts = castsShadow;
        const bool shadowFullyCulled =
            !casts || (isPart ? shadowFullyCulledOf[leadIndex] != 0
                              : ((cullActive && !usesLive && !generated &&
                                  objectFullyCulledForShadows(lodSettings, shadowViewPlanes, cullCamera, model,
                                                              state.bounds, cullRadius,
                                                              scene.detailLimits.proceduralDistanceCull)) ||
                                 draftShadowCulled));
        if (draftOk) {
            ++stats_.draftCityObjects;
            stats_.draftCityReducedLights += draftCityLights_ ? 1u : 0u; // ADR-2515 (draftOk implies the Draft city)
            if (fullyCulled) {
                ++stats_.draftCityCulled;
            } else if (draftLevel > 0 && mesh->indexCount / 3 >= kDraftCityMinTriangles) {
                const Impl::CachedMesh* reduced = im.ensureLodMesh(object, draftLevel);
                if (reduced != nullptr && reduced->indexCount < mesh->indexCount) {
                    lodMeshes[0] = reduced;
                    ++stats_.draftCityLevels[draftLevel - 1];
                }
            }
        }
        if (casts && !shadowFullyCulled) {
            ++stats_.shadowCasterObjects; // ADR-1600
        }
        if (object.material.refraction.enabled() && !fullyCulled) {
            ++stats_.refractiveObjects; // ADR-1603
        }
        // The pass runs when EITHER list has something to say. An object the camera cannot see but
        // a cascade can now costs a cull dispatch it did not used to cost -- that is the price of
        // the second list and it is the whole of it on the CPU side.
        const bool needsCull = cullActive && (!fullyCulled || !shadowFullyCulled);
        // Which rungs this object's records could be on. A part shares its lead's decision
        // (ADR-108), so it shares the range; an object whose records the GPU moves after these
        // bounds were taken can prove nothing and records every level.
        LevelRange levels{};
        levels.highest = static_cast<int>(lodCount) - 1;
        if (cullActive && !usesLive && !generated && state.bounds.valid) {
            if (isPart) {
                levels = levelRangeOf[leadIndex];
            } else {
                // ADR-186 again: with the rungs lifted the thresholds uniform is zeroed, which
                // ends the ladder at rung 0. The proof has to be about the ladder the pass was
                // actually given.
                scene::LodSettings effective = lodSettings;
                if (!scene.detailLimits.proceduralLodRungs) {
                    effective.lodDistances[0] = 0.0f;
                    effective.lodDistances[1] = 0.0f;
                    effective.lodDistances[2] = 0.0f;
                }
                // The ladder's radius, because this proof is about rungs.
                levels = objectLevelRange(effective, cullCamera, model, state.bounds, lodSourceRadius,
                                          bandDetailMin, bandDetailMax, lodHysteresisAllowed_);
            }
        }
        levelRangeOf[i] = levels;

        // ---- ADR-056 Tier 1: choose, integrate, upload ----
        // Everything here is proportional to the *active* set. The grid is built once per scatter;
        // the per-frame work is one pass over the plants that hold a slot, a bounded look at the
        // records near the camera, one contiguous write of the bend array and a handful of writes
        // where the active set changed.
        state.simActive = false;
        if (simWanted && state.dynamics && !fullyCulled) {
            if (state.simVersion != object.structureVersion) {
                state.sim.setInstances(object.instances);
                state.simVersion = object.structureVersion;
            }
            spatial::VegetationSim::Frame sf;
            sf.objectToWorld = model;
            sf.cameraPosition = cullCamera.position;
            sf.projScale = cullCamera.projScale;
            sf.sourceRadius = mesh->cullRadius;
            sf.extentY = windExtent;
            sf.renderTime = static_cast<float>(time.renderTime);
            sf.deltaTime = static_cast<float>(time.deltaTime);
            sf.budget = simShare;
            sf.wind = frameWind;
            sf.response = windResponse;
            sf.motion = object.motion;
            state.sim.update(sf);

            // Clamped rather than assumed: the budget a layer is given varies with what the
            // layers before it took, and the buffer only ever grows.
            const std::uint64_t bendUsed =
                std::min(static_cast<std::uint64_t>(state.sim.slotCount()) * 16, state.bendBytes);
            if (bendUsed > 0) {
                gpu::writeBuffer(queue, state.dynamics, state.bendOffset, state.sim.dynamics().data(), bendUsed);
            }
            const std::span<const std::uint32_t> map = state.sim.slots();
            if (state.sim.slotsDirtyAll()) {
                gpu::writeBuffer(queue, state.dynamics, 0, map.data(), static_cast<std::uint64_t>(map.size()) * 4);
                state.sim.markSlotsUploaded();
            } else {
                for (const auto& span : state.sim.dirtySlots()) {
                    gpu::writeBuffer(queue, state.dynamics, static_cast<std::uint64_t>(span.first) * 4,
                                      map.data() + span.first, static_cast<std::uint64_t>(span.count) * 4);
                    ++stats_.simSlotWrites;
                }
            }
            state.simActive = state.sim.activeCount() > 0;
            im.simRemaining -= static_cast<int>(state.sim.activeCount());
            ++stats_.simObjects;
            stats_.simActive += state.sim.activeCount();
            stats_.simAwake += state.sim.awakeCount();
            stats_.simExamined += state.sim.examinedCount();
        } else if (state.sim.activeCount() > 0) {
            // The layer stopped asking. Hand every slot back and let the shader fall through to
            // Tier 0 -- which is what the buffer already says once the map is cleared.
            spatial::VegetationSim::Frame off;
            off.motion = object.motion;
            off.motion.simulate.enabled = false;
            state.sim.update(off);
            const std::span<const std::uint32_t> map = state.sim.slots();
            if (state.dynamics && !map.empty()) {
                gpu::writeBuffer(queue, state.dynamics, 0, map.data(), static_cast<std::uint64_t>(map.size()) * 4);
            }
        }
        if (usesLive) {
            eff.objectToWorld = model;
            eff.worldToObjectRotation = glm::mat4(glm::transpose(rotationOf(model)));
            eff.info = glm::uvec4(instanceCount, effectorCount, 0u, 0u);
            gpu::writeBuffer(queue, state.effectorUniforms, 0, &eff, sizeof(eff));
            im.computeItems.push_back(Impl::ComputeItem{.state = &state, .count = instanceCount});
            ++stats_.effectorObjects;
            stats_.effectorInstances += instanceCount;
            stats_.effectors += effectorCount;
        }
        if (strandsActive && state.strands) {
            im.ensureStrandGroup(state, usesLive ? state.live : state.instances,
                                 usesLive ? state.liveBytes : state.instanceBytes);
            strandUniforms.model = model;
            strandUniforms.info = glm::uvec4(instanceCount, strandSegments + 1u, strandPulls, 0u);
            strandUniforms.shape = glm::vec4(object.source.fiberLength / static_cast<float>(strandSegments), 0.0f,
                                             0.0f, 0.0f);
            gpu::writeBuffer(queue, state.strandUniforms, 0, &strandUniforms, sizeof(strandUniforms));
            im.strandItems.push_back(Impl::StrandItem{.state = &state, .count = instanceCount});
            ++stats_.fiberStrandObjects;
            stats_.fiberStrands += instanceCount;
        }
        // ---- ADR-1117: the generator kernel writes this frame's window into the record buffer ----
        if (generated) {
            const GeneratorUniforms gu = packGenerator(object, genWindow);
            im.ensureGeneratorState(state);
            gpu::writeBuffer(queue, state.generatorUniforms, 0, &gu, sizeof(gu));
            const bool tiles = object.distribution.generator.isTiles(); // ADR-1950
            if (tiles) {
                const scene::GeneratorSpec& gs = object.distribution.generator;
                static const scene::TileDynamics kStill{};
                const GeneratorTileUniforms tu = packGeneratorTiles(
                    object, generatorCameraSpace(object, objectModel, scene.camera.position), generatorReach,
                    gs.dynamics ? scene.environment.tileDynamics : kStill, // ADR-1966: a layer may opt out
                    static_cast<float>(time.renderTime)); // ADR-1953
                gpu::writeBuffer(queue, state.generatorTileUniforms, 0, &tu, sizeof(tu));
            }
            im.generatorItems.push_back(
                Impl::GeneratorItem{.state = &state,
                                    .countX = static_cast<std::uint32_t>(genWindow.countX),
                                    .countZ = static_cast<std::uint32_t>(genWindow.countZ),
                                    .tiles = tiles,
                                    .contours = tiles && object.distribution.generator.contours &&
                                                scene.environment.tileDynamics.contourInterval > 0.0f});
            state.generatorWindow = genWindow;
            state.generatorFrame = im.frame;
            ++stats_.generatorObjects;
            stats_.generatorCells += genWindow.cells();
            stats_.generatorBytes += state.instanceBytes;
        }

        // ---- deformer/time block (every frame) ----
        ProceduralUniforms u{};
        const std::size_t deformerCount = std::min<std::size_t>(object.deformers.size(), scene::kMaxDeformers);
        std::uint32_t enabled = 0;
        bool pathMirrors = false; // ADR-3365: as procedural.wgsl's handedness, a path run backwards turns the mesh over
        for (std::size_t d = 0; d < static_cast<std::size_t>(scene::kMaxDeformers); ++d) {
            if (d < deformerCount) {
                const auto& deformer = object.deformers[d];
                int fieldSlot = -1;
                if ((deformer.kind == scene::DeformerKind::Field || deformer.kind == scene::DeformerKind::Streamline) &&
                    fields != nullptr) {
                    fieldSlot = fields->slotOf(deformer.field);
                    if (deformer.enabled && fieldSlot >= 0) {
                        ++stats_.fieldDeformers;
                    }
                }
                int splineSlot = -1;
                float pathScale = 0.0f;
                if (deformer.kind == scene::DeformerKind::Path && splines != nullptr &&
                    deformer.space == scene::DeformSpace::Local) {
                    splineSlot = splines->slotOf(deformer.spline);
                    if (splineSlot >= 0) {
                        // "fit" (pathScale 0): the source extent along the axis maps to the length.
                        pathScale = deformer.pathScale;
                        if (pathScale == 0.0f) {
                            const glm::vec3 axis = safeNormalize(deformer.axis, glm::vec3(0.0f, 1.0f, 0.0f));
                            const float extent = glm::dot(glm::abs(axis), mesh->boundsMax - mesh->boundsMin);
                            const float length = splines->header().info[splineSlot].x;
                            pathScale = length / std::max(extent, 1e-6f);
                        }
                        if (deformer.enabled) {
                            ++stats_.pathDeformers;
                        }
                    }
                }
                u.deformers[d] = packDeformer(deformer, fieldSlot, splineSlot, pathScale);
                if (deformer.kind == scene::DeformerKind::Streamline) {
                    // ADR-1181: y = the strand buffer's segments per fiber, z = 1 when it is bound (the
                    // vertex stage reads the centre line instead of integrating it).
                    u.deformers[d].params.y = static_cast<float>(strandSegments);
                    u.deformers[d].params.z = strandsActive && state.strands ? 1.0f : 0.0f;
                }
                enabled += deformer.enabled ? 1u : 0u;
                if (deformer.enabled && deformer.kind == scene::DeformerKind::Path && splineSlot >= 0 &&
                    u.deformers[d].params.y < 0.0f && u.deformers[d].centerAmount.w > 0.5f) {
                    pathMirrors = !pathMirrors;
                }
            } else {
                u.deformers[d].axisKind = glm::vec4(0.0f, 1.0f, 0.0f, -1.0f);
            }
        }
        // ADR-1401: an authored finite-difference step, else 1/1000 of the mesh's radius.
        const float normalStep = object.normalStep > 0.0f ? object.normalStep : 1e-3f * mesh->radius;
        // ADR-1590: w = 1 when a depth-only draw (the prepass, the shadow views) must run the material program for the
        // cutout -- a masked material whose program writes opacity (ADR-1371). Otherwise the program cannot change the
        // depth, and the depth draw skips it and the two finite-difference chain evaluations that feed its normal.
        const bool depthCut = scene::depthDrawRunsProgram(object.material.alphaMode == scene::AlphaMode::Mask,
                                                          programNamed(scene, object.material.program));
        u.timeInfo = glm::vec4(static_cast<float>(time.renderTime), static_cast<float>(deformerCount), normalStep,
                               depthCut ? 1.0f : 0.0f);
        // ---- ADR-055 Tier 0 vegetation motion ----
        // The whole species model is resolved here, once per draw: two oscillator transfer
        // functions and a phase lag become three gains and a delay, and the vertex stage does
        // arithmetic. windSway.w gates it, and is uniform across the draw, so a boulder layer with
        // no sensitivity costs exactly what it cost before this existed.
        u.windSway = glm::vec4(0.0f);
        u.windTiming = glm::vec4(0.0f, 0.0f, 1.0f, 0.0f);
        u.windPlant = glm::vec4(0.0f, 0.0f, 1.0f, 0.0f);
        if (windActive) {
            const wind::MotionResponse& r = windResponse;
            u.windSway = glm::vec4(r.steadyGain, r.gustGain, r.flutterGain, 1.0f);
            u.windTiming = glm::vec4(r.swayDelay, r.flutterOmega, r.bendCurve, r.bendLimit);
            u.windPlant = glm::vec4(windBaseY, 1.0f / windExtent, windExtent, r.amplitudeVariance);
            ++stats_.windObjects;
        }
        // ADR-057: the living chromatic field. Wavelength is pre-inverted and the drift rate turned
        // into radians per second here, so the vertex stage spends no divides.
        const auto& mv = object.materialVariation;
        u.chroma = glm::vec4(0.0f);
        if (mv.chromaDrift > 0.0f && mv.chromaDriftScale > 1e-3f) {
            u.chroma = glm::vec4(mv.chromaDrift, wind::kTau / mv.chromaDriftScale,
                                 wind::kTau * mv.chromaDriftSpeed, 0.0f);
        }
        // ADR-904: chroma.w switches on the vertex stage's reading of the instance's emission
        // variation as a hue rotation and a gain -- the form the shader applies once, after a
        // program that writes emission and leaves the variation to the engine. Uniform per draw, and
        // off for everything else (no program, a program that keeps the material's emission, or one
        // that reads the instance's emission itself), which is the vertex stage it always was.
        if (const scene::MaterialProgram* program = programNamed(scene, object.material.program);
            program != nullptr && program->writesEmission() && !program->emissionReadsInstance()) {
            u.chroma.w = 1.0f;
        }
        // Velocity needs the same chain evaluated at the previous frame's time (ADR-035); prevInfo.y
        // switches the Tier 1 lookup on, and is uniform across the draw.
        u.prevInfo = glm::vec4(static_cast<float>(time.renderTime - time.deltaTime),
                               state.simActive ? 1.0f : 0.0f, 0.0f, 0.0f);
        // ADR-1073: the wire lines' colour, opacity and width (read only by the line entries).
        {
            const scene::WireLines& w = object.material.wire;
            u.wire = glm::vec4(glm::max(w.color, glm::vec3(0.0f)) * std::max(w.intensity, 0.0f),
                               std::clamp(w.opacity, 0.0f, 1.0f));
            u.prevInfo.w = std::max(w.width, 0.0f);
        }
        // Step 1 of the transform chain. It is a uniform rather than a baked mesh because
        // source/position|rotation|scale animate; the shader applies it before the deformers so
        // the GPU matches ProceduralGeometry::instanceMatrix().
        u.sourceMatrix = object.sourceTransform.matrix();
        u.sourceNormalMatrix = glm::transpose(glm::inverse(u.sourceMatrix));
        int emissiveSlot = -1;
        if (fields != nullptr && !object.emissiveField.empty() && object.emissiveFieldAmount != 0.0f) {
            emissiveSlot = fields->slotOf(object.emissiveField);
        }
        const bool isPoint = object.source.kind == scene::PrimitiveKind::Point;
        // One slot per LOD level. A level whose mesh is an impostor quad takes the same shader path
        // as a Point source; fieldInfo.w switches the visible-list indirection on.
        //
        // The flag comes from the *mesh* and not from the level index. It used to read
        // `isPoint || level >= 2`, which was true when ADR-029 wrote it and false from ADR-085
        // onwards: that ADR gave a Mesh source simplified meshes at every level, and those were
        // then drawn through the billboard path -- their vertices taken as offsets in the camera's
        // basis, skipping the source transform and the deformer stack. A 14 m production tree drew
        // at rung 2 as a 7.3 m flat shape centred on the foot of its trunk (measured:
        // tests/rendering/test_lod_gpu.cpp).
        // With the defaults (no culling, one level) this is the single write it has always been.
        // The levels differ in one float, and their slots are contiguous, so they go up as one
        // write rather than as lodCount of them (four per object, forty-eight in a world frame).
        // ADR-1959: the slab fast path, for what it provably draws the same -- a plain box (no bevel), nothing that bends
        // a vertex (no enabled deformer, no wind, no effect lanes), not refractive. Level 0 becomes the slab mesh; any
        // further LOD level keeps its own mesh and the general path.
        // ADR-3365: a mirrored object draws its meshes wound the other way, so the faces its passes cull are its inside.
        // A quad turned to the camera and a fiber's strip are built in the shader and drawn from both sides.
        const bool someMirrored = !generated && state.mirroredRecords > 0;
        const bool mixedWinding = someMirrored && state.mirroredRecords < object.instances.size();
        const bool mirrored = !mixedWinding && !isPoint && object.source.kind != scene::PrimitiveKind::Fiber &&
                              ((mirrors(model) != mirrors(u.sourceMatrix)) != (someMirrored != pathMirrors));
        if (mirrored) {
            for (std::uint32_t level = 0; level < lodCount; ++level) {
                const int source = level == 0 && lodMeshes[0] != mesh ? draftLevel : static_cast<int>(level);
                if (const Impl::CachedMesh* wound = im.ensureLodMesh(object, source, true); wound != nullptr) {
                    lodMeshes[level] = wound;
                }
            }
        }
        bool slabDraw = false;
        if (object.slabs && !mirrored && !mixedWinding && object.source.kind == scene::PrimitiveKind::Box && object.source.bevel <= 0.0f &&
            enabled == 0 && !windActive && !leans && scene.entityFx.recordForProcedural(i) == 0 &&
            !object.material.refraction.enabled() && im.pipelineSlab && im.pipelineSlabDepth &&
            im.pipelineSlabShadow) {
            if (const Impl::CachedMesh* slabMesh = im.ensureSlabMesh(object); slabMesh != nullptr) {
                lodMeshes[0] = slabMesh;
                slabDraw = true;
                u.windPlant = scene::slabFarRule(object); // ADR-1959 (amended): the far-tile rule
                // CP-A r3: the side rule's threshold (windTiming is free on a slab draw too: no wind)
                u.windTiming = glm::vec4(object.slabSidePixels > 0.0f ? object.slabSidePixels
                                                                      : 2.0f * std::max(object.slabFarPixels, 0.0f),
                                         object.slabDebugFaces ? 1.0f : 0.0f, scene::slabRuleScale(object),
                                         std::max(object.slabEdgeOn, 0.0f)); // ADR-2004: the edge-on sides
            }
        }
        im.deformerStaging.assign(static_cast<std::size_t>(lodCount) * kDeformerSlotStride, 0);
        for (std::uint32_t level = 0; level < lodCount; ++level) {
            const bool billboard =
                isPoint || (lodMeshes[level] != nullptr && lodMeshes[level]->impostor);
            // ADR-1180: 2 = the fiber path (a camera-facing strip along the fiber's centre line).
            const float facing = object.source.kind == scene::PrimitiveKind::Fiber ? 2.0f : (billboard ? 1.0f : 0.0f);
            u.fieldInfo = glm::vec4(static_cast<float>(emissiveSlot), object.emissiveFieldAmount, facing,
                                    cullActive ? 1.0f : 0.0f);
            // ADR-155: this rung's tier. Rung tracks projected size, so demoting from rung N
            // down leaves everything nearer the camera at Full. No hero check is needed and none
            // is possible here -- heroes live on the Composition, not the Scene the renderer sees
            // -- but a hero is by definition large on screen and therefore already at rung 0.
            // `elder-crown` measures ~330 px across in the canonical frame.
            const bool demote = scene::proceduralRungDemoted(flatTierFromRung_, level, object.flatFarRungs); // ADR-1576
            // ADR-2515: the Draft city's lights. A Draft city object shades at least at ReducedLights, whose local-light
            // budget reads the froxel list best first (SceneRenderer writes it in rank order whenever this is on).
            const bool cityLights = draftCity_ && draftCityLights_ && draftOk;
            u.prevInfo.z = demote ? static_cast<float>(MaterialTierFlatValue)
                                  : (cityLights ? static_cast<float>(static_cast<std::uint8_t>(MaterialTier::ReducedLights))
                                                : 0.0f);
            std::memcpy(im.deformerStaging.data() + static_cast<std::size_t>(level) * kDeformerSlotStride, &u,
                        sizeof(u));
        }
        gpu::writeBuffer(queue, state.deformers, 0, im.deformerStaging.data(), im.deformerStaging.size());
        if (isPoint) {
            ++stats_.pointObjects;
        }

        if (needsCull && sharesCull) {
            // The lead classifies these records; this part needs only its own indirect args
            // written from the lead's per-level counts, with its own mesh's index counts. It is
            // appended to the lead's uniform, which is uploaded after this loop precisely so a
            // part reached later can still get into it.
            CullPassUniforms& lead = im.cullUniformStaging[cullItemOf[leadIndex]];
            const std::uint32_t used = lead.fanoutInfo.x;
            if (used < kMaxCullFanout) {
                CullFanout& entry = lead.fanout[used];
                // x = the part's camera slot, y = its shadow caster list's (ADR-287).
                entry.slot = glm::uvec4(slot, kShadowSlotBase + slot, 0u, 0u);
                entry.indexCounts = glm::uvec4(0u);
                for (std::uint32_t level = 0; level < lodCount; ++level) {
                    entry.indexCounts[static_cast<int>(level)] = lodMeshes[level]->indexCount;
                }
                lead.fanoutInfo.x = used + 1;
            }
        } else if (needsCull) {
            CullPassUniforms cull{};
            cull.objectToWorld = model;
            for (std::size_t k = 0; k < planes.size(); ++k) {
                cull.planes[k] = planes[k];
            }
            cull.cameraPos = glm::vec4(cullCamera.position, cullCamera.projScale);
            // The object matrix's largest column length: the instance scale is in the record, this
            // is the rest of the world scale the bounding sphere has to account for.
            float objectScale = 0.0f;
            for (int c = 0; c < 3; ++c) {
                objectScale = std::max(objectScale, glm::length(glm::vec3(model[c])));
            }
            // ADR-186: an offline render lifts the distance limits. Zero is already this pass's
            // "no limit" for both, and a zero first threshold already ends the ladder at rung 0
            // (see LodSettings), so lifting them needs no shader change and no second code path --
            // the uniform is simply filled with the values that mean "everything, at full detail".
            //
            // Frustum culling is untouched either way. It removes only what is off screen, which is
            // not a reduction in what the frame shows.
            const bool limitDistance = scene.detailLimits.proceduralDistanceCull;
            const bool limitRungs = scene.detailLimits.proceduralLodRungs;
            cull.limits = glm::vec4(limitDistance ? std::max(lodSettings.maxDistance, 0.0f) : 0.0f,
                                    limitDistance ? std::max(lodSettings.minScreenRadius, 0.0f) : 0.0f,
                                    cullRadius, std::max(objectScale, 1e-6f));
            cull.thresholds = limitRungs ? glm::vec4(lodSettings.lodDistances[0], lodSettings.lodDistances[1],
                                                     lodSettings.lodDistances[2], lodSourceRadius)
                                         : glm::vec4(0.0f, 0.0f, 0.0f, lodSourceRadius);
            cull.stability = glm::vec4(std::clamp(lodSettings.lodSpread, 0.0f, 0.5f),
                                       lodHysteresisAllowed_
                                           ? std::clamp(lodSettings.lodHysteresis, 0.0f, 0.5f)
                                           : 0.0f,
                                       0.0f, 0.0f);
            const std::uint32_t blocks = std::max((instanceCount + kCullScanBlock - 1) / kCullScanBlock, 1u);
            cull.counts = glm::uvec4(instanceCount, lodCount, state.visibleStride, blocks);
            // ADR-038: the composition's depth bands thin instances and move the LOD ladder.
            // With no bands the count is zero and classification is unchanged.
            std::uint32_t bandCount = 0;
            for (const scene::DepthLayer& layer : scene.composition.layers) {
                if (bandCount >= kMaxCullDepthLayers) {
                    break;
                }
                cull.depthLayers[bandCount++] = glm::vec4(layer.start, layer.end, layer.density, layer.detail);
            }
            cull.flags = glm::uvec4(lodSettings.cull ? 1u : 0u, lodSettings.lodByScreenSize ? 1u : 0u, slot, bandCount);
            // ADR-287. The shadow half of the pass runs only for an object some shadow view can
            // reach: a scatter the cascades cannot see pays exactly what it paid before, which is
            // most of an outdoor frame's ecology, because the cascades stop at 77 m.
            cull.shadowInfo = glm::uvec4(shadowFullyCulled ? 0u : 1u, kShadowSlotBase + slot, 0u, 0u);
            cull.indexCounts = glm::uvec4(0u);
            for (std::uint32_t level = 0; level < lodCount; ++level) {
                cull.indexCounts[static_cast<int>(level)] = lodMeshes[level]->indexCount;
            }
            cullItemOf[i] = im.cullItems.size();
            im.cullUniformStaging.push_back(cull);
            const std::uint32_t levelAxis = shadowFullyCulled ? lodCount : lodCount * 2;
            im.cullItems.push_back(Impl::CullItem{.state = &state,
                                                  .count = instanceCount,
                                                  .lodCount = lodCount,
                                                  .levels = levelAxis,
                                                  .blocks = blocks,
                                                  .usesLive = usesLive});
            state.lastCullFrame = im.frame;
            ++stats_.cullObjects;
            if (!shadowFullyCulled) {
                ++stats_.shadowCullObjects;
            }
        }

        // ---- object slot: exactly the entity ObjectUniforms fields ----
        const auto& m = object.material;
        ObjectUniforms obj{};
        obj.model = model;
        obj.normalMatrix = glm::transpose(glm::inverse(obj.model));
        obj.prevModel = state.hasPrevModel ? state.prevModel : model;
        state.prevModel = model;
        state.hasPrevModel = true;
        obj.baseColor = glm::vec4(m.baseColor, m.opacity);
        obj.emissive = glm::vec4(m.emissiveColor, m.emissiveIntensity);
        obj.material = glm::vec4(m.roughness, m.metallic, m.normalScale, m.occlusionStrength);
        // ADR-903/905: the object's emission lane -- its node's boost, its part's gain, its scatter
        // layer's gain and hue -- applied after the program to every instance of this draw.
        obj.emission = glm::vec4(object.emissionGain, object.emissionHue, 0.0f, 0.0f);
        {
            const auto toon = packToon(m.toon); // ADR-1071
            obj.toon0 = toon[0];
            obj.toon1 = toon[1];
            obj.toon2 = toon[2];
        }
        if (leans) {
            obj.press = glm::vec4(givesWay, windBaseY, windExtent, 0.0f);
            obj.pressRoot = glm::vec4(0.0f, 0.0f, halfWide, 0.0f);
        }
        obj.press.w = object.unmarked ? 1.0f : 0.0f; // ADR-3247
        obj.optics = packOptics(m); // ADR-1143
        const PackedRefraction refraction = packRefraction(m, refractionDispersion_); // ADR-1603, ADR-1640
        obj.refraction0 = refraction.lane0;
        obj.refraction1 = refraction.lane1;
        std::uint32_t mask = 0;
        auto has = [&](const scene::TextureRef& ref) {
            return ref.valid() && ref.texture < scene.textures.size() && !scene.textures[ref.texture].isHdr();
        };
        if (has(m.baseColorTexture)) mask |= 1;
        if (has(m.metallicRoughnessTexture)) mask |= 2;
        if (has(m.normalTexture)) mask |= 4;
        if (has(m.emissiveTexture)) mask |= 8;
        if (has(m.occlusionTexture)) mask |= 16;
        // Blend materials are drawn opaque in this phase: alpha mode 0 keeps the shader's opaque path.
        const float alphaMode = m.alphaMode == scene::AlphaMode::Mask ? 1.0f : 0.0f;
        obj.flags = glm::vec4(alphaMode, m.alphaCutoff, m.unlit ? 1.0f : 0.0f, static_cast<float>(mask));
        // x = the ADR-030 `objectId` material input; y = material id and z = bloom weight feed the
        // identifier and emission targets (ADR-035).
        // Tagged, because this `i` counts procedurals and the scene renderer's counts entities.
        // Untagged they are the same small numbers, and a click on a scattered tree resolved as
        // whichever entity shared its index.
        obj.ids = glm::vec4(static_cast<float>(scene::packPickId(scene::PickSpace::Procedural, i)),
                            static_cast<float>(i + 1), 1.0f, 0.0f);
        // ADR-703 (FXL): the owner's effect lanes. Every instance of this object -- and of each of
        // the asset's other material parts, which the builder maps to the same record -- takes
        // them; an object no lane effect touches keeps both zero, the shader's early-out.
        if (const std::uint32_t record = scene.entityFx.recordForProcedural(i);
            record != 0 && record < scene.entityFx.records.size()) {
            obj.fxA = scene.entityFx.records[record].lanes[world::kFxLaneA];
            obj.fxB = scene.entityFx.records[record].lanes[world::kFxLaneB];
        }
        const bool fxTwoSided = (static_cast<std::uint32_t>(obj.fxA.z + 0.5f) & world::kFxClip) != 0;
        // ADR-1673: the unlit fast path draws only what it provably shades the same: unlit, not masked (the full path
        // discards there), no textures, no effect lanes, no refraction, and a program (if any) of the eligible kind.
        bool unlitFast = false;
        if (im.unlitFastEnabled && m.unlit && m.alphaMode != scene::AlphaMode::Mask && mask == 0 && obj.fxA.z == 0.0f &&
            !m.refraction.enabled()) {
            if (m.program.empty()) {
                unlitFast = true;
            } else {
                for (const scene::MaterialProgram& prog : scene.materialPrograms) {
                    if (prog.name == m.program) {
                        unlitFast = prog.unlitFastEligible();
                        break;
                    }
                }
            }
        }
        const std::uint32_t offset = slot * kObjectStride;
        std::memcpy(im.staging.data() + offset, &obj, sizeof(obj));

        im.items.push_back(Impl::DrawItem{.objectIndex = i,
                                          .meshes = lodMeshes,
                                          .state = &state,
                                          .offset = offset,
                                          .instanceCount = instanceCount,
                                          .lodCount = lodCount,
                                          .indirect = cullActive,
                                          .fullyCulled = fullyCulled,
                                          .shadowFullyCulled = shadowFullyCulled,
                                          .levels = levels,
                                          .fxTwoSided = fxTwoSided,
                                          .unlitFast = unlitFast});
        if (object.material.wire.enabled() && !isPoint) {
            im.items.back().wire = im.ensureWireMesh(object); // ADR-1073
        }
        im.items.back().slab = slabDraw;
        im.items.back().mixedWinding = mixedWinding;
        // ADR-2237: decided every frame from this frame's deformer stack, so a toggle switches the variant with it.
        im.items.back().plain = im.plainEnabled && enabled == 0;
        // ADR-2510: a Draft city object the batch can draw the same -- the plain chain (no deformer, wind, effect lane or
        // slab), an opaque mesh (not masked, not refractive, no lines), no emissive field and no living chroma, the
        // per-draw block shared with a frame's other members -- draws through the batch: its mesh is a range of the
        // shared buffers, its records are in the batch's record buffer, and it costs one DrawIndexed in each pass that
        // draws it and no bind group of its own. It is drawn in the passes ADR-2421 already chose, at the level it chose.
        if (batchOn && draftOk && (!fullyCulled || (casts && !shadowFullyCulled)) && im.items.back().plain &&
            !slabDraw && !isPoint && !m.refraction.enabled() && m.alphaMode != scene::AlphaMode::Mask &&
            !m.wire.enabled() && emissiveSlot < 0 && u.chroma.x == 0.0f && u.windSway.w == 0.0f &&
            obj.fxA.z == 0.0f && lodMeshes[0] != nullptr && !lodMeshes[0]->impostor && i < kMaxProceduralObjects) {
            Impl::Batch& b = im.batch;
            Impl::BatchMember& member = b.memberCpu[i];
            if (member.owner != &state) {
                member = Impl::BatchMember{}; // another object at this index (the scene's list changed)
                member.owner = &state;
            }
            const std::uint32_t variant = im.batchProcVariant(im.deformerStaging.data());
            const Impl::BatchRange* range = variant != ~0u ? im.batchRange(*lodMeshes[0], encoder) : nullptr;
            if (range != nullptr && im.batchRecords(i, object, scene.identity)) {
                if (!member.matricesWritten ||
                    std::memcmp(&member.matrices.source, &u.sourceMatrix, sizeof(glm::mat4)) != 0) {
                    member.matrices.source = u.sourceMatrix;
                    member.matrices.sourceNormal = u.sourceNormalMatrix;
                    member.matricesWritten = true;
                    gpu::writeBuffer(queue, b.members, static_cast<std::uint64_t>(i) * sizeof(BatchMemberGpu), &member.matrices,
                                      sizeof(BatchMemberGpu));
                }
                b.slotCpu[i] = slot;
                Impl::BatchDraw draw;
                draw.object = static_cast<std::uint32_t>(i);
                draw.range = range;
                draw.recordBase = member.recordBase;
                draw.recordCount = member.recordCount;
                draw.procVariant = variant;
                draw.twoSided = m.doubleSided || fxTwoSided || mixedWinding;
                draw.unlitFast = unlitFast;
                draw.camera = !fullyCulled;
                draw.shadow = casts && !shadowFullyCulled;
                b.draws.push_back(draw);
                im.items.back().batched = true;
                ++stats_.draftCityBatched;
            }
        }
        ++stats_.objects;
        stats_.sourceVertices += mesh->vertexCount;
        stats_.sourceTriangles += mesh->indexCount / 3;
        // ADR-108: a spatial instance, counted once. The parts of a multi-material asset are one
        // placement drawn several times; adding their record sets up reported one tree as two.
        // `logicalTriangles` below is deliberately NOT deduplicated -- it is the geometry the
        // object contains, and each part contains its own.
        if (!isPart) {
            stats_.instances += instanceCount;
        }
        stats_.logicalTriangles += static_cast<std::uint64_t>(mesh->indexCount / 3) * instanceCount;
        stats_.instanceBufferBytes += state.instanceBytes + (usesLive ? state.liveBytes : 0);
        stats_.deformers += enabled;
        stateOf[i] = &state;
        fullyCulledOf[i] = fullyCulled ? 1 : 0;
        shadowFullyCulledOf[i] = shadowFullyCulled ? 1 : 0;
        ++slot;
    }
    // ADR-108: the cull uniforms, once every material part that joins a lead has been seen.
    for (std::size_t c = 0; c < im.cullItems.size(); ++c) {
        gpu::writeBuffer(queue, im.cullItems[c].state->cullUniforms, 0, &im.cullUniformStaging[c],
                          sizeof(CullPassUniforms));
    }
    if (slot > 0) {
        gpu::writeBuffer(queue, im.objectUniforms, 0, im.staging.data(), static_cast<std::size_t>(slot) * kObjectStride);
    }
    if (!im.batch.draws.empty()) {
        im.batchUpload(objectCount); // ADR-2510
    }

    // ---- ADR-1117: the generator pass, before the effectors (which read what it writes) ----
    if (!im.generatorItems.empty()) {
        wgpu::ComputePassDescriptor desc{};
        desc.label = "procedural-generators";
        desc.timestampWrites =
            im.timeline != nullptr ? im.timeline->mark("generators", gpu::FrameTimeline::PassKind::Compute) : nullptr;
        wgpu::ComputePassEncoder cp = encoder.BeginComputePass(&desc);
        for (const auto& item : im.generatorItems) {
            cp.SetPipeline(item.tiles ? im.generatorTilesPipeline : im.generatorPipeline);
            cp.SetBindGroup(0, item.state->generatorGroup);
            cp.DispatchWorkgroups((item.countX + 7) / 8, (item.countZ + 7) / 8);
            ++stats_.generatorDispatches;
            if (item.contours) { // ADR-1970: reads the heights the dispatch above wrote (WebGPU orders the two)
                cp.SetPipeline(im.generatorContourPipeline);
                cp.DispatchWorkgroups((item.countX + 7) / 8, (item.countZ + 7) / 8);
                ++stats_.generatorDispatches;
            }
        }
        cp.End();
    }

    // ---- the effector pass: one compute pass, one dispatch per object with effectors ----
    if (!im.computeItems.empty()) {
        wgpu::ComputePassDescriptor desc{};
        desc.label = "procedural-effectors";
        desc.timestampWrites = im.timeline != nullptr ? im.timeline->mark("effectors", gpu::FrameTimeline::PassKind::Compute) : nullptr;
        wgpu::ComputePassEncoder cp = encoder.BeginComputePass(&desc);
        cp.SetPipeline(im.effectorPipeline);
        for (const auto& item : im.computeItems) {
            cp.SetBindGroup(0, item.state->computeGroup);
            cp.DispatchWorkgroups((item.count + kEffectorWorkgroup - 1) / kEffectorWorkgroup);
        }
        cp.End();
        ++stats_.effectorDispatches;
        im.passThisFrame = true;
        stats_.effectorPassMs = im.lastEffectorMs;
    }

    // ---- ADR-1181: the strand pass, after the effectors (it reads the records they moved) ----
    if (!im.strandItems.empty()) {
        wgpu::ComputePassDescriptor desc{};
        desc.label = "procedural-fiber-strands";
        desc.timestampWrites =
            im.timeline != nullptr ? im.timeline->mark("fiberStrands", gpu::FrameTimeline::PassKind::Compute) : nullptr;
        wgpu::ComputePassEncoder cp = encoder.BeginComputePass(&desc);
        cp.SetPipeline(im.strandPipeline);
        for (const auto& item : im.strandItems) {
            cp.SetBindGroup(0, item.state->strandGroup);
            cp.DispatchWorkgroups((item.count + kStrandWorkgroup - 1) / kStrandWorkgroup);
        }
        cp.End();
    }

    // ---- the cull pass: classify, then a stable per-level compaction (cull.wgsl) ----
    // Encoded after the effector pass so it sees the live records; dispatches inside one pass are
    // ordered, so reduce feeds top feeds scatter, and the y dimension of a dispatch is the LOD level.
    if (!im.cullItems.empty()) {
        // Every slot the shader writes is written unconditionally, but slots of objects that
        // stopped culling must not linger: zero the used prefix each frame (a few KB).
        const std::size_t statsBytes = static_cast<std::size_t>(slot) * kCullStatsStride * sizeof(std::uint32_t);
        if (statsBytes > 0) {
            im.statsZero.assign(static_cast<std::size_t>(slot) * kCullStatsStride, 0u);
            gpu::writeBuffer(queue, im.cullStats, 0, im.statsZero.data(), statsBytes);
            // ADR-287: and the shadow caster list's prefix, which is the same slots offset by
            // kShadowSlotBase. An object that stopped casting between frames must not leave its
            // last caster count sitting where a reader will add it up.
            gpu::writeBuffer(queue, im.cullStats,
                              static_cast<std::uint64_t>(kShadowSlotBase) * kCullStatsStride *
                                  sizeof(std::uint32_t),
                              im.statsZero.data(), statsBytes);
        }
        wgpu::ComputePassDescriptor desc{};
        desc.label = "procedural-cull";
        desc.timestampWrites = im.timeline != nullptr ? im.timeline->mark("cull", gpu::FrameTimeline::PassKind::Compute) : nullptr;
        wgpu::ComputePassEncoder cp = encoder.BeginComputePass(&desc);
        cp.SetPipeline(im.cullClassifyPipeline);
        for (const auto& item : im.cullItems) {
            cp.SetBindGroup(0, item.usesLive ? item.state->cullGroupLive : item.state->cullGroup);
            cp.DispatchWorkgroups((item.count + kCullWorkgroup - 1) / kCullWorkgroup);
        }
        const auto scanStage = [&](const wgpu::ComputePipeline& pipeline, bool oneBlock) {
            cp.SetPipeline(pipeline);
            for (const auto& item : im.cullItems) {
                cp.SetBindGroup(0, item.usesLive ? item.state->cullGroupLive : item.state->cullGroup);
                // `levels` is the doubled axis when this object builds a shadow caster list too
                // (ADR-287): the compaction runs once per list per rung, and the classification --
                // the per-record half -- still runs once.
                cp.DispatchWorkgroups(oneBlock ? 1u : item.blocks, item.levels);
            }
        };
        scanStage(im.cullReducePipeline, false);
        scanStage(im.cullTopPipeline, true);
        scanStage(im.cullScatterPipeline, false);
        cp.End();
        // ADR-1073: a culled object's lines draw the camera list's LOD 0 instances. Their indirect args
        // are the edge list's index count with the instance count the cull just wrote for level 0.
        for (const auto& item : im.items) {
            if (item.wire == nullptr || !item.indirect || item.fullyCulled) {
                continue;
            }
            const std::uint64_t slotOffset = static_cast<std::uint64_t>(item.state->statsSlot) * kIndirectStride;
            const std::array<std::uint32_t, 5> args{item.wire->indexCount, 0u, 0u, 0u, 0u};
            gpu::writeBuffer(queue, im.wireArgs, slotOffset, args.data(), sizeof(args));
            const std::uint64_t level0 =
                static_cast<std::uint64_t>(item.state->statsSlot) * scene::kMaxLodLevels * kIndirectStride;
            encoder.CopyBufferToBuffer(im.indirectArgs, level0 + 4, im.wireArgs, slotOffset + 4, 4);
        }
        ++stats_.cullDispatches;
        im.cullPassThisFrame = true;
        stats_.cullMs = im.lastCullMs;
        // Non-blocking stats readback: copy into a free ring slot, mapped by collectTimings().
        for (std::size_t i = 0; i < im.statsSlots.size(); ++i) {
            if (!im.statsSlots[i].inFlight) {
                encoder.CopyBufferToBuffer(im.cullStats, 0, im.statsSlots[i].read, 0, im.cullStats.GetSize());
                im.pendingStatsSlot = static_cast<int>(i);
                break;
            }
        }
    }
    // Aggregate whatever the latest completed readback holds. Over the *leads* only: a part shares
    // its lead's spatial instances, so adding its counts here would report one culled tree twice.
    for (const auto& item : im.cullItems) {
        const std::size_t base = static_cast<std::size_t>(item.state->statsSlot) * kCullStatsStride;
        if (base + kCullStatsStride > im.statsSnapshot.size() || im.statsSnapshot[base + 5] == 0) {
            continue;
        }
        std::uint64_t visible = 0;
        for (std::size_t level = 0; level < 4; ++level) {
            const std::uint32_t count = im.statsSnapshot[base + level];
            stats_.lodCounts[level] += count;
            visible += count;
        }
        const std::uint64_t records = im.statsSnapshot[base + 4];
        stats_.visibleInstances += visible;
        stats_.culledInstances += records > visible ? records - visible : 0;
        // ADR-287: the caster list, from its own slot. Counted separately and never folded into
        // the line above, because the two being one number is the defect this fixed.
        const std::size_t shadowBase =
            (static_cast<std::size_t>(item.state->statsSlot) + kShadowSlotBase) * kCullStatsStride;
        if (shadowBase + kCullStatsStride > im.statsSnapshot.size() || im.statsSnapshot[shadowBase + 5] == 0) {
            continue;
        }
        for (std::size_t level = 0; level < 4; ++level) {
            const std::uint32_t count = im.statsSnapshot[shadowBase + level];
            stats_.shadowLodCounts[level] += count;
            stats_.shadowInstances += count;
        }
    }

    // ---- drop GPU state nobody used for cacheFrames_ frames ----
    for (auto it = im.meshes.begin(); it != im.meshes.end();) {
        it = it->second.lastUsed + cacheFrames_ < im.frame ? im.meshes.erase(it) : std::next(it);
    }
    for (auto it = im.objects.begin(); it != im.objects.end();) {
        it = it->second.lastUsed + cacheFrames_ < im.frame ? im.objects.erase(it) : std::next(it);
    }
    for (auto it = im.wireMeshes.begin(); it != im.wireMeshes.end();) {
        it = it->second.lastUsed + cacheFrames_ < im.frame ? im.wireMeshes.erase(it) : std::next(it);
    }
    stats_.sourceMeshes = static_cast<std::uint32_t>(im.meshes.size());
    stats_.cpuUpdateMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

void ProceduralRenderer::drawDepthOnly(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                                       const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup) {
    drawImpl(pass, scene, materialBindGroup, true, false);
}

void ProceduralRenderer::drawShadow(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                                    const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup) {
    drawImpl(pass, scene, materialBindGroup, true, true);
}

void ProceduralRenderer::draw(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                              const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup) {
    drawImpl(pass, scene, materialBindGroup, false, false);
}

void ProceduralRenderer::setDeferredPipelines(bool on) {
    impl_->deferPipelines = on;
}

void ProceduralRenderer::prepareOnDemandPipelines(const scene::Scene& scene) {
    for (const scene::ProceduralGeometry& object : scene.procedurals) {
        if (object.material.unlit) {
            static_cast<void>(impl_->ensureUnlitPipelines());
        }
        if (object.material.refraction.enabled()) {
            static_cast<void>(impl_->ensureRefractPipelines());
        }
    }
}

bool ProceduralRenderer::refractionReady() {
    return impl_->ensureRefractPipelines();
}

void ProceduralRenderer::setPlainVertexPath(bool on) {
    impl_->plainEnabled = on;
}

void ProceduralRenderer::setUnlitFastPath(bool on) {
    impl_->unlitFastEnabled = on;
}

bool ProceduralRenderer::hasRefractive() const {
    return stats_.refractiveObjects > 0;
}

void ProceduralRenderer::drawRefractive(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                                        const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup) {
    if (!refractionPhase_ || !impl_->ensureRefractPipelines()) {
        return;
    }
    refractDepthLayDown_ = true; // their depth first (one shade a pixel), then their colour
    drawImpl(pass, scene, materialBindGroup, false, false, true);
    refractDepthLayDown_ = false;
    drawImpl(pass, scene, materialBindGroup, false, false, true);
}

void ProceduralRenderer::drawImpl(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                                  const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup,
                                  bool depthOnly, bool shadowPass, bool refractPass) {
    Impl& im = *impl_;
    if (!im.initialised || im.items.empty()) {
        return;
    }
    // Redundant state is not free and it is not needed: an object's LOD levels share a material
    // and usually a pipeline, and consecutive scatter layers often share a pipeline too. Only what
    // actually changes is set. The trackers start null because nothing may be assumed about the
    // pass before this renderer's first draw in it.
    wgpu::RenderPipeline boundPipeline;
    wgpu::BindGroup boundMaterial;
    wgpu::Buffer boundVertices;
    wgpu::Buffer boundIndices;
    // Which of this frame's three submission budgets this pass spends. The depth prepass and the
    // shadow views draw the same instances as the camera does; charging them all to one number
    // would make a shadow change read as a scene change.
    SubmittedGeometry& submitted = shadowPass  ? stats_.submittedShadow
                                   : depthOnly ? stats_.submittedDepth
                                               : stats_.submittedCamera;
    // ADR-1493: the compiled-materials variant's lit pipelines when one is ready for this frame's programs.
    const Impl::MaterialVariant* variant = depthOnly || refractPass ? nullptr : im.activeVariant();
    const bool layDown = refractPass && refractDepthLayDown_;
    const wgpu::RenderPipeline& litCull =
        layDown ? im.pipelineRefractDepthCull
                : (refractPass ? im.pipelineRefractCull : (variant != nullptr ? variant->cull : im.pipelineCull));
    const wgpu::RenderPipeline& litNoCull =
        layDown ? im.pipelineRefractDepth
                : (refractPass ? im.pipelineRefractNoCull : (variant != nullptr ? variant->noCull : im.pipelineNoCull));
    // ADR-1673: the unlit fast path's pair (the variant's when it is ready, else the base module's), lit pass only
    const bool unlitPass = !depthOnly && !shadowPass && !refractPass;
    const bool unlitVariant = variant != nullptr && variant->unlitCull && variant->unlitNoCull;
    bool unlitReady = false;
    if (unlitPass && !unlitVariant) {
        for (const auto& it : im.items) {
            if (it.unlitFast) {
                unlitReady = im.ensureUnlitPipelines();
                break;
            }
        }
    }
    unlitReady = unlitReady || (unlitPass && unlitVariant);
    const wgpu::RenderPipeline& unlitCull = unlitVariant ? variant->unlitCull : im.pipelineUnlitCull;
    const wgpu::RenderPipeline& unlitNoCull = unlitVariant ? variant->unlitNoCull : im.pipelineUnlitNoCull;
    // ADR-2237: the plain-mesh twins of this pass's five (never in the refraction pass, whose pipelines keep the loop).
    // A twin that is not there (a failed build) leaves the draw on the general pipeline, which draws it the same.
    const wgpu::RenderPipeline& depthPlain = im.pipelineDepthPlain;
    const wgpu::RenderPipeline& litCullPlain = variant != nullptr ? variant->cullPlain : im.pipelineCullPlain;
    const wgpu::RenderPipeline& litNoCullPlain = variant != nullptr ? variant->noCullPlain : im.pipelineNoCullPlain;
    const wgpu::RenderPipeline& unlitCullPlain = unlitVariant ? variant->unlitCullPlain : im.pipelineUnlitCullPlain;
    const wgpu::RenderPipeline& unlitNoCullPlain =
        unlitVariant ? variant->unlitNoCullPlain : im.pipelineUnlitNoCullPlain;
    const auto choose = [&](const Impl::DrawItem& it, const wgpu::RenderPipeline& general,
                            const wgpu::RenderPipeline& plain) -> const wgpu::RenderPipeline& {
        return it.plain && !refractPass && plain ? plain : general;
    };
    // ADR-1959: the slab pipeline of this pass (the compiled variant's in the lit pass when one is active).
    const wgpu::RenderPipeline& slabPipeline =
        shadowPass ? im.pipelineSlabShadow
                   : (depthOnly || layDown ? im.pipelineSlabDepth
                                           : (variant != nullptr && variant->slab ? variant->slab : im.pipelineSlab));
    const auto setPipeline = [&](const wgpu::RenderPipeline& p) {
        if (p.Get() != boundPipeline.Get()) {
            pass.SetPipeline(p);
            boundPipeline = p;
            ++stats_.state.pipelineBinds;
        } else {
            ++stats_.state.redundantBindsAvoided;
        }
    };
    const auto setMaterial = [&](const wgpu::BindGroup& g) {
        if (g.Get() != boundMaterial.Get()) {
            pass.SetBindGroup(2, g);
            boundMaterial = g;
            ++stats_.state.bindGroupBinds;
        } else {
            ++stats_.state.redundantBindsAvoided;
        }
    };
    const auto setMesh = [&](const Impl::CachedMesh& mesh) {
        if (mesh.vertices.Get() != boundVertices.Get()) {
            pass.SetVertexBuffer(0, mesh.vertices);
            boundVertices = mesh.vertices;
            ++stats_.state.vertexBufferBinds;
        } else {
            ++stats_.state.redundantBindsAvoided;
        }
        if (mesh.indices.Get() != boundIndices.Get()) {
            pass.SetIndexBuffer(mesh.indices, wgpu::IndexFormat::Uint32);
            boundIndices = mesh.indices;
            ++stats_.state.indexBufferBinds;
        } else {
            ++stats_.state.redundantBindsAvoided;
        }
    };
    for (const auto& item : im.items) {
        if (item.objectIndex >= scene.procedurals.size()) {
            continue;
        }
        const auto& object = scene.procedurals[item.objectIndex];
        if (shadowPass && !object.castsShadow) {
            continue;
        }
        // ADR-1603: in the refraction phase a refractive object is drawn by drawRefractive alone (and still casts).
        if (!shadowPass && refractionPhase_ && object.material.refraction.enabled() != refractPass) {
            continue;
        }
        if (refractPass && !refractDepthLayDown_) {
            ++stats_.refractiveDraws;
        }
        // ADR-1073: `wire/fill` 0 -- the lines alone; the surface draws in no pass.
        if (object.material.wire.hidesSurface()) {
            continue;
        }
        if (item.batched) {
            continue; // ADR-2510: the Draft city batch below draws it
        }
        // Nothing survived this object's cull, and the CPU knew it before the pass was encoded.
        // ADR-287: the shadow passes ask the shadow list's proof, which is a different one. This
        // used to be `item.fullyCulled` in every pass, and that single line is what made a tree the
        // camera cannot see stop casting.
        if (shadowPass ? item.shadowFullyCulled : item.fullyCulled) {
            stats_.skippedIndirectDraws += item.lodCount;
            continue;
        }
        const auto& material = object.material;
        // Point billboards face the camera by construction: never cull them.
        const bool twoSided =
            material.doubleSided || object.source.kind == scene::PrimitiveKind::Point ||
            object.source.kind == scene::PrimitiveKind::Fiber || item.fxTwoSided ||
            item.mixedWinding;
        // Which of the two compacted lists this pass draws: the camera's, or the shadow caster
        // list's own slices of the same `visible` buffer.
        const auto& groups = shadowPass
                                 ? (item.state->usesLive ? item.state->shadowGroupsLive : item.state->shadowGroups)
                                 : (item.state->usesLive ? item.state->groupsLive : item.state->groups);
        const std::uint32_t argsSlot =
            item.state->statsSlot + (shadowPass ? kShadowSlotBase : 0u);
        // One lookup per object: every LOD level of it draws the same material.
        const wgpu::BindGroup materialGroup = materialBindGroup(material);
        if (!item.indirect) {
            // An object with no cull pass has one list and one group: the visible-list binding is
            // the inert placeholder the vertex stage never reads, so the shadow pass draws the same
            // group the camera does. There is no second list here because there is no first one.
            const bool fast = unlitReady && item.unlitFast && im.unlitFastEnabled;
            if (item.slab) {
                setPipeline(slabPipeline);
            } else if (depthOnly) {
                setPipeline(twoSided || shadowPass ? choose(item, im.pipelineDepth, depthPlain)
                                                   : choose(item, im.pipelineDepthCull, im.pipelineDepthCullPlain));
                stats_.plainDraws += item.plain ? 1u : 0u;
            } else {
                setPipeline(fast ? (twoSided ? choose(item, unlitNoCull, unlitNoCullPlain)
                                             : choose(item, unlitCull, unlitCullPlain))
                                 : (twoSided ? choose(item, litNoCull, litNoCullPlain)
                                             : choose(item, litCull, litCullPlain)));
                stats_.plainDraws += item.plain && !refractPass ? 1u : 0u;
            }
            const auto& direct = item.state->usesLive ? item.state->groupsLive : item.state->groups;
            pass.SetBindGroup(1, direct[0], 1, &item.offset);
            ++stats_.state.bindGroupBinds;
            setMaterial(materialGroup);
            setMesh(*item.meshes[0]);
            pass.DrawIndexed(item.meshes[0]->indexCount, item.instanceCount);
            // A direct draw's instance count is the CPU's own number, so this one is exact.
            submitted.record(item.meshes[0]->indexCount, item.instanceCount, false);
            if (!depthOnly) {
                ++stats_.drawCalls;
                stats_.unlitFastDraws += fast ? 1u : 0u;
            }
            continue;
        }
        // One indirect draw per LOD level, instance counts written by the cull pass. A level whose
        // mesh is an impostor quad is never back-face culled -- it faces the camera by
        // construction. A level that is a simplified *mesh* is culled like any other mesh, which
        // is every level of every imported asset since ADR-085.
        for (std::uint32_t level = 0; level < item.lodCount; ++level) {
            const Impl::CachedMesh* mesh = item.meshes[level];
            if (mesh == nullptr || !groups[level]) {
                continue;
            }
            // A level no record can be on this frame is not recorded at all: its indirect draw
            // would read an instance count of zero.
            //
            // This used to be decided from how many consecutive frames the level had been empty in
            // the last completed cull readback -- which lags the drawn frame by one to three, so
            // the rule was wrong at exactly the moment it mattered: the frame an instance arrives
            // on a level it has not been on. The object was then drawn by nothing at all until the
            // readback caught up. `objectLevelRange` replaces the guess with a proof over the same
            // bounds `fullyCulled` above uses, so it can never be wrong about an arrival, and in a
            // scatter whose whole cloud is near the camera it skips more than the guess did.
            if (!item.levels.contains(static_cast<int>(level))) {
                ++stats_.skippedIndirectDraws;
                continue;
            }
            const bool fast = unlitReady && item.unlitFast && im.unlitFastEnabled;
            const bool noCullLevel = twoSided || mesh->impostor;
            if (item.slab && level == 0) {
                setPipeline(slabPipeline);
            } else if (depthOnly) {
                setPipeline(noCullLevel || shadowPass ? choose(item, im.pipelineDepth, depthPlain)
                                                      : choose(item, im.pipelineDepthCull, im.pipelineDepthCullPlain));
                stats_.plainDraws += item.plain ? 1u : 0u;
            } else {
                setPipeline(fast ? (noCullLevel ? choose(item, unlitNoCull, unlitNoCullPlain)
                                                : choose(item, unlitCull, unlitCullPlain))
                                 : (noCullLevel ? choose(item, litNoCull, litNoCullPlain)
                                                : choose(item, litCull, litCullPlain)));
                stats_.plainDraws += item.plain && !refractPass ? 1u : 0u;
            }
            pass.SetBindGroup(1, groups[level], 1, &item.offset);
            ++stats_.state.bindGroupBinds;
            setMaterial(materialGroup);
            setMesh(*mesh);
            const std::uint64_t argsOffset =
                (static_cast<std::uint64_t>(argsSlot) * scene::kMaxLodLevels + level) * kIndirectStride;
            pass.DrawIndexedIndirect(im.indirectArgs, argsOffset);
            ++stats_.indirectDraws; // every pass, because every pass pays for it
            const std::size_t base = static_cast<std::size_t>(argsSlot) * kCullStatsStride;
            const bool haveCounts = base + kCullStatsStride <= im.statsSnapshot.size() &&
                                    im.statsSnapshot[base + 5] != 0;
            if (haveCounts && im.statsSnapshot[base + level] == 0) {
                ++stats_.emptyIndirectDraws;
            }
            // The instance count of this draw is written by the cull pass, on the GPU, after the
            // draw is recorded. The CPU cannot have it without stalling the frame it is measuring,
            // so what is counted is the last completed readback's -- exact in a still scene, one to
            // three frames behind under a moving camera, and flagged as such either way. Before the
            // first readback lands there is no number at all, and none is invented.
            if (haveCounts) {
                submitted.record(mesh->indexCount, im.statsSnapshot[base + level], true);
            } else {
                submitted.recordUnmeasured();
            }
            if (!depthOnly) {
                ++stats_.drawCalls;
                stats_.unlitFastDraws += fast ? 1u : 0u;
            }
        }
    }
    if (!refractPass) {
        drawBatch(pass, scene, materialBindGroup, depthOnly, shadowPass);
    }
}

// ADR-2510: the Draft city's batch, in one pass. The members this pass draws, ordered so that a pipeline, a material
// group and a per-draw block are each set once per run and a member whose records follow the last one's, on the same
// mesh, joins its draw. The shared buffers are bound once; nothing else is bound per member.
void ProceduralRenderer::drawBatch(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                                   const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup,
                                   bool depthOnly, bool shadowPass) {
    Impl& im = *impl_;
    Impl::Batch& b = im.batch;
    if (b.draws.empty() || !b.group || !b.base || !b.base->ready()) {
        return;
    }
    // The lit pipelines of the compiled variant when it is the one the ordinary draws use this frame and its batch
    // pipelines have landed; else the base module's, which shade the same with the programs interpreted.
    const Impl::MaterialVariant* variant = depthOnly ? nullptr : im.activeVariant();
    const Impl::BatchPipelines& lit = variant != nullptr && b.compiled && b.compiled->key == variant->key &&
                                              b.compiled->ready() && b.compiled->p[2] && b.compiled->p[3]
                                          ? *b.compiled
                                          : *b.base;
    const bool unlitReady = !depthOnly && im.unlitFastEnabled && lit.p[2] && lit.p[3];
    using Entry = Impl::BatchEntry;
    std::vector<Entry>& list = im.batchList;
    list.clear();
    for (const Impl::BatchDraw& d : b.draws) {
        if (shadowPass ? !d.shadow : !d.camera) {
            continue;
        }
        const std::uint32_t pipeline =
            depthOnly ? (shadowPass || d.twoSided ? 4u : 5u) : ((d.unlitFast && unlitReady ? 2u : 0u) + (d.twoSided ? 1u : 0u));
        list.push_back(Entry{.pipeline = pipeline,
                             .material = nullptr,
                             .variant = d.procVariant,
                             .range = d.range,
                             .recordBase = d.recordBase,
                             .draw = &d,
                             .group = static_cast<std::uint32_t>(list.size())});
    }
    if (list.empty()) {
        return;
    }
    std::vector<wgpu::BindGroup>& groups = im.batchGroups;
    groups.resize(list.size());
    for (std::size_t k = 0; k < list.size(); ++k) {
        groups[k] = materialBindGroup(scene.procedurals[list[k].draw->object].material);
        list[k].material = groups[k].Get();
    }
    std::sort(list.begin(), list.end(), [](const Entry& x, const Entry& y) {
        return std::tie(x.pipeline, x.material, x.variant, x.range, x.recordBase) <
               std::tie(y.pipeline, y.material, y.variant, y.range, y.recordBase);
    });
    SubmittedGeometry& submitted = shadowPass  ? stats_.submittedShadow
                                   : depthOnly ? stats_.submittedDepth
                                               : stats_.submittedCamera;
    pass.SetVertexBuffer(0, b.vertices);
    pass.SetIndexBuffer(b.indices, wgpu::IndexFormat::Uint32);
    stats_.state.vertexBufferBinds += 1;
    stats_.state.indexBufferBinds += 1;
    std::uint32_t boundPipeline = ~0u;
    const void* boundMaterial = nullptr;
    std::uint32_t boundVariant = ~0u;
    const Impl::BatchRange* runRange = nullptr;
    std::uint32_t runBase = 0;
    std::uint32_t runCount = 0;
    const auto flush = [&] {
        if (runRange == nullptr) {
            return;
        }
        pass.DrawIndexed(runRange->indexCount, runCount, runRange->firstIndex, runRange->baseVertex, runBase);
        submitted.record(runRange->indexCount, runCount, false);
        ++stats_.draftCityBatchDraws;
        if (!depthOnly) {
            ++stats_.drawCalls;
        }
        runRange = nullptr;
    };
    for (std::size_t k = 0; k < list.size(); ++k) {
        const Entry& e = list[k];
        const Impl::BatchDraw& d = *e.draw;
        const bool sameState = e.pipeline == boundPipeline && e.material == boundMaterial && e.variant == boundVariant;
        if (sameState && runRange == d.range && runBase + runCount == d.recordBase) {
            runCount += d.recordCount;
            continue;
        }
        flush();
        if (e.pipeline != boundPipeline) {
            const wgpu::RenderPipeline& p = e.pipeline >= 4u ? b.base->p[e.pipeline] : lit.p[e.pipeline];
            pass.SetPipeline(p);
            boundPipeline = e.pipeline;
            ++stats_.state.pipelineBinds;
        }
        if (e.variant != boundVariant) {
            const std::uint32_t offset = e.variant * kDeformerSlotStride;
            pass.SetBindGroup(1, b.group, 1, &offset);
            boundVariant = e.variant;
            ++stats_.state.bindGroupBinds;
        }
        if (e.material != boundMaterial) {
            pass.SetBindGroup(2, groups[e.group]);
            boundMaterial = e.material;
            ++stats_.state.bindGroupBinds;
        }
        runRange = d.range;
        runBase = d.recordBase;
        runCount = d.recordCount;
    }
    flush();
}

void ProceduralRenderer::drawWire(wgpu::RenderPassEncoder& pass, const scene::Scene& scene,
                                  const std::function<wgpu::BindGroup(const scene::Material&)>& materialBindGroup) {
    Impl& im = *impl_;
    if (!im.initialised || im.items.empty() || !im.pipelineWire) {
        return;
    }
    for (const auto& item : im.items) {
        if (item.wire == nullptr || item.objectIndex >= scene.procedurals.size() || item.fullyCulled) {
            continue;
        }
        const auto& object = scene.procedurals[item.objectIndex];
        pass.SetPipeline(object.material.wire.occlude >= 0.5f ? im.pipelineWire : im.pipelineWireXray);
        const auto& groups = item.state->usesLive ? item.state->groupsLive : item.state->groups;
        if (!groups[0]) {
            continue;
        }
        pass.SetBindGroup(1, groups[0], 1, &item.offset);
        pass.SetBindGroup(2, materialBindGroup(object.material));
        pass.SetVertexBuffer(0, item.wire->vertices);
        pass.SetIndexBuffer(item.wire->indices, wgpu::IndexFormat::Uint32);
        if (item.indirect) {
            pass.DrawIndexedIndirect(im.wireArgs,
                                     static_cast<std::uint64_t>(item.state->statsSlot) * kIndirectStride);
        } else {
            pass.DrawIndexed(item.wire->indexCount, item.instanceCount);
        }
        ++stats_.drawCalls;
        ++stats_.wireDraws;
    }
}

Result<std::vector<scene::InstanceRecord>> ProceduralRenderer::readInstanceRecords(const std::string& name) {
    Impl& im = *impl_;
    const auto it = im.objects.find(name);
    if (it == im.objects.end() || !it->second.instances) {
        return fail("procedural object '{}' has no GPU state", name);
    }
    const Impl::ObjectState& state = it->second;
    const wgpu::Buffer& source = state.usesLive ? state.live : state.instances;
    // ADR-1117: a generator's records are this frame's window, cell (x, z) at z * countX + x.
    const std::uint64_t count = state.generatorFrame == im.frame && state.generatorFrame != 0
                                    ? state.generatorWindow.cells()
                                    : static_cast<std::uint64_t>(state.uploadedCount);
    const std::uint64_t bytes = count * kInstanceStride;
    if (bytes == 0) {
        return std::vector<scene::InstanceRecord>{};
    }
    auto data = gpu::readBuffer(im.context, source, 0, bytes);
    if (!data) {
        return std::unexpected(data.error());
    }
    std::vector<scene::InstanceRecord> records(static_cast<std::size_t>(count));
    std::memcpy(records.data(), data->data(), static_cast<std::size_t>(bytes));
    return records;
}

Result<CullCounts> ProceduralRenderer::readCullCounts(const std::string& name) {
    Impl& im = *impl_;
    const auto it = im.objects.find(name);
    // `groupVisible` rather than `visible`: a material part served by another object's cull owns no
    // visible list, but the fanout writes its stats slot like any other (ADR-108).
    if (it == im.objects.end() || !it->second.groupVisible) {
        return fail("procedural object '{}' has no cull state", name);
    }
    const auto slotAt = [&](std::uint32_t slot) -> Result<std::array<std::uint32_t, kCullStatsStride>> {
        const std::uint64_t offset =
            static_cast<std::uint64_t>(slot) * kCullStatsStride * sizeof(std::uint32_t);
        auto data = gpu::readBuffer(im.context, im.cullStats, offset, kCullStatsStride * sizeof(std::uint32_t));
        if (!data) {
            return std::unexpected(data.error());
        }
        std::array<std::uint32_t, kCullStatsStride> raw{};
        std::memcpy(raw.data(), data->data(), raw.size() * sizeof(std::uint32_t));
        return raw;
    };
    auto raw = slotAt(it->second.statsSlot);
    if (!raw) {
        return std::unexpected(raw.error());
    }
    CullCounts counts;
    counts.records = (*raw)[4];
    for (std::size_t level = 0; level < counts.lod.size(); ++level) {
        counts.lod[level] = (*raw)[level];
        counts.visible += (*raw)[level];
    }
    counts.culled = counts.records > counts.visible ? counts.records - counts.visible : 0;
    // ADR-287's second list, from its own slot. The zeroing sweep in update() clears both prefixes
    // each frame, so an object that is not casting reads zero here rather than reading history.
    auto shadowRaw = slotAt(it->second.statsSlot + kShadowSlotBase);
    if (!shadowRaw) {
        return std::unexpected(shadowRaw.error());
    }
    for (std::size_t level = 0; level < counts.shadowLod.size(); ++level) {
        counts.shadowLod[level] = (*shadowRaw)[level];
        counts.shadowVisible += (*shadowRaw)[level];
    }
    return counts;
}

Result<std::array<std::uint32_t, 5>> ProceduralRenderer::readIndirectArgs(const std::string& name, int level,
                                                                         bool shadowList) {
    Impl& im = *impl_;
    const auto it = im.objects.find(name);
    // A material part has its own args slot -- written by its lead's cull (ADR-108) -- but no
    // visible list of its own, so the draws' list is what says whether it has cull state at all.
    if (it == im.objects.end() || !it->second.groupVisible) {
        return fail("procedural object '{}' has no cull state", name);
    }
    const Impl::ObjectState& state = it->second;
    if (level < 0 || static_cast<std::uint32_t>(level) >= state.groupVisibleLevels) {
        return fail("procedural object '{}' has no LOD level {}", name, level);
    }
    const std::uint64_t argsSlot = static_cast<std::uint64_t>(state.statsSlot) + (shadowList ? kShadowSlotBase : 0u);
    const std::uint64_t offset =
        (argsSlot * scene::kMaxLodLevels + static_cast<std::uint64_t>(level)) * kIndirectStride;
    auto data = gpu::readBuffer(im.context, im.indirectArgs, offset, kIndirectStride);
    if (!data) {
        return std::unexpected(data.error());
    }
    std::array<std::uint32_t, 5> args{};
    std::memcpy(args.data(), data->data(), sizeof(args));
    return args;
}

Result<ProceduralRenderer::InstanceLevels> ProceduralRenderer::readLodLevels(const std::string& name) {
    Impl& im = *impl_;
    const auto it = im.objects.find(name);
    // A material part shares its lead's decision and owns no `lodIndex` of its own (ADR-108), so
    // the caller is told to ask the lead rather than handed the part's unwritten buffer.
    if (it == im.objects.end() || !it->second.lodIndex) {
        return fail("procedural object '{}' has no per-instance LOD state", name);
    }
    const Impl::ObjectState& state = it->second;
    const std::uint32_t count = static_cast<std::uint32_t>(state.uploadedCount);
    InstanceLevels out;
    out.fresh = state.lastCullFrame == im.frame && im.frame != 0;
    if (count == 0) {
        return out;
    }
    auto data = gpu::readBuffer(im.context, state.lodIndex, 0,
                                static_cast<std::uint64_t>(count) * sizeof(std::uint32_t));
    if (!data) {
        return std::unexpected(data.error());
    }
    std::vector<std::uint32_t> raw(count);
    std::memcpy(raw.data(), data->data(), data->size());
    out.level.reserve(count);
    for (const std::uint32_t v : raw) {
        out.level.push_back(v == 0xFFFFFFFFu ? -1 : static_cast<int>(v));
    }
    return out;
}

Result<std::vector<std::uint32_t>> ProceduralRenderer::readVisibleIndices(const std::string& name, int level,
                                                                         bool shadowList) {
    Impl& im = *impl_;
    const auto it = im.objects.find(name);
    // The list the object's draws read: its own, or its lead's when it is a material part.
    if (it == im.objects.end() || !it->second.groupVisible) {
        return fail("procedural object '{}' has no cull state", name);
    }
    const Impl::ObjectState& state = it->second;
    if (level < 0 || static_cast<std::uint32_t>(level) >= state.groupVisibleLevels) {
        return fail("procedural object '{}' has no LOD level {}", name, level);
    }
    auto counts = readCullCounts(name);
    if (!counts) {
        return std::unexpected(counts.error());
    }
    const std::uint32_t count = shadowList ? counts->shadowLod[static_cast<std::size_t>(level)]
                                          : counts->lod[static_cast<std::size_t>(level)];
    if (count == 0) {
        return std::vector<std::uint32_t>{};
    }
    // ADR-287: the shadow caster list's slices sit above the camera's in the same buffer, at
    // `groupVisibleLevels + level` -- the layout shaders/cull.wgsl's doubled level axis writes.
    const std::uint64_t listLevel =
        static_cast<std::uint64_t>(level) + (shadowList ? state.groupVisibleLevels : 0u);
    const std::uint64_t offset = listLevel * state.groupVisibleStride * sizeof(std::uint32_t);
    auto data = gpu::readBuffer(im.context, state.groupVisible, offset,
                                static_cast<std::uint64_t>(count) * sizeof(std::uint32_t));
    if (!data) {
        return std::unexpected(data.error());
    }
    std::vector<std::uint32_t> indices(count);
    std::memcpy(indices.data(), data->data(), data->size());
    return indices;
}

} // namespace avgen::rendering
