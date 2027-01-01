#include "labs/lab.hpp"

#include <array>
#include <string>

namespace avgen::labs {
namespace {

// Every `decides` entry below was read out of the code, not inferred from a directory name. Where
// the spec's expected answer and the engine's actual one disagree, the engine wins and the
// disagreement is written down here rather than smoothed over -- that is §37 applied to the
// ownership map itself, and three of the fourteen entries below are corrections:
//
//   * There is no occlusion culling anywhere in the engine, so the Visibility Lab cannot own an
//     occlusion decision and `OCCLUSION_CULLED` is not in the reason vocabulary.
//   * There is no TAA. `shaders/post.wgsl` antialiases with FXAA and says so. The Temporal Lab's
//     subjects are the four things that genuinely carry state across frames: GTAO's history, the
//     LOD ladder's hysteresis and spread, the async cull readback, and the exposure meter.
//   * Entity LOD is not live. `rendering::RepresentationSelector` exists, is tested, and is called
//     by nothing in `scene_renderer.cpp`; the ladder that runs is the scatter one in `cull.wgsl`
//     and the terrain one in `world::chunkLod`. The LOD Lab confirmed this and did not wire it up:
//     a ladder nobody asked for is a change to every frame, not a gap to fill.
//   * The Camera Lab's decision site is `heroSightline` rather than `clearPath`. ADR-080 keeps the
//     camera *out of* the scenery and that half was already built; what the lab was staffed to
//     answer -- can the camera see the hero it is framing -- is the half that was missing, and it is
//     where the interesting decision now is.
//   * The LOD Lab's `decides` is `cs_cull_classify` and not `composition.cpp`'s thresholds,
//     because the thresholds are data the shader reads and the rung is the shader's decision. The
//     quantity it compares them against turned out to be the thing worth owning.
//   * The Character Intelligence Lab's `decides` was `behaviors.cpp:Explore` for as long as
//     **nobody decided** (ADR-269): the only autonomous mind in this engine was hardcoded inside
//     one 700-line behaviour class, which is why every autonomous character in Glowmere is an
//     explorer, and naming a decision layer that did not exist would have been the registry sending
//     somebody nowhere. That entry carried its own expiry -- "it will be renamed when P3 extracts
//     the goal model out of it, at which point this test fails, which is the point." P3 landed
//     (ADR-333) and this is that rename. `decision.cpp:Selector` is where the choice is made now:
//     `Explore` still *has* a goal model, but it calls `entity::goalWeight` for it and the class
//     that decides between courses of action is here.
constexpr std::array<LabDescriptor, 17> kLabs{{
    {LabId::Animation, "animation", "Animation Lab", LabStatus::InProgress,
     "Is this pose the one the clip asked for at this time?",
     "clip sampling, blending and the joint palette a frame is skinned with",
     "where the character stands while it plays -- that is the Character Lab",
     "src/scene/animation.cpp:updateRigs", "docs/character-animation-lab.md",
     "tests/fixtures/lab/character-animation-lab.json", ""},

    {LabId::Character, "character", "Character Intelligence Lab", LabStatus::InProgress,
     "Why is this character here, facing this way, and why did it decide to be?",
     "what a body knows, what it chooses, where it walks, and where its sockets are: perception, "
     "the decision layer above the action queue, navigation and stuck-detection, and the joint a "
     "socket resolves to",
     "what the joints do once the entity is placed -- that is the Animation Lab; and whether the "
     "body reached a draw call -- that is the Visibility Lab",
     "src/entity/decision.cpp:Selector", "docs/character-intelligence-lab.md",
     "tests/fixtures/labs/character/character-intelligence-lab.scene.json",
     "tests/fixtures/labs/character/cases.json"},

    {LabId::Visibility, "visibility", "Visibility Lab", LabStatus::InProgress,
     "Why was this object not submitted?",
     "whether an object reaches a draw call at all: the entity cull, the GPU instance cull, the "
     "terrain chunk cull and the separate shadow-caster cull",
     "which representation a submitted object is drawn with -- that is the LOD Lab",
     "src/scene/composition.cpp:cullEntityNodes", "docs/engineering-labs.md",
     "tests/fixtures/qa/renderer-qa.scene.json", ""},

    {LabId::Lod, "lod", "LOD / Geometry Lab", LabStatus::Built,
     "Which representation was chosen, does it look like the object, and does it reach the frame?",
     "the scatter ladder's level selection, the size measure it selects on, which rungs are drawn "
     "at all, and the vertex path each rung's mesh takes",
     "whether the object was culled at all -- that is the Visibility Lab",
     "shaders/cull.wgsl:cs_cull_classify", "docs/lod-lab/README.md",
     "tests/fixtures/labs/lod-geometry-lab.scene.json", "tests/fixtures/labs/lod/cases.json"},

    {LabId::Camera, "camera", "Camera / Framing Lab", LabStatus::Built,
     "Is the camera where the shot says, and can it see what it is framing?",
     "camera evaluation, the frustum the cull is given, terrain clearance, line of sight to the "
     "subject, and which camera the viewport is showing",
     "which objects survive that frustum -- that is the Visibility Lab",
     "src/world/camera_clearance.cpp:heroSightline", "docs/camera-lab.md",
     "tests/fixtures/camera/behaviors.json", "tests/fixtures/labs/camera/cases.json"},

    {LabId::Shadow, "shadow", "Shadow Lab", LabStatus::Built,
     "Why is this surface lit when it should be shadowed, or shadowed when it should be lit?",
     "cascade fitting and splits, the caster list, the atlas, the half-resolution mask and the "
     "contact march",
     "the light's own position and intensity -- that is the Lighting Lab; which LOD rung an "
     "instance draws at -- that is the LOD Lab; and how the camera frustum handed to the fit is "
     "built -- that is the Camera Lab",
     "src/rendering/shadow_math.cpp:casterState", "docs/shadow-lab/README.md",
     "tests/fixtures/labs/shadow-lab.scene.json", "tests/fixtures/labs/shadow/cases.json"},

    {LabId::Lighting, "lighting", "Lighting Lab", LabStatus::Built,
     "Which lights reached this pixel, and with how much?",
     "light packing, the reach a light is given, the froxel assignment and the froxel a fragment "
     "reads, the area-light LTC path and the IBL",
     "whether a light is occluded -- that is the Shadow Lab; what the post chain does with the "
     "radiance afterwards -- that is the HDR Lab",
     "src/rendering/light_data.cpp:assignClusters", "docs/lighting-lab/README.md",
     "tests/fixtures/labs/lighting-lab.scene.json", "tests/fixtures/labs/lighting/cases.json"},

    {LabId::Hdr, "hdr", "HDR / Exposure / Bloom Lab", LabStatus::Built,
     "Why is this frame this bright, and where did the glow come from?",
     "metering, the exposure state, the bright pass, the bloom and halation pyramids, the wide "
     "tier, the composite and the tonemap operator -- and which of those a given pixel came from",
     "the radiance that entered the pipe -- that is the Lighting Lab",
     "src/rendering/post_processor.cpp:PostProcessor::run", "docs/hdr-lab/README.md",
     "tests/fixtures/labs/hdr-lab.scene.json", "tests/fixtures/labs/hdr/cases.json"},

    {LabId::Volumetric, "volumetric", "Volumetric Lighting Lab", LabStatus::Built,
     "What is the air doing between the camera and the subject, and which light reaches it?",
     "volumetric lighting's froxel grid (ADR-2210: inject, integrate, the apply in the composite, the lights "
     "and shadow views it reads), the volumetric march, its resolution and step scaling, the depth-aware "
     "composite, and the atmospheric effects; environments tests/fixtures/labs/volumetric/eNN-*.json",
     "the bloom that the in-scatter later feeds -- that is the HDR Lab",
     "src/rendering/volume_renderer.cpp:VolumeRenderer::update", "docs/volumetric-lab/README.md",
     "tests/fixtures/labs/volumetric-atmosphere-lab.scene.json", "tests/fixtures/labs/volumetric/cases.json"},

    {LabId::Particle, "particle", "Particle / VFX Lab", LabStatus::Built,
     "How many particles are alive, where, and what are they writing?",
     "emission, simulation, compaction and the indirect draw -- and what particles write into the "
     "velocity target",
     "the world-effect fields that push them -- those are authored scene data",
     "src/rendering/particle_renderer.cpp:ParticleRenderer::update", "docs/particle-lab/README.md",
     "tests/fixtures/labs/particle-vfx-lab.scene.json", "tests/fixtures/labs/particle/cases.json"},

    {LabId::Temporal, "temporal", "Temporal Stability Lab", LabStatus::Planned,
     "Why does this pixel change when nothing moved?",
     "every piece of state that crosses a frame boundary: GTAO's history, LOD hysteresis and "
     "spread, the one-to-three-frame cull readback lag, and the exposure meter",
     "how loudly the instability reads to a person -- that is the Rendering Lab's measurement",
     "src/rendering/ao_renderer.cpp", "docs/engineering-labs.md",
     "tests/fixtures/quality/aliasing-dolly.json", ""},

    {LabId::Aov, "aov", "AOV / Render Diagnostics Lab", LabStatus::Planned,
     "Does the auxiliary view agree with the beauty frame it was taken from?",
     "the five scene targets, the linear depth pass, the `--aov` export and the `--debug-target` "
     "views",
     "what the numbers in those files mean about quality -- that is the Rendering Lab",
     "src/app/render_job.cpp", "docs/engineering-labs.md",
     "tests/fixtures/quality/aliasing.json", ""},

    {LabId::Rendering, "rendering", "Rendering Lab", LabStatus::Built,
     "Is this frame better or worse than that one, and by how much?",
     "measuring a finished frame or sequence: the quality vector, the distortion ladder, the "
     "artifact detectors and the report",
     "why the renderer produced the frame -- every other lab owns a piece of that",
     "tools/quality-lab/report/vector.cpp", "docs/quality-lab/README.md",
     "tests/fixtures/quality/aliasing.json", "tests/fixtures/labs/rendering/cases.json"},

    // ADR-2230: e01 "crowd in light" (115, Agent 4) -- a crowd, light in a medium, moving lights and one audio signal
    // reaching both, built from what is on main; the cases that need volumetric lighting or the Draft view are blocked.
    {LabId::Integration, "integration", "Integration / Stress Lab", LabStatus::InProgress,
     "Does the whole thing still hold up at production scale, and with every new system running at once?",
     "the scenes where every subsystem runs at once, the interactions isolated labs miss (light around a crowd, one "
     "signal driving two systems, their combined budget), and the counters they are certified against",
     "any single subsystem's behaviour -- isolate it in that subsystem's lab first",
     "tests/rendering/test_phase_g_certification.cpp", "docs/integration-lab/README.md",
     "tests/fixtures/labs/integration/e01-crowd-in-light.json", "tests/fixtures/labs/integration/cases.json"},

    {LabId::Interaction, "interaction", "Interaction Latency Lab", LabStatus::Built,
     "How long after a person acts does the application answer?",
     "the seven stamps between an input event and the frame that shows its evaluated result, which "
     "interactions require a synchronous whole-scene evaluation, and the distributions -- not the "
     "minima -- of the three latencies a product is judged by",
     "how long the GPU took to draw the frame once it was asked for -- that is the Rendering Lab; "
     "and why a frame costs what it costs, which is `core::PhaseProfiler` and a different question",
     "src/core/interaction_latency.cpp:summarise",
     "docs/investigations/interaction-latency-lab.md",
     "tests/fixtures/landscape/glowmere-valley-2-multicam.json", "tests/fixtures/labs/interaction/cases.json"},

    {LabId::Crowd, "crowd", "Crowd Navigation Lab", LabStatus::Built,
     "Where did the crowd walk, why there, and did anyone walk through anyone?",
     "the navigation surface a crowd plans on, its corridors, the schedule's destinations and slots, "
     "the reciprocal avoidance, arrival and waiting, and whether a seek lands the crowd where a play does",
     "how a walking body is posed -- that is the Animation Lab; what the surface is made of -- that is "
     "the world's terrain and the authored walls",
     "src/crowd/crowd_world.cpp:CrowdWorld::stepOnce", "docs/crowd-lab/README.md",
     "tests/fixtures/labs/crowd/e03-bottleneck.json", "tests/fixtures/labs/crowd/cases.json"},

    {LabId::RayTracing, "raytracing", "Ray Tracing Lab", LabStatus::Built,
     "Does the path tracer draw the scene the raster draws, and does a hybrid frame meet the raster without a seam?",
     "what the tracer sees of a scene (the snapshot: geometry, materials, programs, lights, the environment), its "
     "estimators (MIS, emitter selection, convergence), and the traced frame a hybrid job hands the raster",
     "what the raster draws around a traced frame (clouds, particles, the medium, post) -- the Volumetric, Particle "
     "and HDR Labs own those; and how a light is packed for the raster -- that is the Lighting Lab",
     "src/pathtrace/snapshot.cpp:buildSnapshot", "docs/raytracing-lab/README.md",
     "tests/fixtures/labs/raytracing/01-roughness/project.json", "tests/fixtures/labs/raytracing/cases.json"},
}};

} // namespace

std::span<const LabDescriptor> labs() { return kLabs; }

const LabDescriptor& lab(LabId id) { return kLabs[static_cast<std::size_t>(id)]; }

std::optional<LabId> findLab(std::string_view key) {
    for (const LabDescriptor& d : kLabs) {
        if (d.key == key) {
            return d.id;
        }
    }
    return std::nullopt;
}

std::string_view labKeys() {
    // Built once from the table rather than typed a second time: a list of names that is maintained
    // beside the names is a list that eventually disagrees with them, and the disagreement shows up
    // as an error message offering a lab that does not exist.
    static const std::string text = [] {
        std::string out;
        for (const LabDescriptor& d : kLabs) {
            if (!out.empty()) {
                out += ", ";
            }
            out += d.key;
        }
        return out;
    }();
    return text;
}

std::string_view statusName(LabStatus status) {
    switch (status) {
    case LabStatus::Built: return "built";
    case LabStatus::InProgress: return "in progress";
    case LabStatus::Planned: return "planned";
    }
    return "planned";
}

} // namespace avgen::labs
