#include "rendering/scene_renderer.hpp"

#include "audio/waveform_window.hpp"
#include "core/image_mips.hpp"
#include "core/mip_prep.hpp"
#include "rendering/cloud_renderer.hpp"
#include "rendering/face_culling.hpp"
#include "rendering/lit_features.hpp"
#include "gpu/frame_input_hash.hpp"
#include "gpu/work_slicer.hpp"

#include "gpu/pipeline_compile.hpp"
#include "gpu/resource_stats.hpp"
#include "rendering/height_pack.hpp"
#include "rendering/optics_pack.hpp"
#include "rendering/toon_pack.hpp"
#include "core/phase2_probe.hpp" // TEMPORARY: ui-responsiveness phase 2

#include "rendering/environment.hpp"
#include "rendering/scene_targets.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "scene/mesh_metrics.hpp"

#include <glm/gtc/matrix_inverse.hpp>

#include "gpu/texture.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

namespace avgen::rendering {

const char* auxDebugViewName(AuxDebugView view) {
    switch (view) {
    case AuxDebugView::None: return "none";
    case AuxDebugView::Normal: return "normal";
    case AuxDebugView::Roughness: return "roughness";
    case AuxDebugView::Velocity: return "velocity";
    case AuxDebugView::Emission: return "emission";
    case AuxDebugView::Ids: return "ids";
    case AuxDebugView::Occlusion: return "occlusion";
    case AuxDebugView::Depth: return "depth";
    case AuxDebugView::LinearDepth: return "linear depth";
    case AuxDebugView::DepthEdges: return "depth edges";
    case AuxDebugView::ObjectDepth: return "object depth";
    case AuxDebugView::Overdraw: return "overdraw";
    case AuxDebugView::FragmentDensity: return "fragment density";
    case AuxDebugView::TemporalHistory: return "temporal history";
    }
    return "none";
}

namespace {

// ADR-2177: the texture whose wrap and filter make a material's one sampler (binding 0, which every slot samples
// through). The base colour texture's, as always; a material without one takes its emissive texture's, so an emitter
// whose light lives only in its emissive map is sampled the way that map asks (glTF gives every texture its own
// sampler, and an emissive-only material has exactly one). Without either, the default (repeat, trilinear).
const scene::TextureRef& materialSamplerRef(const scene::Material& m) {
    return !m.baseColorTexture.valid() && m.emissiveTexture.valid() ? m.emissiveTexture : m.baseColorTexture;
}

// Hash of the material inputs that select a bind group (textures + sampler settings).
std::uint64_t materialKey(const scene::Material& m) {
    std::uint64_t h = 1469598103934665603ull;
    auto mix = [&](std::uint64_t v) {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    };
    for (const auto* ref : {&m.baseColorTexture, &m.metallicRoughnessTexture, &m.normalTexture, &m.emissiveTexture,
                            &m.occlusionTexture, &m.heightTexture}) {
        mix(ref->texture);
    }
    const scene::TextureRef& sampler = materialSamplerRef(m); // ADR-2177
    mix(static_cast<std::uint64_t>(sampler.wrapU) | (static_cast<std::uint64_t>(sampler.wrapV) << 4) |
        (sampler.linearFilter ? 1ull << 8 : 0ull));
    return h;
}

// The material's numbers, checked before they are packed into an object slot (forensics 9.3).
//
// A non-finite material is not a small error. A NaN in `baseColor` or `emissive` becomes a NaN
// pixel, and a NaN pixel spreads: bloom's downsample averages it across a whole tile, the tone map
// carries it to the frame, and what arrives is a white or black region with no object anywhere near
// it that could be blamed. The clamps the material already has cannot help, for the reason the
// bounds folds could not -- `std::clamp` is comparisons, and a NaN loses every one of them.
//
// So a bad material is *replaced*, loudly, rather than dropped or passed on: magenta at full
// roughness is unmistakably wrong on screen and stays where the object is, which is a thing somebody
// can chase. Dropping the draw would make the object vanish, which is the report that is hardest to
// act on -- this investigation has already spent time on one of those.
struct MaterialCheck {
    bool ok = true;
    const char* field = "";
    float value = 0.0f; // the offending number, so the report says what arrived and not only where
};

MaterialCheck checkMaterial(const scene::Material& m) {
    const auto bad3 = [](const glm::vec3& v, const char* name) -> std::optional<MaterialCheck> {
        for (int i = 0; i < 3; ++i) {
            if (!std::isfinite(v[i])) {
                return MaterialCheck{.ok = false, .field = name, .value = v[i]};
            }
        }
        return std::nullopt;
    };
    const auto bad1 = [](float v, const char* name) -> std::optional<MaterialCheck> {
        return std::isfinite(v)
                   ? std::nullopt
                   : std::optional<MaterialCheck>{MaterialCheck{.ok = false, .field = name, .value = v}};
    };
    if (auto c = bad3(m.baseColor, "baseColor")) return *c;
    if (auto c = bad1(m.opacity, "opacity")) return *c;
    if (auto c = bad3(m.emissiveColor, "emissiveColor")) return *c;
    if (auto c = bad1(m.emissiveIntensity, "emissiveIntensity")) return *c;
    if (auto c = bad1(m.roughness, "roughness")) return *c;
    if (auto c = bad1(m.metallic, "metallic")) return *c;
    if (auto c = bad1(m.normalScale, "normalScale")) return *c;
    if (auto c = bad1(m.occlusionStrength, "occlusionStrength")) return *c;
    if (auto c = bad1(m.alphaCutoff, "alphaCutoff")) return *c;
    return {};
}

bool finiteMatrix(const glm::mat4& matrix) {
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            if (!std::isfinite(matrix[column][row])) {
                return false;
            }
        }
    }
    return true;
}

bool nearlyEqual(const glm::vec3& a, const glm::vec3& b) {
    return glm::all(glm::lessThanEqual(glm::abs(a - b), glm::vec3(1e-5f)));
}

bool nearlyEqual(const glm::mat4& a, const glm::mat4& b) {
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            if (std::abs(a[column][row] - b[column][row]) > 1e-5f) {
                return false;
            }
        }
    }
    return true;
}

void hashBytes(std::uint64_t& hash, const void* data, std::size_t size) {
    constexpr std::uint64_t kPrime = 1099511628211ull;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= kPrime;
    }
}

void hashDiagnosticFrame(RendererDiagnosticFrame& frame) {
    frame.stateHash = 1469598103934665603ull;
    hashBytes(frame.stateHash, &frame.cameraPosition, sizeof(frame.cameraPosition));
    hashBytes(frame.stateHash, &frame.view, sizeof(frame.view));
    hashBytes(frame.stateHash, &frame.projection, sizeof(frame.projection));
    for (const RenderObjectDiagnostic& object : frame.objects) {
        hashBytes(frame.stateHash, &object.entityIndex, sizeof(object.entityIndex));
        hashBytes(frame.stateHash, &object.objectSlot, sizeof(object.objectSlot));
        hashBytes(frame.stateHash, &object.mesh, sizeof(object.mesh));
        hashBytes(frame.stateHash, &object.materialHash, sizeof(object.materialHash));
        hashBytes(frame.stateHash, &object.worldPosition, sizeof(object.worldPosition));
        hashBytes(frame.stateHash, &object.worldMatrix, sizeof(object.worldMatrix));
        hashBytes(frame.stateHash, &object.worldBoundsMin, sizeof(object.worldBoundsMin));
        hashBytes(frame.stateHash, &object.worldBoundsMax, sizeof(object.worldBoundsMax));
        hashBytes(frame.stateHash, object.frustumMargins.data(), sizeof(object.frustumMargins));
        hashBytes(frame.stateHash, &object.rigIndex, sizeof(object.rigIndex));
        hashBytes(frame.stateHash, &object.jointCount, sizeof(object.jointCount));
        hashBytes(frame.stateHash, &object.paletteVersion, sizeof(object.paletteVersion));
        hashBytes(frame.stateHash, &object.paletteTime, sizeof(object.paletteTime));
        hashBytes(frame.stateHash, &object.visible, sizeof(object.visible));
        hashBytes(frame.stateHash, &object.cameraCulled, sizeof(object.cameraCulled));
        hashBytes(frame.stateHash, &object.submitted, sizeof(object.submitted));
        hashBytes(frame.stateHash, &object.finite, sizeof(object.finite));
    }
}

} // namespace

// ---- diagnostics --------------------------------------------------------------------------------

const RenderObjectDiagnostic* SceneRenderer::diagnosticObject(std::string_view name) const {
    for (const RenderObjectDiagnostic& object : diagnosticFrame_.objects) {
        if (object.name == name) {
            return &object;
        }
    }
    return nullptr;
}

SceneRenderer::SceneRenderer(gpu::Context& context, gpu::ShaderLibrary& shaders)
    : context_(context), shaders_(shaders), timeline_(std::make_unique<gpu::FrameTimeline>(context)),
      slicer_(std::make_unique<gpu::WorkSlicer>(context)),
      samplers_(std::make_unique<gpu::SamplerCache>(context)),
      environment_(std::make_unique<EnvironmentProcessor>(context, shaders)),
      shaderStack_(std::make_unique<ShaderStack>(context, shaders)),
      fields_(std::make_unique<FieldUniforms>(context)),
      materialPrograms_(std::make_unique<MaterialPrograms>(context)),
      splines_(std::make_unique<SplineBuffers>(context)),
      particles_(std::make_unique<ParticleRenderer>(context, shaders)),
      procedurals_(std::make_unique<ProceduralRenderer>(context, shaders)),
      sdfs_(std::make_unique<SdfRenderer>(context, shaders)),
      volumes_(std::make_unique<VolumeRenderer>(context, shaders)),
      volumetricLight_(std::make_unique<VolumetricLightRenderer>(context, shaders)),
      debug_(std::make_unique<DebugDraw>(context, shaders)),
      simulation_(std::make_unique<Simulation>(context, shaders)),
      shadows_(std::make_unique<ShadowRenderer>(context)),
      skinning_(std::make_unique<SkinningRenderer>(context, shaders)),
      ao_(std::make_unique<AoRenderer>(context, shaders)),
      shadowMask_(std::make_unique<ShadowMaskRenderer>(context, shaders)),
      closeCasters_(std::make_unique<ShadowMaskRenderer>(context, shaders, ShadowMaskRenderer::Use::Over)),
      water_(std::make_unique<WaterRenderer>()),
      ecosystem_(std::make_unique<EcosystemRenderer>()),
      astral_(std::make_unique<AstralRenderer>()),
      clouds_(std::make_unique<CloudRenderer>()),
      contactAnswers_(std::make_unique<ContactAnswersRenderer>()),
      contactMarks_(std::make_unique<ContactMarksRenderer>()),
      contactMap_(std::make_unique<ContactMap>()),
      meshWire_(std::make_unique<MeshWireRenderer>()),
      ribbons_(std::make_unique<RibbonRenderer>()),
      shells_(std::make_unique<ShellRenderer>()),
      postProcessor_(std::make_unique<PostProcessor>(context, shaders)),
      temporal_(std::make_unique<TemporalEffects>(context, shaders)),
      distortion_(std::make_unique<DistortionRenderer>(context, shaders)),
      pool_(std::make_unique<gpu::TransientPool>(context)) {
    timeline_->setSlicer(slicer_.get()); // ADR-3274
}

SceneRenderer::~SceneRenderer() = default;

// ---- construction -------------------------------------------------------------------------------

Result<void> SceneRenderer::init() {
    // ADR-1562: the heavy pipelines below are started rather than created, compile on Dawn's workers in parallel
    // with the rest of init, and are waited for at the end (the batch's destructor also waits on an early return).
    gpu::PipelineBatch pipelineBatch(context_.device());
    for (int part = 0; part < kInitParts; ++part) {
        if (auto r = initPartImpl(part); !r) {
            return r;
        }
    }
    // ADR-1562: every pipeline started above (the heavy ones) has been compiling in parallel with the rest; wait.
    if (auto r = pipelineBatch.finish(); !r) {
        return r;
    }
    return initTail();
}

// The capture-freeze fix: the same initialisation a part at a time, each part's pipelines started and finished within
// it, so a render job stepped by the frame loop spends no step on the whole of it.
Result<void> SceneRenderer::initPart(int part) {
    if (part < 0 || part >= kInitParts) {
        return fail("renderer: no init part {}", part);
    }
    {
        gpu::PipelineBatch pipelineBatch(context_.device());
        if (auto r = initPartImpl(part); !r) {
            return r;
        }
        if (auto r = pipelineBatch.finish(); !r) {
            return r;
        }
    }
    return part + 1 == kInitParts ? initTail() : Result<void>{};
}

RendererPrime::RendererPrime(gpu::Context& context, gpu::ShaderLibrary& shaders)
    : context_(context), shaders_(shaders), prime_(std::make_shared<gpu::PipelinePrime>()) {}

RendererPrime::~RendererPrime() = default;

Result<RendererPrime::State> RendererPrime::step() {
    if (part_ < SceneRenderer::kInitParts) {
        if (!renderer_) {
            renderer_ = std::make_unique<SceneRenderer>(context_, shaders_);
        }
        const gpu::PipelinePrimeScope scope(prime_);
        if (auto r = renderer_->primePart(part_); !r) {
            return std::unexpected(r.error());
        }
        if (++part_ == SceneRenderer::kInitParts) {
            renderer_.reset();
            waitingSince_ = std::chrono::steady_clock::now();
        }
        return State::More;
    }
    const bool compiling = gpu::primeCompiling(context_.device(), *prime_);
    if (!prime_->failures.empty()) {
        std::string all;
        for (const std::string& f : prime_->failures) {
            all += (all.empty() ? "" : "; ") + f;
        }
        return fail("a shader did not compile: {}", all);
    }
    if (compiling && std::chrono::steady_clock::now() - waitingSince_ < std::chrono::minutes(10)) {
        return State::Waiting;
    }
    return State::Done; // after 10 minutes the renderer's own setup waits for what is left
}

Result<void> SceneRenderer::initPartImpl(int part) {
    if (part == 0) {
        initErrors_ = gpu::ErrorWindow(context_.errors()); // ADR-3274: this renderer's errors, not the process's
    }
    switch (part) {
    case 0:
        return initPart0(); // layouts, default textures, lights, shadows, AO
    case 1:
        return initPart1(); // the scene pipelines, environment, particles, procedurals
    case 2:
        return initPart2(); // SDFs, skinning, the entity variants, water, ribbons, wire
    default:
        return initPart3(); // the environments, shells, debug, volumes, simulation, post, temporal, distortion
    }
}

Result<void> SceneRenderer::initPart0() {
    [[maybe_unused]] const auto& device = context_.device();

    // ---- bind group layouts ----
    {
        // Group 0 of every scene pass. 0 = FrameUniforms and 15 = the simulated-grid table declared
        // by shaders/fields.wgsl (ADR-032; read-only storage, inert when the scene has no grids).
        // 1..10 are the lighting bindings shaders/shadows.wgsl and shaders/lighting.wgsl declare
        // (ADR-033/034), and 11 is the shadow mask shaders/shadows.wgsl reads (ADR-087); a pass
        // whose shader does not mention them simply never reads them. ADR-918 adds 16 and 17, the
        // fog's sky map and its sampler.
        std::array<wgpu::BindGroupLayoutEntry, 24> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.minBindingSize = sizeof(FrameUniforms);
        entries[1].binding = 1; // the packed scene lights
        entries[1].visibility = wgpu::ShaderStage::Fragment;
        entries[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[2].binding = 2; // the froxel light lists
        entries[2].visibility = wgpu::ShaderStage::Fragment;
        entries[2].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[3].binding = 3; // ShadowUniforms
        entries[3].visibility = wgpu::ShaderStage::Fragment;
        entries[3].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[3].buffer.minBindingSize = sizeof(ShadowUniforms);
        entries[4].binding = 4; // the shadow atlas
        entries[4].visibility = wgpu::ShaderStage::Fragment;
        entries[4].texture.sampleType = wgpu::TextureSampleType::Depth;
        entries[4].texture.viewDimension = wgpu::TextureViewDimension::e2DArray;
        entries[5].binding = 5;
        entries[5].visibility = wgpu::ShaderStage::Fragment;
        entries[5].sampler.type = wgpu::SamplerBindingType::Comparison;
        entries[6].binding = 6; // ambient occlusion
        entries[6].visibility = wgpu::ShaderStage::Fragment;
        entries[6].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
        entries[6].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[7] = entries[6];
        entries[7].binding = 7; // linear scene depth (contact shadows)
        entries[8].binding = 8; // the LTC matrix table
        entries[8].visibility = wgpu::ShaderStage::Fragment;
        entries[8].texture.sampleType = wgpu::TextureSampleType::Float;
        entries[8].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[9] = entries[8];
        entries[9].binding = 9; // the LTC magnitude / Fresnel table
        entries[10].binding = 10;
        entries[10].visibility = wgpu::ShaderStage::Fragment;
        entries[10].sampler.type = wgpu::SamplerBindingType::Filtering;
        entries[11] = entries[6];
        entries[11].binding = 11; // ADR-087: the half-resolution directional shadow mask
        entries[12].binding = 15;
        entries[12].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[12].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[13] = entries[6];
        entries[13].binding = 12; // ADR-715: the terrain's baked height, read by the height layer's readers
        entries[14].binding = 16; // ADR-918: the sky's radiance by direction, for the surface fog
        entries[14].visibility = wgpu::ShaderStage::Fragment;
        entries[14].texture.sampleType = wgpu::TextureSampleType::Float;
        entries[14].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[15].binding = 17;
        entries[15].visibility = wgpu::ShaderStage::Fragment;
        entries[15].sampler.type = wgpu::SamplerBindingType::Filtering;
        entries[16] = entries[14];
        entries[16].binding = 18; // ADR-1603: the refraction copy (a placeholder outside the refraction phase)
        entries[17] = entries[15];
        entries[17].binding = 19; // ADR-1603: its sampler, linear and clamped
        entries[18].binding = 13; // ADR-3235: the contact map; the plants' vertex stages read it and nothing else does
        entries[18].visibility = wgpu::ShaderStage::Vertex;
        entries[18].texture.sampleType = wgpu::TextureSampleType::Float;
        entries[18].texture.viewDimension = wgpu::TextureViewDimension::e2DArray;
        entries[19].binding = 14;
        entries[19].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[19].sampler.type = wgpu::SamplerBindingType::Filtering;
        entries[20] = entries[18];
        entries[20].binding = 20; // ADR-3238: the glow map; every lit surface reads it
        entries[20].visibility = wgpu::ShaderStage::Fragment;
        entries[21].binding = 21; // ADR-3238: the rings on the water
        entries[21].visibility = wgpu::ShaderStage::Fragment;
        entries[21].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[21].buffer.minBindingSize = ContactAnswersRenderer::kRipplesBytes;
        entries[22] = entries[20];
        entries[22].binding = 22; // ADR-3247: the mark maps, what is pressed in and what is stained
        entries[23] = entries[20];
        entries[23].binding = 23;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "frame-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        frameLayout_ = device.CreateBindGroupLayout(&desc);
    }
    {
        // Group 1 of the entity passes: 0 = this draw's ObjectUniforms slot (dynamic offset), and
        // ADR-703's 2 = the per-entity effect records (FXL), read-only storage indexed by
        // `object.fxA.w`. Binding 1 is left free because the skinned layout puts its joint palette
        // there (skinning.cpp) and the two layouts must agree on every binding they share.
        // Everything that draws with this layout -- water, the sky and atmosphere triangles, the
        // overdraw count, meshed SDFs -- binds a group made from it; only pbr.wgsl reads binding 2.
        std::array<wgpu::BindGroupLayoutEntry, 2> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.hasDynamicOffset = true;
        entries[0].buffer.minBindingSize = sizeof(ObjectUniforms);
        entries[1].binding = 2;
        entries[1].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[1].buffer.minBindingSize = sizeof(world::EntityFxRecord);
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "object-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        objectLayout_ = device.CreateBindGroupLayout(&desc);
    }
    {
        // 0 sampler, 1..5 the glTF textures, then ADR-030: 6 the material program block, 7 the
        // 16-byte select region naming this material's program, 8 the field block (only the entity
        // pass reads it there; procedural.wgsl and sdf_raymarch.wgsl bind their own at group 1). ADR-1642: 9 and 10
        // the program texture arrays (sRGB, linear), 11 their repeating sampler. ADR-3147: 12 the height map.
        std::array<wgpu::BindGroupLayoutEntry, 13> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Fragment;
        entries[0].sampler.type = wgpu::SamplerBindingType::Filtering;
        for (std::uint32_t i = 1; i < 6; ++i) {
            entries[i].binding = i;
            entries[i].visibility = wgpu::ShaderStage::Fragment;
            entries[i].texture.sampleType = wgpu::TextureSampleType::Float;
            entries[i].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        }
        entries[6].binding = 6;
        entries[6].visibility = wgpu::ShaderStage::Fragment;
        // ADR-036: the program block outgrew the uniform size limit when the op budget went from
        // 16 to 48, so it is a read-only storage buffer.
        entries[6].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        entries[6].buffer.minBindingSize = MaterialPrograms::kBufferSize;
        entries[7].binding = 7;
        entries[7].visibility = wgpu::ShaderStage::Fragment;
        entries[7].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[7].buffer.minBindingSize = MaterialPrograms::kSelectSize;
        entries[8].binding = 8;
        entries[8].visibility = wgpu::ShaderStage::Fragment;
        entries[8].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[8].buffer.minBindingSize = FieldUniforms::kBufferSize;
        for (std::uint32_t i = 9; i < 11; ++i) {
            entries[i].binding = i;
            entries[i].visibility = wgpu::ShaderStage::Fragment;
            entries[i].texture.sampleType = wgpu::TextureSampleType::Float;
            entries[i].texture.viewDimension = wgpu::TextureViewDimension::e2DArray;
        }
        entries[11].binding = 11;
        entries[11].visibility = wgpu::ShaderStage::Fragment;
        entries[11].sampler.type = wgpu::SamplerBindingType::Filtering;
        entries[12].binding = 12;
        entries[12].visibility = wgpu::ShaderStage::Fragment;
        entries[12].texture.sampleType = wgpu::TextureSampleType::Float;
        entries[12].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "material-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        materialLayout_ = device.CreateBindGroupLayout(&desc);
        // ADR-3345: the same group with a surface shader's two uniforms after it, for its pipelines only.
        std::array<wgpu::BindGroupLayoutEntry, 15> surface{};
        std::copy(entries.begin(), entries.end(), surface.begin());
        for (std::uint32_t i = 13; i < 15; ++i) {
            surface[i].binding = i;
            surface[i].visibility = wgpu::ShaderStage::Fragment;
            surface[i].buffer.type = wgpu::BufferBindingType::Uniform;
        }
        surface[13].buffer.minBindingSize = sizeof(shaders::StdUniforms);
        desc.label = "surface-material-layout";
        desc.entryCount = surface.size();
        desc.entries = surface.data();
        surfaceMaterialLayout_ = device.CreateBindGroupLayout(&desc);
    }
    {
        std::array<wgpu::BindGroupLayoutEntry, 6> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Fragment;
        entries[0].sampler.type = wgpu::SamplerBindingType::Filtering;
        entries[1].binding = 1;
        entries[1].visibility = wgpu::ShaderStage::Fragment;
        entries[1].texture.sampleType = wgpu::TextureSampleType::Float;
        entries[1].texture.viewDimension = wgpu::TextureViewDimension::Cube;
        entries[2] = entries[1];
        entries[2].binding = 2;
        entries[3].binding = 3;
        entries[3].visibility = wgpu::ShaderStage::Fragment;
        entries[3].texture.sampleType = wgpu::TextureSampleType::Float;
        entries[3].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        // ADR-049: the sky's own equirect, with a sampler that wraps in longitude so the
        // antimeridian is not a visible column. Only shaders/skybox.wgsl declares these; the
        // pipeline layout is explicit, so every other pipeline on this group simply ignores them.
        entries[4] = entries[3];
        entries[4].binding = 4;
        entries[5].binding = 5;
        entries[5].visibility = wgpu::ShaderStage::Fragment;
        entries[5].sampler.type = wgpu::SamplerBindingType::Filtering;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "ibl-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        iblLayout_ = device.CreateBindGroupLayout(&desc);
    }
    {
        // ADR-137: filterable, with a linear sampler, so the tonemap can upscale a scene target
        // rendered below output resolution. RGBA16Float is filterable on this backend.
        std::array<wgpu::BindGroupLayoutEntry, 3> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Fragment;
        entries[0].texture.sampleType = wgpu::TextureSampleType::Float;
        entries[0].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[1].binding = 1;
        entries[1].visibility = wgpu::ShaderStage::Fragment;
        entries[1].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[1].buffer.minBindingSize = sizeof(TonemapUniforms);
        entries[2].binding = 2;
        entries[2].visibility = wgpu::ShaderStage::Fragment;
        entries[2].sampler.type = wgpu::SamplerBindingType::Filtering;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "tonemap-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        tonemapLayout_ = device.CreateBindGroupLayout(&desc);
    }
    {
        std::array<wgpu::BindGroupLayout, 4> layouts = {frameLayout_, objectLayout_, materialLayout_, iblLayout_};
        wgpu::PipelineLayoutDescriptor desc{};
        desc.label = "scene-pipeline-layout";
        desc.bindGroupLayoutCount = layouts.size();
        desc.bindGroupLayouts = layouts.data();
        scenePipelineLayout_ = device.CreatePipelineLayout(&desc);
        layouts[2] = surfaceMaterialLayout_; // ADR-3345
        desc.label = "surface-pipeline-layout";
        surfacePipelineLayout_ = device.CreatePipelineLayout(&desc);
    }
    { // ADR-1820: glossy SSR's pyramid and group 3 (its pipelines are built the first frame a scene asks)
        glossySsr_ = std::make_unique<GlossySsr>(context_, shaders_);
        if (auto r = glossySsr_->init(frameLayout_, objectLayout_, materialLayout_); !r) {
            return std::unexpected(r.error());
        }
    }
    {
        wgpu::PipelineLayoutDescriptor desc{};
        desc.label = "tonemap-pipeline-layout";
        desc.bindGroupLayoutCount = 1;
        desc.bindGroupLayouts = &tonemapLayout_;
        tonemapPipelineLayout_ = device.CreatePipelineLayout(&desc);
    }

    // ---- uniform buffers and bind groups ----
    {
        wgpu::BufferDescriptor desc{};
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        desc.label = "frame-uniforms";
        desc.size = sizeof(FrameUniforms);
        frameUniforms_ = device.CreateBuffer(&desc);
        desc.label = "tonemap-uniforms";
        desc.size = sizeof(TonemapUniforms);
        tonemapUniforms_ = device.CreateBuffer(&desc);
    }
    // ADR-128: the object buffer and its bind group are made by the same routine that later grows
    // them, so the allocation path has exactly one implementation and the first one is not special.
    // ADR-703: the effect-record buffer first, because the object group names both.
    ensureEntityFxCapacity(1);
    ensureObjectCapacity(kInitialObjects);

    // ---- default textures ----
    whiteSrgb_ = gpu::solidTexture(context_, 255, 255, 255, 255, true, "default-white-srgb");
    whiteLinear_ = gpu::solidTexture(context_, 255, 255, 255, 255, false, "default-white");
    flatNormal_ = gpu::solidTexture(context_, 128, 128, 255, 255, false, "default-normal");
    {
        wgpu::TextureDescriptor desc{};
        desc.label = "default-black-cube";
        desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {1, 1, 6};
        desc.format = wgpu::TextureFormat::RGBA16Float;
        blackCube_.texture = device.CreateTexture(&desc);
        blackCube_.format = desc.format;
        blackCube_.width = blackCube_.height = 1;
        wgpu::TextureViewDescriptor viewDesc{};
        viewDesc.label = "default-black-cube";
        viewDesc.dimension = wgpu::TextureViewDimension::Cube;
        viewDesc.arrayLayerCount = 6;
        blackCubeView_ = blackCube_.texture.CreateView(&viewDesc);
        blackLut_ = gpu::solidTexture(context_, 0, 0, 0, 255, false, "default-lut");
    }
    {
        wgpu::SamplerDescriptor desc{};
        desc.label = "ibl-sampler";
        desc.addressModeU = wgpu::AddressMode::ClampToEdge;
        desc.addressModeV = wgpu::AddressMode::ClampToEdge;
        desc.addressModeW = wgpu::AddressMode::ClampToEdge;
        desc.magFilter = wgpu::FilterMode::Linear;
        desc.minFilter = wgpu::FilterMode::Linear;
        desc.mipmapFilter = wgpu::MipmapFilterMode::Linear;
        iblSampler_ = device.CreateSampler(&desc);
        // ADR-049: the same filtering, wrapping in u. An equirect's u is longitude and is
        // periodic; clamping it there blends the seam column against itself.
        desc.label = "sky-equirect-sampler";
        desc.addressModeU = wgpu::AddressMode::Repeat;
        skySampler_ = device.CreateSampler(&desc);
        // ADR-137: the tonemap's upscale when the scene target is smaller than the output. Clamped
        // and linear, with no mip filtering -- the HDR target has one level.
        desc.label = "tonemap-sampler";
        desc.addressModeU = wgpu::AddressMode::ClampToEdge;
        desc.mipmapFilter = wgpu::MipmapFilterMode::Nearest;
        tonemapSampler_ = device.CreateSampler(&desc);
    }
    rebuildIblBindGroup();

    if (auto r = createLightResources(); !r) {
        return r;
    }
    if (auto r = shadows_->init(sizeof(FrameUniforms)); !r) {
        return r;
    }
    if (auto r = closeCasters_->init(frameLayout_); !r) {
        return r;
    }
    if (auto r = shadowMask_->init(frameLayout_); !r) {
        return r;
    }
    if (auto r = ao_->init(frameLayout_); !r) {
        return r;
    }
    if (auto r = contactMap_->init(context_, shaders_); !r) {
        return r;
    }
    if (auto r = contactAnswers_->initMap(context_, shaders_); !r) {
        return r;
    }
    if (auto r = contactMarks_->init(context_, shaders_); !r) {
        return r;
    }
    rebuildFrameBindGroups();
    return {};
}

Result<void> SceneRenderer::initPart1() {
    [[maybe_unused]] const auto& device = context_.device();

    if (auto r = createPipelines(); !r) {
        return r;
    }
    if (auto r = environment_->init(); !r) {
        return r;
    }
    if (auto r = particles_->init(fields_->buffer(), splines_->buffer(), fields_->gridBuffer()); !r) {
        return r;
    }
    if (auto r = procedurals_->init(kHdrFormat, kDepthFormat, frameLayout_, materialLayout_, iblLayout_, 1,
                                    fields_->buffer(), splines_->buffer(), fields_->gridBuffer());
        !r) {
        return r;
    }
    return {};
}

Result<void> SceneRenderer::initPart2() {
    [[maybe_unused]] const auto& device = context_.device();
    if (auto r = sdfs_->init(kHdrFormat, kDepthFormat, frameLayout_, objectLayout_, materialLayout_, iblLayout_,
                             fields_->buffer());
        !r) {
        return r;
    }
    // ADR-086: the skinned variants of the lit and depth-only pipelines, and the joint buffer they
    // read. Same frame, material and IBL groups; only group 1 differs.
    if (auto r = skinning_->init(frameLayout_, materialLayout_, iblLayout_, objectUniforms_,
                                 sizeof(ObjectUniforms), entityFxBuffer_,
                                 static_cast<std::uint64_t>(entityFxCapacity_) * sizeof(world::EntityFxRecord),
                                 kHdrFormat, kDepthFormat);
        !r) {
        return r;
    }
    // ADR-1812: the entity lit pass's compiled-materials variants, built from pbr.wgsl with the programs spliced in.
    entityMaterials_ = std::make_unique<CompiledMaterialVariants>(
        context_, shaders_, "pbr.wgsl", "entity",
        [this](const wgpu::ShaderModule& module, std::span<const scene::MaterialProgramGpu> programs,
               std::uint32_t litFeatures, const CompiledMaterialVariants::Start& start) {
            bool textured = false;
            for (const scene::MaterialProgramGpu& p : programs) {
                textured = textured || p.textureOps.x >= 0;
            }
            for (const bool withTextures : {false, true}) {
                if (withTextures && !textured) {
                    break;
                }
                for (const LitVariant v : {LitVariant::OpaqueCull, LitVariant::OpaqueNoCull, LitVariant::Blend}) {
                    if (!createLitPipeline(module, v, nullptr, withTextures, &start, litFeatures)) {
                        return false;
                    }
                }
            }
            return true;
        });
    // ADR-3345: every lighting feature on, so a scene that starts using one never waits for a surface to be built again.
    surfaceShaders_ = std::make_unique<SurfaceShaders>(
        context_, shaders_, [this](const wgpu::ShaderModule& module, std::size_t variant, const SurfaceShaders::Start& start) {
            static constexpr LitVariant kOrder[] = {LitVariant::OpaqueCull, LitVariant::OpaqueNoCull, LitVariant::Blend};
            return createLitPipeline(module, kOrder[variant], nullptr, false, &start, kAllLitFeatures, false, false,
                                     &surfacePipelineLayout_)
                .has_value();
        });
    // ADR-099: water draws inside the scene pass with the scene's own frame, object and IBL
    // groups, and one of its own for the surface settings.
    if (auto r = water_->init(context_, shaders_, kHdrFormat, kDepthFormat, frameLayout_, objectLayout_,
                              iblLayout_);
        !r) {
        return r;
    }
    // ADR-703: RIBBON draws inside the scene pass with the scene's own frame group and nothing else.
    if (auto r = ribbons_->init(context_, shaders_, kHdrFormat, kDepthFormat, frameLayout_); !r) {
        return r;
    }
    if (auto r = contactAnswers_->initBursts(shaders_, kHdrFormat, kDepthFormat, frameLayout_); !r) {
        return r;
    }
    if (auto r = meshWire_->init(context_, shaders_, kHdrFormat, kDepthFormat, frameLayout_); !r) {
        return r;
    }
    return {};
}

Result<void> SceneRenderer::initPart3() {
    [[maybe_unused]] const auto& device = context_.device();
    // ADR-1200: the ecosystem runs its own passes after the lit pass, on the shared targets.
    if (auto r = ecosystem_->init(context_, shaders_, kHdrFormat, kDepthFormat); !r) {
        return r;
    }
    // ADR-1221: the Astral Forge runs its own passes after the lit pass, on the shared targets.
    if (auto r = astral_->init(context_, shaders_, kHdrFormat, kDepthFormat); !r) {
        return r;
    }
    if (auto r = clouds_->init(context_, shaders_, kHdrFormat); !r) {
        return std::unexpected(r.error());
    }
    // ADR-1289: the clouds first -- they are sky, behind the ecosystem's glints and the astral's particles
    environments_ = {clouds_.get(), ecosystem_.get(), astral_.get()}; // ADR-1200: the seam, in run order
    // Wave 3: SHELL draws inside the scene pass too, with the frame group, a group of its own and the
    // IBL group (a shield's sheen).
    if (auto r = shells_->init(context_, shaders_, kHdrFormat, kDepthFormat, frameLayout_, iblLayout_); !r) {
        return r;
    }
    if (auto r = debug_->init(kHdrFormat, kDepthFormat, frameLayout_); !r) {
        return r;
    }
    // ADR-040: the volume march reads the particle systems' emissive aggregates, so emissive
    // particles light the dust around them (one-directional: the fog never touches the sim).
    if (auto r = volumes_->init(kHdrFormat, kDepthFormat, frameLayout_, fields_->buffer(), particles_->glowBuffer());
        !r) {
        return r;
    }
    if (auto r = volumetricLight_->init(); !r) { // ADR-2210
        return r;
    }
    if (auto r = simulation_->init(fields_->gridBuffer()); !r) {
        return r;
    }
    if (auto r = postProcessor_->init(); !r) {
        return r;
    }
    if (auto r = temporal_->init(); !r) {
        return r;
    }
    // DF: the distortion passes read the frame block (group 0) and write HDR and emission.
    if (auto r = distortion_->init(frameLayout_, kHdrFormat, kEmissionFormat); !r) {
        return r;
    }
    return {};
}

Result<void> SceneRenderer::initTail() {
    sdfs_->setMeshPipelines(litOpaqueCull_, litOpaqueNoCull_); // Mesh-mode objects draw as entities
    if (!initErrors_.clean()) {
        return fail("renderer initialization raised {} GPU error(s): {}", initErrors_.raised(),
                    context_.lastError());
    }
    // Every subsystem's passes mark themselves on the one frame timeline, so the intervals
    // between consecutive pass ends partition the frame and each pass is charged its own work.
    particles_->setTimeline(timeline_.get());
    procedurals_->setTimeline(timeline_.get());
    sdfs_->setTimeline(timeline_.get());
    volumes_->setTimeline(timeline_.get());
    volumetricLight_->setTimeline(timeline_.get());
    simulation_->setTimeline(timeline_.get());
    ao_->setTimeline(timeline_.get());
    shadowMask_->setTimeline(timeline_.get());
    closeCasters_->setTimeline(timeline_.get());
    postProcessor_->setTimeline(timeline_.get());
    distortion_->setTimeline(timeline_.get());
    temporal_->setTimeline(timeline_.get()); // ADR-1066: the temporal passes were charged to post/meter
    initialised_ = true;
    return {};
}

// ---- the environment the scene is lit by --------------------------------------------------------

void SceneRenderer::updateEnvironment(const scene::Scene& scene) {
    const scene::TextureId id = scene.environment.environmentMap;
    const bool valid = id != scene::kInvalidTexture && id < scene.textures.size() && scene.textures[id].isHdr();
    if (!valid) {
        // ADR-036: no HDR map, so synthesise one from the procedural sky. It is built once and
        // rebuilt only when a sky parameter (or the key light it takes its sun from) changes, so
        // this costs nothing per frame.
        environmentTexture_ = scene::kInvalidTexture;
        if (!scene.environment.sky.enabled) {
            if (skyBuilt_ || ibl_.valid) {
                setIbl(IblResources{});
                skyBuilt_ = false;
                skyHash_ = 0;
                skyDeferral_ = scene::RebuildDeferral{};
            }
            skyJob_.reset();
            return;
        }
        const scene::SkyRuntime sky = scene::resolveSky(scene.environment.sky, scene.lights);
        // ADR-919: the tier's floor under the cube's size. The prefiltered cube's first mip is what
        // the background pass draws as the visible sky (skybox.wgsl, the procedural-IBL branch), so
        // it is floored with the source cube; a scene lit by an HDRI draws the map itself (ADR-049)
        // and needs neither. The sizes are part of the key: a tier change rebuilds the sky.
        EnvironmentSettings envSettings;
        const std::uint32_t defaultCube = envSettings.cubeSize;
        const std::uint32_t defaultPrefiltered = envSettings.prefilteredSize;
        if (qualitySettings_.skyCubeFloor > 0) {
            envSettings.cubeSize = std::max(envSettings.cubeSize, qualitySettings_.skyCubeFloor);
            envSettings.prefilteredSize = std::max(envSettings.prefilteredSize, qualitySettings_.skyCubeFloor);
        }
        const std::uint64_t hash = sky.hash() * 1000003ull + static_cast<std::uint64_t>(envSettings.cubeSize) * 8191ull +
                                   static_cast<std::uint64_t>(envSettings.prefilteredSize);
        // ADR-1022: a sky within the rebuild tolerance of the one on screen is the one on screen.
        // Routes through slow chains move it by parts per million a frame, and without this every
        // one of those frames paid the whole chain (about 20 ms at 1080p in the Sonic Garden).
        const bool sameSizes = envSettings.cubeSize == builtSkyCube_ && envSettings.prefilteredSize == builtSkyPrefiltered_;
        // ADR-1070: live, once a sky exists at these sizes, the capped and amortised schedule owns
        // it. A first sky, or a tier change, is built at once below: there is nothing to lag behind.
        if (liveSky_.enabled && skyBuilt_ && ibl_.valid && sameSizes) {
            if (serviceLiveSky(sky, hash, envSettings)) {
                return;
            }
        } else {
            skyJob_.reset();
        }
        if (skyBuilt_ && ibl_.valid &&
            (hash == skyHash_ || (sameSizes && scene::skyWithinRebuildTolerance(builtSky_, sky)))) {
            skyDeferral_.deferring = false;
            return;
        }
        // ADR-233. The chain below is `processSky`, whose own header says "blocks like `process`
        // does; call it when the sky's hash changes, not per frame" -- and a drag on any of the ten
        // sky parameters, or on the key light the sun is resolved from, changes the hash every
        // frame. Measured interleaved against an idle arm in one process, a sky drag ran the chain
        // on 46% of its frames and took `render.record` from 0.96 ms median to 26.8 ms mean / 78.8
        // p95, and the frame from 32.9 ms median to 48.4.
        //
        // So the same policy ADR-084 gave procedural geometry: an expensive rebuild waits for the
        // inputs to hold still, with a ceiling so a long drag still refreshes. The sky that is on
        // screen meanwhile is the last one built, which is a few frames behind -- and the canvas
        // says so, because `environmentAwaitingRebuild()` feeds the activity indicator.
        //
        // The guard is `skyBuilt_ && ibl_.valid`: a scene that has never had a sky gets one at
        // once, whatever it costs. There is nothing to be behind.
        if (interactiveEnvBudgetMs_ > 0.0 && skyBuilt_ && ibl_.valid &&
            skyDeferral_.lastMs > interactiveEnvBudgetMs_) {
            const auto now = std::chrono::steady_clock::now();
            const double sinceMs = lastSkyPollTime_.time_since_epoch().count() == 0
                                       ? 0.0
                                       : std::chrono::duration<double, std::milli>(now - lastSkyPollTime_).count();
            lastSkyPollTime_ = now;
            if (!scene::advanceRebuildDeferral(skyDeferral_, hash, skyHash_, sinceMs)) {
                return;
            }
        }
        const auto skyStart = std::chrono::steady_clock::now();
        if ((envSettings.cubeSize != defaultCube || envSettings.prefilteredSize != defaultPrefiltered) &&
            (envSettings.cubeSize != loggedSkyFloorCube_ || envSettings.prefilteredSize != loggedSkyFloorPrefiltered_)) {
            // Once per change, as the march's floor is: a sky whose colours or sun move rebuilds on
            // every frame whose hash moves, and would otherwise say this sixty times a second.
            log::info("the tier's floor raised the procedural sky's cube from {} to {} px a face and its "
                      "prefiltered cube -- the visible sky -- from {} to {}",
                      defaultCube, envSettings.cubeSize, defaultPrefiltered, envSettings.prefilteredSize);
            loggedSkyFloorCube_ = envSettings.cubeSize;
            loggedSkyFloorPrefiltered_ = envSettings.prefilteredSize;
        }
        auto built = environment_->processSky(sky, envSettings);
        if (!built) {
            log::error("procedural sky: {}", built.error().message);
            setIbl(IblResources{});
            skyBuilt_ = false;
            return;
        }
        // What it cost, which is what decides whether the next one is allowed to wait. Measured
        // rather than assumed: the chain's cost depends on the cube and prefilter sizes, and a
        // hard-coded "skies are expensive" would defer a cheap one for no reason.
        skyDeferral_.lastMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - skyStart).count();
        skyDeferral_.deferring = false;
        skyDeferral_.settledForMs = 0.0;
        skyDeferral_.heldForMs = 0.0;
        built->fromSky = true;
        setIbl(*built);
        skyBuilt_ = true;
        skyHash_ = hash;
        builtSky_ = sky;
        builtSkyCube_ = envSettings.cubeSize;
        builtSkyPrefiltered_ = envSettings.prefilteredSize;
        return;
    }
    skyJob_.reset();
    if (&scene == environmentScene_ && scene.identity == environmentIdentity_ && id == environmentTexture_ &&
        scene.textureVersion == environmentVersion_) {
        return;
    }
    auto ibl = environment_->process(scene.textures[id]);
    if (!ibl) {
        log::error("environment: {}", ibl.error().message);
        setIbl(IblResources{});
    } else {
        setIbl(*ibl);
    }
    skyBuilt_ = false;
    skyHash_ = 0;
    environmentScene_ = &scene;
    environmentIdentity_ = scene.identity;
    environmentTexture_ = id;
    environmentVersion_ = scene.textureVersion;
}


bool SceneRenderer::liveSkyBuildInFlight() const {
    return skyJob_ && skyJob_->active();
}

// ADR-1070. One call a frame while the live schedule owns the sky. A build in flight takes its next
// slice and, on its last, is swapped in; otherwise a sky past ADR-1022's tolerance of the one the
// lighting was built from starts a build, at most `maxRateHz` times a second. Returns true always
// (the blocking path never runs live once a sky exists); the bool is there so a caller that wants
// the old path for a frame has one place to say so.
bool SceneRenderer::serviceLiveSky(const scene::SkyRuntime& sky, std::uint64_t hash,
                                   const EnvironmentSettings& settings) {
    skyDeferral_.deferring = false;
    if (skyJob_ && skyJob_->active()) {
        if (environment_->advanceSky(*skyJob_, liveSky_.passBudget)) {
            IblResources built = skyJob_->result;
            if (!built.valid) {
                log::error("procedural sky (live): the build raised GPU errors: {}", context_.lastError());
                skyJob_.reset();
                return true;
            }
            built.fromSky = true;
            setIbl(built);
            skyHash_ = skyJobHash_;
            builtSky_ = skyJob_->sky;
            ++liveSkyBuilds_;
            skyJob_.reset();
        }
        return true;
    }
    if (hash == skyHash_ || scene::skyWithinRebuildTolerance(builtSky_, sky)) {
        return true;
    }
    const auto now = std::chrono::steady_clock::now();
    const double minGapMs = liveSky_.maxRateHz > 0.0 ? 1000.0 / liveSky_.maxRateHz : 0.0;
    if (lastSkyJobStart_.time_since_epoch().count() != 0 &&
        std::chrono::duration<double, std::milli>(now - lastSkyJobStart_).count() < minGapMs) {
        return true;
    }
    if (!skyJob_) {
        skyJob_ = std::make_unique<SkyBuildJob>();
    }
    if (auto r = environment_->beginSky(*skyJob_, sky, settings); !r) {
        log::error("procedural sky (live): {}", r.error().message);
        skyJob_.reset();
        return true;
    }
    skyJobHash_ = hash;
    lastSkyJobStart_ = now;
    // The first slice this frame: a build that fits one budget swaps in on the frame it started.
    return serviceLiveSky(sky, hash, settings);
}

// The froxel-build pass's uniform block (shaders/clusters.wgsl `ClusterParams`).
namespace {
struct ClusterParamsGpu {
    glm::uvec4 grid;  // x, y, z froxel counts, w = local light count
    glm::vec4 depth;  // near, far, tan(fovY/2) * aspect, tan(fovY/2)
    glm::vec4 lights[kMaxSceneLights]; // xyz = view-space position, w = influence radius
    glm::vec4 peaks[kMaxSceneLights / 4]; // ADR-2219: light n's lightPeak in peaks[n / 4][n % 4]
    glm::uvec4 options;                   // ADR-2515: x = ClusterOrder (1 = rank order, best first)
};
static_assert(sizeof(ClusterParamsGpu) == 32 + 16 * kMaxSceneLights + 4 * kMaxSceneLights + 16);

bool draftCityLightsDisabled() {
    static const bool off = [] {
        const char* e = std::getenv("AVGEN_DRAFT_CITY_LIGHTS_OFF");
        return e != nullptr && *e != '\0' && std::string_view(e) != "0";
    }();
    return off;
}
constexpr std::uint32_t kClusterBufferWords = kClusterCount * (1 + kMaxLightsPerCluster);
} // namespace

// ---- GPU resources: lights, frame bind groups, aux targets --------------------------------------

Result<void> SceneRenderer::createLightResources() {
    const auto& device = context_.device();
    {
        wgpu::BufferDescriptor desc{};
        desc.label = "scene-lights";
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        desc.size = sizeof(GpuLight) * kMaxSceneLights;
        lightBuffer_ = device.CreateBuffer(&desc);
        desc.label = "cluster-lights";
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc;
        desc.size = static_cast<std::uint64_t>(kClusterBufferWords) * sizeof(std::uint32_t);
        clusterBuffer_ = device.CreateBuffer(&desc);
        desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        desc.label = "cluster-params";
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        desc.size = sizeof(ClusterParamsGpu);
        clusterParams_ = device.CreateBuffer(&desc);
    }
    // The cluster build writes what the shading pass reads, so it needs its own writable layout.
    {
        std::array<wgpu::BindGroupLayoutEntry, 2> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Compute;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.minBindingSize = sizeof(ClusterParamsGpu);
        entries[1].binding = 1;
        entries[1].visibility = wgpu::ShaderStage::Compute;
        entries[1].buffer.type = wgpu::BufferBindingType::Storage;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "cluster-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        clusterLayout_ = device.CreateBindGroupLayout(&desc);
    }
    {
        std::array<wgpu::BindGroupEntry, 2> entries{};
        entries[0].binding = 0;
        entries[0].buffer = clusterParams_;
        entries[0].size = sizeof(ClusterParamsGpu);
        entries[1].binding = 1;
        entries[1].buffer = clusterBuffer_;
        entries[1].size = static_cast<std::uint64_t>(kClusterBufferWords) * sizeof(std::uint32_t);
        wgpu::BindGroupDescriptor desc{};
        desc.label = "cluster-bind-group";
        desc.layout = clusterLayout_;
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        clusterBindGroup_ = device.CreateBindGroup(&desc);
    }
    {
        auto module = shaders_.load("clusters.wgsl");
        if (!module) {
            return std::unexpected(module.error());
        }
        clusterModule_ = *module;
        wgpu::PipelineLayoutDescriptor layoutDesc{};
        layoutDesc.label = "cluster-pipeline-layout";
        layoutDesc.bindGroupLayoutCount = 1;
        layoutDesc.bindGroupLayouts = &clusterLayout_;
        wgpu::PipelineLayout layout = device.CreatePipelineLayout(&layoutDesc);
        wgpu::ComputePipelineDescriptor desc{};
        desc.label = "cluster-build";
        desc.layout = layout;
        desc.compute.module = clusterModule_;
        desc.compute.entryPoint = "cs_build";
        device.PushErrorScope(wgpu::ErrorFilter::Validation);
        clusterPipeline_ = gpu::createComputePipeline(device, &desc);
        std::string error;
        auto future = device.PopErrorScope(wgpu::CallbackMode::WaitAnyOnly,
                                           [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
                                               if (type != wgpu::ErrorType::NoError) {
                                                   error = gpu::Context::toString(msg);
                                               }
                                           });
        context_.waitFor(future);
        if (!error.empty() || !clusterPipeline_) {
            return fail("cluster build pipeline failed: {}", error);
        }
    }
    // The linearly transformed cone table (ADR-033): fitted at startup, never shipped as data.
    {
        // Deterministic and the same for every renderer: fitted once per process (a render job builds two renderers in
        // the frame loop, and the fit was a fifth of each one's init).
        static const LtcTable table = buildLtcTable();
        auto upload = [&](const std::vector<glm::vec4>& source, const char* label) {
            gpu::GpuTexture out;
            wgpu::TextureDescriptor desc{};
            desc.label = label;
            desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
            desc.dimension = wgpu::TextureDimension::e2D;
            desc.size = {table.size, table.size, 1};
            desc.format = wgpu::TextureFormat::RGBA16Float;
            out.texture = device.CreateTexture(&desc);
            out.view = out.texture.CreateView();
            out.width = out.height = table.size;
            out.format = desc.format;
            std::vector<std::uint16_t> halves(source.size() * 4);
            for (std::size_t i = 0; i < source.size(); ++i) {
                for (int c = 0; c < 4; ++c) {
                    halves[i * 4 + static_cast<std::size_t>(c)] =
                        gpu::floatToHalf(std::clamp(source[i][c], -1000.0f, 1000.0f));
                }
            }
            wgpu::TexelCopyTextureInfo destination{};
            destination.texture = out.texture;
            wgpu::TexelCopyBufferLayout layout{};
            layout.bytesPerRow = table.size * 8;
            layout.rowsPerImage = table.size;
            const wgpu::Extent3D size = {table.size, table.size, 1};
            context_.queue().WriteTexture(&destination, halves.data(), halves.size() * sizeof(std::uint16_t),
                                          &layout, &size);
            return out;
        };
        ltc1_ = upload(table.matrix, "ltc-matrix");
        ltc2_ = upload(table.terms, "ltc-terms");
        wgpu::SamplerDescriptor desc{};
        desc.label = "ltc-sampler";
        desc.addressModeU = wgpu::AddressMode::ClampToEdge;
        desc.addressModeV = wgpu::AddressMode::ClampToEdge;
        desc.addressModeW = wgpu::AddressMode::ClampToEdge;
        desc.magFilter = wgpu::FilterMode::Linear;
        desc.minFilter = wgpu::FilterMode::Linear;
        ltcSampler_ = device.CreateSampler(&desc);
    }
    {
        // Bound in place of the linear depth target before the first frame allocated it.
        wgpu::TextureDescriptor desc{};
        desc.label = "linear-depth-placeholder";
        desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {1, 1, 1};
        desc.format = kLinearDepthFormat;
        linearDepthDefault_.texture = device.CreateTexture(&desc);
        linearDepthDefault_.view = linearDepthDefault_.texture.CreateView();
        linearDepthDefault_.width = linearDepthDefault_.height = 1;
        linearDepthDefault_.format = desc.format;
        const float far = 1.0e7f;
        wgpu::TexelCopyTextureInfo destination{};
        destination.texture = linearDepthDefault_.texture;
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow = 4;
        layout.rowsPerImage = 1;
        const wgpu::Extent3D size = {1, 1, 1};
        context_.queue().WriteTexture(&destination, &far, sizeof(far), &layout, &size);
    }
    {
        // ADR-715: bound at group 0 binding 12 while the scene has no terrain. Its one texel is
        // never read -- `terrainMap1.w` is 0 and `terrainGroundAt` returns before the load.
        wgpu::TextureDescriptor desc{};
        desc.label = "terrain-height-placeholder";
        desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {1, 1, 1};
        desc.format = wgpu::TextureFormat::R32Float;
        terrainHeightDefault_.texture = device.CreateTexture(&desc);
        terrainHeightDefault_.view = terrainHeightDefault_.texture.CreateView();
        terrainHeightDefault_.width = terrainHeightDefault_.height = 1;
        terrainHeightDefault_.format = desc.format;
        const float zero = 0.0f;
        wgpu::TexelCopyTextureInfo destination{};
        destination.texture = terrainHeightDefault_.texture;
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow = 4;
        layout.rowsPerImage = 1;
        const wgpu::Extent3D size = {1, 1, 1};
        context_.queue().WriteTexture(&destination, &zero, sizeof(zero), &layout, &size);
    }
    {
        // ADR-918: the fog's view of the sky, group 0 binding 16, and the 1x1 bound in its place
        // wherever the map cannot be read -- the passes that run before it is written each frame,
        // and its own pass. Both RGBA16F, the HDR target's format, because the map holds radiance.
        // CopySrc so a test can read the map back and see what the fog was given.
        auto make = [&](std::uint32_t w, std::uint32_t h, wgpu::TextureUsage usage, const char* label) {
            wgpu::TextureDescriptor desc{};
            desc.label = label;
            desc.usage = usage;
            desc.dimension = wgpu::TextureDimension::e2D;
            desc.size = {w, h, 1};
            desc.format = kHdrFormat;
            gpu::GpuTexture t;
            t.texture = device.CreateTexture(&desc);
            t.view = t.texture.CreateView();
            t.width = w;
            t.height = h;
            t.format = desc.format;
            return t;
        };
        fogSkyMap_ = make(kFogSkyWidth, kFogSkyHeight,
                          wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding |
                              wgpu::TextureUsage::CopySrc,
                          "fog-sky-map");
        fogSkyPlaceholder_ = make(1, 1, wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
                                  "fog-sky-placeholder");
        const std::array<std::uint16_t, 4> black = {0, 0, 0, 0x3C00}; // (0, 0, 0, 1) in half floats
        wgpu::TexelCopyTextureInfo destination{};
        destination.texture = fogSkyPlaceholder_.texture;
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow = 8;
        layout.rowsPerImage = 1;
        const wgpu::Extent3D size = {1, 1, 1};
        context_.queue().WriteTexture(&destination, black.data(), sizeof(black), &layout, &size);
        // Azimuth wraps; elevation does not -- the map's top row is the zenith and its bottom the
        // horizon, and neither continues past itself.
        wgpu::SamplerDescriptor sd{};
        sd.label = "fog-sky-sampler";
        sd.addressModeU = wgpu::AddressMode::Repeat;
        sd.addressModeV = wgpu::AddressMode::ClampToEdge;
        sd.addressModeW = wgpu::AddressMode::ClampToEdge;
        sd.magFilter = wgpu::FilterMode::Linear;
        sd.minFilter = wgpu::FilterMode::Linear;
        sd.mipmapFilter = wgpu::MipmapFilterMode::Nearest;
        fogSkySampler_ = device.CreateSampler(&sd);
        sd.label = "refraction-sampler"; // ADR-1603
        sd.addressModeU = wgpu::AddressMode::ClampToEdge;
        refractionSampler_ = device.CreateSampler(&sd);
    }
    lightStaging_.resize(kMaxSceneLights);
    clusterStaging_.assign(kClusterBufferWords, 0u);
    return {};
}

void SceneRenderer::rebuildFrameBindGroups() {
    const auto& device = context_.device();
    auto make = [&](const wgpu::Buffer& frameBuffer, const wgpu::TextureView& shadowAtlas,
                    const wgpu::TextureView& aoView, const wgpu::TextureView& depthView,
                    const wgpu::TextureView& maskView, const wgpu::TextureView& fogSkyView, const char* label,
                    const wgpu::TextureView* refraction = nullptr) {
        std::array<wgpu::BindGroupEntry, 24> entries{};
        entries[0].binding = 0;
        entries[0].buffer = frameBuffer;
        entries[0].size = sizeof(FrameUniforms);
        entries[1].binding = 1;
        entries[1].buffer = lightBuffer_;
        entries[1].size = sizeof(GpuLight) * kMaxSceneLights;
        entries[2].binding = 2;
        entries[2].buffer = clusterBuffer_;
        entries[2].size = static_cast<std::uint64_t>(kClusterBufferWords) * sizeof(std::uint32_t);
        entries[3].binding = 3;
        entries[3].buffer = shadows_->uniforms();
        entries[3].size = sizeof(ShadowUniforms);
        entries[4].binding = 4;
        entries[4].textureView = shadowAtlas;
        entries[5].binding = 5;
        entries[5].sampler = shadows_->comparisonSampler();
        entries[6].binding = 6;
        entries[6].textureView = aoView;
        entries[7].binding = 7;
        entries[7].textureView = depthView;
        entries[8].binding = 8;
        entries[8].textureView = ltc1_.view;
        entries[9].binding = 9;
        entries[9].textureView = ltc2_.view;
        entries[10].binding = 10;
        entries[10].sampler = ltcSampler_;
        entries[11].binding = 11;
        entries[11].textureView = maskView;
        entries[12].binding = 15;
        entries[12].buffer = fields_->gridBuffer();
        entries[12].size = FieldUniforms::kGridBufferSize;
        entries[13].binding = 12;
        entries[13].textureView = terrainHeightView();
        entries[14].binding = 16; // ADR-918
        entries[14].textureView = fogSkyView;
        entries[15].binding = 17;
        entries[15].sampler = fogSkySampler_;
        entries[16].binding = 18; // ADR-1603
        entries[16].textureView = refraction != nullptr ? *refraction : fogSkyPlaceholder_.view;
        entries[17].binding = 19;
        entries[17].sampler = refractionSampler_;
        entries[18].binding = 13; // ADR-3235
        entries[18].textureView = contactMap_->view();
        entries[19].binding = 14;
        entries[19].sampler = contactMap_->sampler();
        entries[20].binding = 20; // ADR-3238
        entries[20].textureView = contactAnswers_->view();
        entries[21].binding = 21;
        entries[21].buffer = contactAnswers_->ripples();
        entries[21].size = ContactAnswersRenderer::kRipplesBytes;
        entries[22].binding = 22; // ADR-3247
        entries[22].textureView = contactMarks_->ground();
        entries[23].binding = 23;
        entries[23].textureView = contactMarks_->stain();
        wgpu::BindGroupDescriptor desc{};
        desc.label = label;
        desc.layout = frameLayout_;
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        return device.CreateBindGroup(&desc);
    };
    const wgpu::TextureView sceneDepth = linearDepth_.valid() ? linearDepth_.view : linearDepthDefault_.view;
    // ADR-3376: at most one of the two is active, and `shadowMaskParams.x` says which.
    const wgpu::TextureView& mask = closeCasters_->active() ? closeCasters_->output() : shadowMask_->output();
    frameBindGroup_ = make(frameUniforms_, shadows_->atlasView(), ao_->output(), sceneDepth,
                           mask, fogSkyMap_.view, "frame-bind-group");
    // ADR-1603: the same group with the refraction copy, for the draws after it was taken.
    frameBindGroupRefract_ =
        refractionCopyView_ ? make(frameUniforms_, shadows_->atlasView(), ao_->output(), sceneDepth,
                                   mask, fogSkyMap_.view, "frame-bind-group-refract",
                                   &refractionCopyView_)
                            : frameBindGroup_;
    // The prepass, the shadow passes, the linear-depth pass and the AO passes all write something
    // the shading pass reads, so their copy binds placeholders in those slots. Ambient occlusion
    // reads the linear depth through its own group instead.
    // ADR-918: and the fog's sky map, because the map's own pass draws with this group and may not
    // sample the texture it renders into.
    frameBindGroupAux_ = make(frameUniforms_, shadows_->dummyAtlasView(), ao_->placeholder(),
                              linearDepthDefault_.view, shadowMask_->placeholder(), fogSkyPlaceholder_.view,
                              "frame-bind-group-aux");
    // ADR-087: the mask pass is the one caller that needs the real atlas and the real linear depth
    // while still being forbidden the mask -- it is computing the shading pass's own shadow terms,
    // through the shading pass's own bindings, into the target it must not sample.
    frameBindGroupMask_ = make(frameUniforms_, shadows_->atlasView(), ao_->placeholder(), sceneDepth,
                               shadowMask_->placeholder(), fogSkyPlaceholder_.view, "frame-bind-group-mask");
    for (std::uint32_t v = 0; v < kMaxShadowViews; ++v) {
        shadowFrameGroups_[v] = make(shadows_->viewUniforms(v), shadows_->dummyAtlasView(), ao_->placeholder(),
                                     linearDepthDefault_.view, shadowMask_->placeholder(), fogSkyPlaceholder_.view,
                                     "shadow-frame-group");
    }
}

Result<void> SceneRenderer::createAuxTargets(std::uint32_t width, std::uint32_t height) {
    const auto& device = context_.device();
    auto make = [&](AuxTarget& target, wgpu::TextureFormat format, const char* label) -> Result<void> {
        wgpu::TextureDescriptor desc{};
        desc.label = label;
        desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding |
                     wgpu::TextureUsage::CopySrc;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {width, height, 1};
        desc.format = format;
        device.PushErrorScope(wgpu::ErrorFilter::Validation);
        wgpu::Texture texture = device.CreateTexture(&desc);
        std::string error;
        auto future = device.PopErrorScope(wgpu::CallbackMode::WaitAnyOnly,
                                           [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
                                               if (type != wgpu::ErrorType::NoError) {
                                                   error = gpu::Context::toString(msg);
                                               }
                                           });
        context_.waitFor(future);
        if (!error.empty() || !texture) {
            return fail("auxiliary target '{}' {}x{}: {}", label, width, height, error);
        }
        target.texture = std::move(texture);
        target.view = target.texture.CreateView();
        return {};
    };
    if (auto r = make(normalRough_, kNormalFormat, "aux-normal-roughness"); !r) return r;
    if (auto r = make(velocity_, kVelocityFormat, "aux-velocity"); !r) return r;
    if (auto r = make(emission_, kEmissionFormat, "aux-emission"); !r) return r;
    if (auto r = make(ids_, kIdFormat, "aux-ids"); !r) return r;
    if (auto r = make(linearDepth_, kLinearDepthFormat, "aux-linear-depth"); !r) return r;
    if (auto r = make(prepassNormal_, kPrepassNormalFormat, "aux-prepass-normal"); !r) return r; // ADR-1813
    linearDepthGroup_ = nullptr;
    auxDebugGroup_ = nullptr;

    // ADR-115: the overdraw counter, one atomic<u32> per pixel. Sized here alongside the other
    // auxiliary targets rather than lazily inside render() so the aux-debug bind group -- built once
    // and shared across every view -- always has something valid at its storage-buffer binding, even
    // when the overdraw views are never selected. The counting pass that fills it is still opt-in;
    // only the allocation is unconditional.
    {
        const std::uint64_t bytes = static_cast<std::uint64_t>(width) * height * sizeof(std::uint32_t);
        if (bytes != overdrawBufferBytes_) {
            wgpu::BufferDescriptor bufferDesc{};
            bufferDesc.label = "aux-overdraw-counts";
            // CopySrc so tests and tools can read the raw counts back (readBuffer(), gpu/readback.hpp)
            // rather than only judging the view through its rendered colours.
            bufferDesc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst |
                               wgpu::BufferUsage::CopySrc;
            bufferDesc.size = bytes;
            overdrawBuffer_ = device.CreateBuffer(&bufferDesc);
            overdrawBufferBytes_ = bytes;
            overdrawGroup_ = nullptr;
        }
    }
    return {};
}

void SceneRenderer::setInteractivePipelineDeferral(bool on) {
    deferOnDemand_ = on;
    if (procedurals_) {
        procedurals_->setDeferredPipelines(on);
    }
    if (volumes_) {
        volumes_->setDeferredPipelines(on); // ADR-3383
    }
    shaderStack_->setPrepares(on, kHdrFormat); // ADR-3390
}

std::size_t SceneRenderer::onDemandPipelinesPending() const {
    std::size_t pending = (procedurals_ ? procedurals_->pendingPipelines() : 0) + (volumes_ ? volumes_->pendingPipelines() : 0) +
                          shaderStack_->pipelinesPending();
    for (const auto& slot : entityRefractBuilding_) {
        pending += slot && !slot->done ? 1 : 0;
    }
    for (const auto& slot : entitySsrBuilding_) {
        pending += slot && !slot->done ? 1 : 0;
    }
    return pending;
}

void SceneRenderer::prepareOnDemandPipelines(const scene::Scene& scene) {
    const std::uint32_t features = compiledMode_ != CompiledMaterialsMode::Off && !qualitySettings_.litGeneral
                                       ? litFeaturesSeen_
                                       : kAllLitFeatures;
    if (std::any_of(scene.entities.begin(), scene.entities.end(),
                    [](const scene::Entity& e) { return e.material.refraction.enabled(); })) {
        static_cast<void>(ensureEntityRefractPipelines(features));
    }
    if (scene.environment.glossyReflections &&
        std::any_of(scene.entities.begin(), scene.entities.end(), [](const scene::Entity& e) {
            return e.material.program.empty() && !e.material.unlit && !e.material.toon.enabled() && e.surfaceShader == 0;
        })) {
        static_cast<void>(ensureEntitySsrPipelines(features));
    }
    if (procedurals_) {
        procedurals_->prepareOnDemandPipelines(scene);
    }
}

void SceneRenderer::retainOnDemandPipelines() {
    if (procedurals_) {
        procedurals_->retainOnDemandPipelines();
    }
    if (volumes_) {
        volumes_->retainOnDemandPipelines();
    }
    for (const auto& slot : entityRefractBuilding_) {
        if (slot && slot->done && !slot->failed) {
            gpu::retainPipeline(context_.device(), slot->pipeline);
        }
    }
    for (const auto& slot : entitySsrBuilding_) {
        if (slot && slot->done && !slot->failed) {
            gpu::retainPipeline(context_.device(), slot->pipeline);
        }
    }
    for (const wgpu::RenderPipeline* made : {&entityRefractCull_, &entityRefractNoCull_, &entityRefractDepth_,
                                             &entityRefractDepthCull_, &entitySsrCull_, &entitySsrNoCull_}) {
        if (*made) {
            gpu::retainPipeline(context_.device(), *made);
        }
    }
}

void SceneRenderer::setQuality(QualityTier tier) {
    tier_ = tier;
    // Through the setter, not by assignment, so a tier that ever sets `renderScale` below 1 is
    // applied rather than silently ignored on a renderer whose targets already exist. No tier does
    // today, so this changes nothing today -- which is exactly when it is cheap to make right.
    setQualitySettings(QualitySettings::forTier(tier));
    if (ao_) {
        ao_->resetHistory();
    }
}

// ---- pipeline construction (ADR-117's arms are further down) ------------------------------------
//
// Everything from here to `resize` builds pipelines and the resources they bind. It is the
// half of this file that runs once; the half that runs every frame starts at `uploadMeshes`.

Result<void> SceneRenderer::createPipelines() {
    auto pbr = shaders_.load("pbr.wgsl");
    if (!pbr) return std::unexpected(pbr.error());
    auto grid = shaders_.load("grid.wgsl");
    if (!grid) return std::unexpected(grid.error());
    auto sky = shaders_.load("skybox.wgsl");
    if (!sky) return std::unexpected(sky.error());
    auto atmosphere = shaders_.load("atmosphere.wgsl");
    if (!atmosphere) return std::unexpected(atmosphere.error());
    auto fogSky = shaders_.load("fog_sky.wgsl"); // ADR-918
    if (!fogSky) return std::unexpected(fogSky.error());
    auto tonemap = shaders_.load("tonemap.wgsl");
    if (!tonemap) return std::unexpected(tonemap.error());
    tonemapModule_ = *tonemap;
    auto linear = shaders_.load("linear_depth.wgsl");
    if (!linear) return std::unexpected(linear.error());
    auto auxDebug = shaders_.load("aux_debug.wgsl");
    if (!auxDebug) return std::unexpected(auxDebug.error());
    auto overdraw = shaders_.load("overdraw_count.wgsl");
    if (!overdraw) return std::unexpected(overdraw.error());
    pbrModule_ = *pbr;

    // ADR-1562: started, so they compile in parallel with the rest of init; init() waits for them at its end.
    for (const auto& [variant, member] : {std::pair{LitVariant::OpaqueCull, &litOpaqueCull_},
                                          std::pair{LitVariant::OpaqueNoCull, &litOpaqueNoCull_},
                                          std::pair{LitVariant::Blend, &litBlend_}}) {
        if (auto r = createLitPipeline(*pbr, variant, member); !r) return std::unexpected(r.error());
    }
    auto g = createGridPipeline(*grid);
    if (!g) return std::unexpected(g.error());
    gridPipeline_ = *g;
    auto s = createSkyboxPipeline(*sky);
    if (!s) return std::unexpected(s.error());
    skyboxPipeline_ = *s;
    auto atmos = createAtmospherePipeline(*atmosphere);
    if (!atmos) return std::unexpected(atmos.error());
    atmospherePipeline_ = *atmos;
    auto fs = createFogSkyPipeline(*fogSky);
    if (!fs) return std::unexpected(fs.error());
    fogSkyPipeline_ = *fs;
    auto d = createDepthOnlyPipeline(*pbr);
    if (!d) return std::unexpected(d.error());
    depthOnlyPipeline_ = *d;
    auto ds = createDepthOnlyPipeline(*pbr, false, false, true); // ADR-3446
    if (!ds) return std::unexpected(ds.error());
    seeDepthPipeline_ = *ds;
    auto dn = createDepthOnlyPipeline(*pbr, true); // ADR-1813
    if (!dn) return std::unexpected(dn.error());
    depthNormalPipeline_ = *dn;
    auto dc = createDepthOnlyPipeline(*pbr, false, true); // ADR-3365
    if (!dc) return std::unexpected(dc.error());
    depthCullPipeline_ = *dc;
    auto dnc = createDepthOnlyPipeline(*pbr, true, true);
    if (!dnc) return std::unexpected(dnc.error());
    depthNormalCullPipeline_ = *dnc;
    auto l = createLinearDepthPipeline(*linear);
    if (!l) return std::unexpected(l.error());
    linearDepthPipeline_ = *l;
    if (auto x = createAuxDebugResources(*auxDebug); !x) {
        return std::unexpected(x.error());
    }
    overdrawModule_ = *overdraw;
    if (auto x = createOverdrawResources(); !x) {
        return std::unexpected(x.error());
    }
    auto o = createOverdrawCountPipeline(*overdraw);
    if (!o) return std::unexpected(o.error());
    overdrawCountPipeline_ = *o;
    return {};
}

Result<wgpu::RenderPipeline> SceneRenderer::finishPipeline(const wgpu::RenderPipelineDescriptor& desc,
                                                          const char* label) {
    context_.device().PushErrorScope(wgpu::ErrorFilter::Validation);
    wgpu::RenderPipeline pipeline = gpu::createRenderPipeline(context_.device(), &desc);
    std::string error;
    auto future = context_.device().PopErrorScope(
        wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
            if (type != wgpu::ErrorType::NoError) {
                error = gpu::Context::toString(msg);
            }
        });
    context_.waitFor(future);
    if (!error.empty() || !pipeline) {
        return fail("pipeline '{}' creation failed: {}", label, error);
    }
    return pipeline;
}

namespace {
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
} // namespace

Result<wgpu::RenderPipeline> SceneRenderer::createLitPipeline(const wgpu::ShaderModule& module, LitVariant variant,
                                                               wgpu::RenderPipeline* startInto, bool programTextures,
                                                               const CompiledMaterialVariants::Start* sink,
                                                               std::uint32_t litFeatures, bool refract, bool ssr,
                                                               const wgpu::PipelineLayout* layout) {
    VertexLayoutStorage vertex;
    wgpu::BlendState blend{};
    blend.color.operation = wgpu::BlendOperation::Add;
    blend.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
    blend.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    blend.alpha.operation = wgpu::BlendOperation::Add;
    blend.alpha.srcFactor = wgpu::BlendFactor::One;
    blend.alpha.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    // Blended surfaces keep the auxiliary targets of the opaque geometry behind them (ADR-035):
    // a normal or an identifier averaged over a transparency is worse than none.
    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, kHdrFormat, variant == LitVariant::Blend ? &blend : nullptr,
                     variant == LitVariant::Blend ? wgpu::ColorWriteMask::None : wgpu::ColorWriteMask::All);
    // ADR-1820: the glossy SSR adds its difference to the colour and leaves the surface's other targets as they are.
    wgpu::BlendState additive{};
    additive.color.operation = wgpu::BlendOperation::Add;
    additive.color.srcFactor = wgpu::BlendFactor::One;
    additive.color.dstFactor = wgpu::BlendFactor::One;
    additive.alpha.operation = wgpu::BlendOperation::Add;
    additive.alpha.srcFactor = wgpu::BlendFactor::Zero;
    additive.alpha.dstFactor = wgpu::BlendFactor::One;
    if (ssr) {
        fillSceneTargets(colorTargets, kHdrFormat, &additive, wgpu::ColorWriteMask::None);
    }
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = ssr ? "fs_main_ssr" : refract ? "fs_main_refract" : "fs_main"; // ADR-1819, ADR-1820
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = colorTargets.data();
    std::vector<wgpu::ConstantEntry> constants;
    if (refract) {
        wgpu::ConstantEntry transmission{}; // ADR-1819: the glass's diffuse gives way to what it transmits
        transmission.key = "LIT_TRANSMISSION";
        transmission.value = 1.0;
        constants.push_back(transmission);
    }
    if (ssr) {
        wgpu::ConstantEntry ssrOn{}; // ADR-1820: the shading stops at the environment reflection
        ssrOn.key = "LIT_SSR";
        ssrOn.value = 1.0;
        constants.push_back(ssrOn);
    }
    if (programTextures) {
        wgpu::ConstantEntry texturesOn{}; // ADR-1642
        texturesOn.key = "MAT_PROGRAM_TEXTURES";
        texturesOn.value = 1.0;
        constants.push_back(texturesOn);
    }
    appendLitFeatureConstants(litFeatures, constants); // ADR-1815: nothing for the general shader
    fragment.constantCount = constants.size();
    fragment.constants = constants.empty() ? nullptr : constants.data();
    wgpu::DepthStencilState depth{};
    depth.format = kDepthFormat;
    depth.depthWriteEnabled = variant == LitVariant::Blend ? wgpu::OptionalBool::False : wgpu::OptionalBool::True;
    depth.depthCompare = variant == LitVariant::Blend ? wgpu::CompareFunction::Less
                                                      : wgpu::CompareFunction::LessEqual;
    if (ssr) {
        depth.depthWriteEnabled = wgpu::OptionalBool::False; // ADR-1820: the surface's own depth, already laid
    }

    wgpu::RenderPipelineDescriptor desc{};
    const char* label = programTextures
                            ? (variant == LitVariant::OpaqueCull     ? "pbr-opaque-textured"
                               : variant == LitVariant::OpaqueNoCull ? "pbr-opaque-twosided-textured"
                                                                     : "pbr-blend-textured")
                            : (variant == LitVariant::OpaqueCull     ? "pbr-opaque"
                               : variant == LitVariant::OpaqueNoCull ? "pbr-opaque-twosided"
                                                                     : "pbr-blend");
    desc.label = ssr ? "pbr-glossy-ssr" : label;
    desc.layout = layout != nullptr ? *layout
                  : ssr             ? glossySsr_->pipelineLayout() // ADR-1820: group 3 + the pyramid
                                    : scenePipelineLayout_;
    desc.vertex.module = module;
    // `vs_main` plus the Effect Library's per-entity displacement (pbr.wgsl); the depth-only pipeline
    // below uses the same entry, so the prepass, the shadows and the colour see the same surface.
    desc.vertex.entryPoint = "vs_entity";
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex.layout;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    desc.primitive.cullMode = variant == LitVariant::OpaqueCull ? wgpu::CullMode::Back : wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    if (sink != nullptr) {
        (*sink)(desc); // ADR-1812: a compiled-materials variant starts it on Dawn's workers
        return wgpu::RenderPipeline{};
    }
    if (startInto != nullptr) {
        gpu::startRenderPipeline(context_.device(), &desc, startInto); // ADR-1562
        return wgpu::RenderPipeline{};
    }
    return finishPipeline(desc, label);
}

bool SceneRenderer::ensureEntitySsrPipelines(std::uint32_t litFeatures) {
    // ADR-1820: specialised to the scene's lit features (ADR-1815) as the opaque entities they draw over are.
    // Pipelines for a smaller feature mask still draw the reflections while the ones for a grown mask are
    // built.
    const bool have = entitySsrCull_ && entitySsrNoCull_;
    if (have && entitySsrFeatures_ == litFeatures) {
        return true;
    }
    if (entitySsrFailed_ || !pbrModule_ || !glossySsr_) {
        return false;
    }
    const auto failed = [this](const std::string& why) {
        entitySsrFailed_ = true;
        log::warn("the glossy SSR pipelines failed ({}); no screen-space reflections (ADR-1820)", why);
        return false;
    };
    if (entitySsrBuilding_[0]) {
        for (const auto& slot : entitySsrBuilding_) {
            if (!slot->done) {
                return have;
            }
        }
        for (const auto& slot : entitySsrBuilding_) {
            if (slot->failed) {
                const std::string why = slot->error;
                entitySsrBuilding_ = {};
                return failed(why);
            }
        }
        entitySsrCull_ = entitySsrBuilding_[0]->pipeline;
        entitySsrNoCull_ = entitySsrBuilding_[1]->pipeline;
        entitySsrFeatures_ = entitySsrBuildingFeatures_;
        entitySsrBuilding_ = {};
        return true;
    }
    if (deferOnDemand_) { // ADR-1805: no reflections until they land
        for (std::size_t i = 0; i < entitySsrBuilding_.size(); ++i) {
            entitySsrBuilding_[i] = std::make_shared<gpu::BackgroundPipeline>();
            const CompiledMaterialVariants::Start start =
                [this, slot = entitySsrBuilding_[i]](const wgpu::RenderPipelineDescriptor& d) {
                    gpu::startBackgroundRenderPipeline(context_.device(), &d, slot);
                };
            static_cast<void>(createLitPipeline(pbrModule_,
                                                i == 0 ? LitVariant::OpaqueCull : LitVariant::OpaqueNoCull,
                                                nullptr, false, &start, litFeatures, false, true));
        }
        entitySsrBuildingFeatures_ = litFeatures;
        return have;
    }
    entitySsrFeatures_ = litFeatures;
    auto a = createLitPipeline(pbrModule_, LitVariant::OpaqueCull, nullptr, false, nullptr, litFeatures, false, true);
    auto b = createLitPipeline(pbrModule_, LitVariant::OpaqueNoCull, nullptr, false, nullptr, litFeatures, false, true);
    if (!a || !b) {
        return failed((!a ? a : b).error().message);
    }
    entitySsrCull_ = *a;
    entitySsrNoCull_ = *b;
    return true;
}

bool SceneRenderer::ensureEntityRefractPipelines(std::uint32_t litFeatures) {
    // ADR-1819: specialised to the scene's lit features (ADR-1815), as the opaque entities around the glass are: the
    // general shader on the glass's pixels cost +1.3 ms on the S3 lab. Rebuilt when the (sticky) mask grows.
    // Pipelines for a smaller feature mask still draw glass while the ones for a grown mask are built.
    bool have = entityRefractCull_ && entityRefractNoCull_ && entityRefractDepth_ && entityRefractDepthCull_;
    if (have && entityRefractFeatures_ == litFeatures) {
        return true;
    }
    if (entityRefractFailed_ || !pbrModule_) {
        return false;
    }
    if (entityRefractBuilding_[0]) {
        for (const auto& slot : entityRefractBuilding_) {
            if (!slot->done) {
                return have;
            }
        }
        for (const auto& slot : entityRefractBuilding_) {
            if (slot->failed) {
                log::warn("the entity refraction pipelines failed ({}); refractive entities draw opaque (ADR-1819)",
                          slot->error);
                entityRefractFailed_ = true;
                entityRefractBuilding_ = {};
                return false;
            }
        }
        entityRefractCull_ = entityRefractBuilding_[0]->pipeline;
        entityRefractNoCull_ = entityRefractBuilding_[1]->pipeline;
        entityRefractDepth_ = entityRefractBuilding_[2]->pipeline;
        entityRefractDepthCull_ = entityRefractBuilding_[3]->pipeline;
        entityRefractFeatures_ = entityRefractBuildingFeatures_; // a mask grown meanwhile is built from the next frame
        entityRefractBuilding_ = {};
        log::info("entity refraction pipelines built (an imported glass or a refractive entity; ADR-1819)");
        return true;
    }
    const auto background = [this](std::size_t i) -> CompiledMaterialVariants::Start {
        entityRefractBuilding_[i] = std::make_shared<gpu::BackgroundPipeline>();
        return [this, slot = entityRefractBuilding_[i]](const wgpu::RenderPipelineDescriptor& d) {
            gpu::startBackgroundRenderPipeline(context_.device(), &d, slot);
        };
    };
    CompiledMaterialVariants::Start startCull;
    CompiledMaterialVariants::Start startNoCull;
    if (deferOnDemand_) {
        startCull = background(0);
        startNoCull = background(1);
        entityRefractBuildingFeatures_ = litFeatures;
    } else {
        entityRefractFeatures_ = litFeatures;
    }
    auto a = createLitPipeline(pbrModule_, LitVariant::OpaqueCull, nullptr, false, startCull ? &startCull : nullptr,
                               litFeatures, true);
    auto b = createLitPipeline(pbrModule_, LitVariant::OpaqueNoCull, nullptr, false,
                               startNoCull ? &startNoCull : nullptr, litFeatures, true);
    // The depth lay-down: the prepass's stages inside the scene pass, its colour targets written by nothing.
    VertexLayoutStorage vertex;
    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, kHdrFormat, nullptr, wgpu::ColorWriteMask::None, wgpu::ColorWriteMask::None);
    wgpu::FragmentState fragment{};
    fragment.module = pbrModule_;
    fragment.entryPoint = "fs_depth";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = colorTargets.data();
    wgpu::DepthStencilState depth{};
    depth.format = kDepthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::True;
    depth.depthCompare = wgpu::CompareFunction::Less;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "entity-refract-depth";
    desc.layout = scenePipelineLayout_;
    desc.vertex.module = pbrModule_;
    desc.vertex.entryPoint = "vs_entity";
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex.layout;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    if (deferOnDemand_) {
        background(2)(desc);
        desc.label = "entity-refract-depth-cull"; // ADR-3365
        desc.primitive.cullMode = wgpu::CullMode::Back;
        background(3)(desc);
        return have;
    }
    auto c = finishPipeline(desc, "entity-refract-depth");
    desc.label = "entity-refract-depth-cull"; // ADR-3365: laid down for the faces the colour draws
    desc.primitive.cullMode = wgpu::CullMode::Back;
    auto d = finishPipeline(desc, "entity-refract-depth-cull");
    if (!a || !b || !c || !d) {
        log::warn("the entity refraction pipelines failed ({}); refractive entities draw opaque (ADR-1819)",
                  (!a ? a : !b ? b : !c ? c : d).error().message);
        entityRefractFailed_ = true;
        return false;
    }
    entityRefractCull_ = *a;
    entityRefractNoCull_ = *b;
    entityRefractDepth_ = *c;
    entityRefractDepthCull_ = *d;
    log::info("entity refraction pipelines built (an imported glass or a refractive entity; ADR-1819)");
    return true;
}

bool SceneRenderer::ensureTexturedLitPipelines() {
    if (litTexturedOpaqueCull_ && litTexturedOpaqueNoCull_ && litTexturedBlend_) {
        return true;
    }
    if (litTexturedFailed_ || !pbrModule_) {
        return false;
    }
    auto a = createLitPipeline(pbrModule_, LitVariant::OpaqueCull, nullptr, true);
    auto b = createLitPipeline(pbrModule_, LitVariant::OpaqueNoCull, nullptr, true);
    auto c = createLitPipeline(pbrModule_, LitVariant::Blend, nullptr, true);
    if (!a || !b || !c) {
        log::warn("the textured lit pipelines failed ({}); entities whose program samples a texture draw it as color 1 "
                  "(ADR-1642)",
                  (!a ? a : !b ? b : c).error().message);
        litTexturedFailed_ = true;
        return false;
    }
    litTexturedOpaqueCull_ = *a;
    litTexturedOpaqueNoCull_ = *b;
    litTexturedBlend_ = *c;
    log::info("textured lit pipelines built (a material program samples a texture; ADR-1642)");
    return true;
}

bool SceneRenderer::programSamplesTexture(const scene::Material& material) const {
    if (qualitySettings_.materialProgramsOff || material.program.empty()) {
        return false;
    }
    const int slot = materialPrograms_->slotOf(material.program);
    return slot >= 0 && materialPrograms_->block().programs[slot].textureOps.x >= 0;
}

void SceneRenderer::warnUntexturedPaths(const scene::Scene& scene) {
    const auto check = [&](const std::string& surface, const scene::Material& material, const char* kind) {
        if (programSamplesTexture(material) && untexturedWarned_.insert(surface).second) {
            log::warn("{} '{}': material program '{}' samples a texture, which only entities (terrain, meshes) draw; "
                      "here its texture ops read color 1 and a flat normal (ADR-1642)",
                      kind, surface, material.program);
        }
    };
    for (const scene::ProceduralGeometry& p : scene.procedurals) {
        check(p.name, p.material, "procedural");
    }
    for (const scene::SdfObject& o : scene.sdfs) {
        check(o.name, o.material, "SDF object");
    }
}

Result<wgpu::RenderPipeline> SceneRenderer::createGridPipeline(const wgpu::ShaderModule& module) {
    VertexLayoutStorage vertex;
    wgpu::BlendState blend{};
    blend.color.operation = wgpu::BlendOperation::Add;
    blend.color.srcFactor = wgpu::BlendFactor::One;
    blend.color.dstFactor = wgpu::BlendFactor::One;
    blend.alpha.operation = wgpu::BlendOperation::Add;
    blend.alpha.srcFactor = wgpu::BlendFactor::One;
    blend.alpha.dstFactor = wgpu::BlendFactor::Zero;
    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, kHdrFormat, &blend);
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = "fs_main";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = colorTargets.data();
    wgpu::DepthStencilState depth{};
    depth.format = kDepthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::False;
    depth.depthCompare = wgpu::CompareFunction::Less;

    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "grid-pipeline";
    desc.layout = scenePipelineLayout_;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_main";
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex.layout;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    return finishPipeline(desc, "grid-pipeline");
}

// ADR-230. Additive into the HDR target and the emission target; every other aux target keeps the
// opaque geometry's, which is the rule `water_renderer.cpp` states -- a normal or a velocity
// averaged over a transparency is worse than none at all. The comet's velocity in particular is
// deliberately left alone: writing the sky's camera-only velocity for a fast-moving comet is what
// would smear it under motion blur, and writing a correct one would need the previous frame's
// trajectory, which is state this system does not keep.
Result<wgpu::RenderPipeline> SceneRenderer::createAtmospherePipeline(const wgpu::ShaderModule& module) {
    wgpu::BlendState additive{};
    additive.color.operation = wgpu::BlendOperation::Add;
    additive.color.srcFactor = wgpu::BlendFactor::One;
    additive.color.dstFactor = wgpu::BlendFactor::One;
    additive.alpha.operation = wgpu::BlendOperation::Add;
    additive.alpha.srcFactor = wgpu::BlendFactor::One;
    additive.alpha.dstFactor = wgpu::BlendFactor::One;

    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, kHdrFormat, nullptr);
    for (std::uint32_t i = 0; i < kSceneTargetCount; ++i) {
        colorTargets[i].writeMask =
            (i == 0 || i == 3) ? wgpu::ColorWriteMask::All : wgpu::ColorWriteMask::None;
    }
    colorTargets[0].blend = &additive;
    colorTargets[3].blend = &additive;

    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = "fs_atmosphere";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = colorTargets.data();

    // The same depth state as the sky: tested so terrain occludes it, never written so the water
    // and particles drawn after it still composite correctly.
    wgpu::DepthStencilState depth{};
    depth.format = kDepthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::False;
    depth.depthCompare = wgpu::CompareFunction::LessEqual;

    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "atmosphere-pipeline";
    desc.layout = scenePipelineLayout_;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_atmosphere";
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    return finishPipeline(desc, "atmosphere-pipeline");
}

// ADR-918: the fog's view of the sky. One fullscreen triangle over the small map, no depth, one
// target: the map. The scene pipeline layout, so the pass binds the groups the sky itself does and
// reads the sky through the same code (`skyBackgroundAt`, shaders/sky_background.wgsl).
Result<wgpu::RenderPipeline> SceneRenderer::createFogSkyPipeline(const wgpu::ShaderModule& module) {
    wgpu::ColorTargetState target{};
    target.format = kHdrFormat;
    target.writeMask = wgpu::ColorWriteMask::All;
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = "fs_fog_sky";
    fragment.targetCount = 1;
    fragment.targets = &target;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "fog-sky-pipeline";
    desc.layout = scenePipelineLayout_;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_fog_sky";
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    return finishPipeline(desc, "fog-sky-pipeline");
}

Result<wgpu::RenderPipeline> SceneRenderer::createSkyboxPipeline(const wgpu::ShaderModule& module) {
    std::array<wgpu::ColorTargetState, kSceneTargetCount> colorTargets{};
    fillSceneTargets(colorTargets, kHdrFormat, nullptr);
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = "fs_sky";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = colorTargets.data();
    wgpu::DepthStencilState depth{};
    depth.format = kDepthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::False;
    depth.depthCompare = wgpu::CompareFunction::LessEqual;

    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "skybox-pipeline";
    desc.layout = scenePipelineLayout_;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_sky";
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    return finishPipeline(desc, "skybox-pipeline");
}

// Depth-only entities and meshed SDFs: the same vertex stage as the lit pipeline, so the depth it
// writes matches exactly, used by the prepass and by every shadow view (ADR-034).
// `cullBack` (ADR-3365): the prepass of a surface whose back faces the colour pass culls. A shadow view draws both faces
// of everything: an open one-sided surface still stops the light that reaches its back.
Result<wgpu::RenderPipeline> SceneRenderer::createDepthOnlyPipeline(const wgpu::ShaderModule& module,
                                                                    bool withNormal, bool cullBack,
                                                                    bool everyFragment) {
    VertexLayoutStorage vertex;
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = withNormal ? "fs_depth_normal" : "fs_depth";
    wgpu::ColorTargetState normalTarget{};
    normalTarget.format = kPrepassNormalFormat;
    normalTarget.writeMask = wgpu::ColorWriteMask::All;
    fragment.targetCount = withNormal ? 1 : 0;
    fragment.targets = withNormal ? &normalTarget : nullptr;
    const wgpu::ConstantEntry noDither{nullptr, "DEPTH_DITHER", 0.0}; // ADR-3446
    fragment.constantCount = everyFragment ? 1 : 0;
    fragment.constants = everyFragment ? &noDither : nullptr;
    wgpu::DepthStencilState depth{};
    depth.format = kDepthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::True;
    depth.depthCompare = wgpu::CompareFunction::Less;
    wgpu::RenderPipelineDescriptor desc{};
    const char* label = withNormal ? (cullBack ? "depth-normal-cull" : "depth-normal")
                                   : (cullBack ? "depth-only-cull" : "depth-only");
    desc.label = label;
    desc.layout = scenePipelineLayout_;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_entity"; // the lit pipelines' vertex stage, displacement included
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex.layout;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    desc.primitive.cullMode = cullBack ? wgpu::CullMode::Back : wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    return finishPipeline(desc, label);
}

// ADR-115: the overdraw / fragment-density counting pass's own bind group layout and pipeline
// layout -- group 0 frame, group 1 object (both the ordinary ones), group 2 nothing but the
// counter buffer. It shares no bind group or pipeline with the real opaque pass on purpose: see
// overdraw_count.wgsl for why writing that buffer from a fragment shader must stay off the normal
// path.
Result<void> SceneRenderer::createOverdrawResources() {
    const auto& device = context_.device();
    if (!overdrawLayout_) {
        wgpu::BindGroupLayoutEntry entry{};
        entry.binding = 0;
        entry.visibility = wgpu::ShaderStage::Fragment;
        entry.buffer.type = wgpu::BufferBindingType::Storage;
        wgpu::BindGroupLayoutDescriptor layoutDesc{};
        layoutDesc.label = "overdraw-layout";
        layoutDesc.entryCount = 1;
        layoutDesc.entries = &entry;
        overdrawLayout_ = device.CreateBindGroupLayout(&layoutDesc);
    }
    std::array<wgpu::BindGroupLayout, 3> layouts = {frameLayout_, objectLayout_, overdrawLayout_};
    wgpu::PipelineLayoutDescriptor layoutDesc{};
    layoutDesc.label = "overdraw-pipeline-layout";
    layoutDesc.bindGroupLayoutCount = layouts.size();
    layoutDesc.bindGroupLayouts = layouts.data();
    overdrawPipelineLayout_ = device.CreatePipelineLayout(&layoutDesc);
    return {};
}

// Same vertex stage as the depth-only pipeline (so the geometry it counts is transformed exactly
// as the real opaque pass would), a fragment stage that only touches the counter buffer, no colour
// target, and `depthCompare = Always` with writes off: the depth attachment is present only because
// a render pass needs one, and Always means every fragment reaches the shader whatever is already
// in the buffer -- the disabled hidden-surface removal overdraw_count.wgsl's header explains.
Result<wgpu::RenderPipeline> SceneRenderer::createOverdrawCountPipeline(const wgpu::ShaderModule& module) {
    VertexLayoutStorage vertex;
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = "fs_overdraw";
    fragment.targetCount = 0;
    fragment.targets = nullptr;
    wgpu::DepthStencilState depth{};
    depth.format = kDepthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::False;
    depth.depthCompare = wgpu::CompareFunction::Always;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "overdraw-count";
    desc.layout = overdrawPipelineLayout_;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_main";
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex.layout;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    // Back-face culled, like the real opaque pass (LitVariant::OpaqueCull) -- not None, like the
    // depth-only pipeline this otherwise mirrors. A closed mesh has a front face and a back face at
    // every covered pixel; counting both would report two hits for one solid object sitting alone in
    // the scene, which is not overdraw at all. Two-sided materials are outside this diagnostic's
    // scope: this pass estimates depth complexity, not exact renderer cost.
    desc.primitive.cullMode = wgpu::CullMode::Back;
    desc.depthStencil = &depth;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    return finishPipeline(desc, "overdraw-count");
}

Result<wgpu::RenderPipeline> SceneRenderer::createLinearDepthPipeline(const wgpu::ShaderModule& module) {
    const auto& device = context_.device();
    if (!linearDepthLayout_) {
        wgpu::BindGroupLayoutEntry entry{};
        entry.binding = 0;
        entry.visibility = wgpu::ShaderStage::Fragment;
        entry.texture.sampleType = wgpu::TextureSampleType::Depth;
        entry.texture.viewDimension = wgpu::TextureViewDimension::e2D;
        wgpu::BindGroupLayoutDescriptor layoutDesc{};
        layoutDesc.label = "linear-depth-layout";
        layoutDesc.entryCount = 1;
        layoutDesc.entries = &entry;
        linearDepthLayout_ = device.CreateBindGroupLayout(&layoutDesc);
    }
    const std::array<wgpu::BindGroupLayout, 2> layouts = {frameLayout_, linearDepthLayout_};
    wgpu::PipelineLayoutDescriptor layoutDesc{};
    layoutDesc.label = "linear-depth-pipeline-layout";
    layoutDesc.bindGroupLayoutCount = layouts.size();
    layoutDesc.bindGroupLayouts = layouts.data();
    wgpu::PipelineLayout layout = device.CreatePipelineLayout(&layoutDesc);
    wgpu::ColorTargetState colorTarget{};
    colorTarget.format = kLinearDepthFormat;
    colorTarget.writeMask = wgpu::ColorWriteMask::All;
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = "fs_linear_depth";
    fragment.targetCount = 1;
    fragment.targets = &colorTarget;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "linear-depth";
    desc.layout = layout;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_linear_depth";
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    return finishPipeline(desc, "linear-depth");
}

Result<void> SceneRenderer::createAuxDebugResources(const wgpu::ShaderModule& module) {
    const auto& device = context_.device();
    if (!auxDebugUniforms_) {
        wgpu::BufferDescriptor bufferDesc{};
        bufferDesc.label = "aux-debug-uniforms";
        bufferDesc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        bufferDesc.size = sizeof(AuxDebugUniforms);
        auxDebugUniforms_ = device.CreateBuffer(&bufferDesc);
    }
    if (!auxDebugLayout_) {
        std::array<wgpu::BindGroupLayoutEntry, 8> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Fragment;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.minBindingSize = sizeof(AuxDebugUniforms);
        for (std::uint32_t i = 1; i < 7; ++i) {
            entries[i].binding = i;
            entries[i].visibility = wgpu::ShaderStage::Fragment;
            entries[i].texture.sampleType = i == 4 ? wgpu::TextureSampleType::Uint
                                                   : wgpu::TextureSampleType::UnfilterableFloat;
            entries[i].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        }
        // ADR-115: the overdraw counter, read-only here -- only the counting pass writes it.
        entries[7].binding = 7;
        entries[7].visibility = wgpu::ShaderStage::Fragment;
        entries[7].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
        wgpu::BindGroupLayoutDescriptor layoutDesc{};
        layoutDesc.label = "aux-debug-layout";
        layoutDesc.entryCount = entries.size();
        layoutDesc.entries = entries.data();
        auxDebugLayout_ = device.CreateBindGroupLayout(&layoutDesc);
    }
    wgpu::PipelineLayoutDescriptor layoutDesc{};
    layoutDesc.label = "aux-debug-pipeline-layout";
    layoutDesc.bindGroupLayoutCount = 1;
    layoutDesc.bindGroupLayouts = &auxDebugLayout_;
    auxDebugPipelineLayout_ = device.CreatePipelineLayout(&layoutDesc);
    auxDebugModule_ = module;
    return {};
}

Result<wgpu::RenderPipeline> SceneRenderer::auxDebugPipelineFor(wgpu::TextureFormat format) {
    const auto key = static_cast<std::uint32_t>(format);
    if (auto it = auxDebugPipelines_.find(key); it != auxDebugPipelines_.end()) {
        return it->second;
    }
    wgpu::ColorTargetState colorTarget{};
    colorTarget.format = format;
    colorTarget.writeMask = wgpu::ColorWriteMask::All;
    wgpu::FragmentState fragment{};
    fragment.module = auxDebugModule_;
    fragment.entryPoint = "fs_aux";
    fragment.targetCount = 1;
    fragment.targets = &colorTarget;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "aux-debug";
    desc.layout = auxDebugPipelineLayout_;
    desc.vertex.module = auxDebugModule_;
    desc.vertex.entryPoint = "vs_aux";
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    auto pipeline = finishPipeline(desc, "aux-debug");
    if (pipeline) {
        auxDebugPipelines_[key] = *pipeline;
    }
    return pipeline;
}

Result<wgpu::RenderPipeline> SceneRenderer::tonemapPipelineFor(wgpu::TextureFormat format) {
    const auto key = static_cast<std::uint32_t>(format);
    if (auto it = tonemapPipelines_.find(key); it != tonemapPipelines_.end()) {
        return it->second;
    }
    wgpu::ColorTargetState colorTarget{};
    colorTarget.format = format;
    colorTarget.writeMask = wgpu::ColorWriteMask::All;
    wgpu::FragmentState fragment{};
    fragment.module = tonemapModule_;
    fragment.entryPoint = "fs_main";
    fragment.targetCount = 1;
    fragment.targets = &colorTarget;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "tonemap-pipeline";
    desc.layout = tonemapPipelineLayout_;
    desc.vertex.module = tonemapModule_;
    desc.vertex.entryPoint = "vs_main";
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    auto pipeline = finishPipeline(desc, "tonemap-pipeline");
    if (pipeline) {
        tonemapPipelines_[key] = *pipeline;
    }
    return pipeline;
}

// ---- resize -------------------------------------------------------------------------------------

Result<void> SceneRenderer::resize(std::uint32_t width, std::uint32_t height) {
    if (width == 0 || height == 0) {
        return fail("resize to zero size ({}x{})", width, height);
    }
    // ADR-137 step 2: the caller's size is the *output* size; the scene renders at `renderScale` of
    // it and the tonemap upscales (step 1 gave it a filtered sampler for exactly this). Offline
    // forces 1.0, so a deliverable is never scaled. Rounded to even and floored at 16 px: an odd
    // width maps a column differently under a non-integer ratio, and a target small enough to lose
    // a froxel is not a quality setting.
    outputWidth_ = width;
    outputHeight_ = height;
    const float scale = std::clamp(qualitySettings_.renderScale, 0.25f, 2.0f);
    if (scale != 1.0f) {
        const auto scaled = [scale](std::uint32_t v) {
            const auto n = static_cast<std::uint32_t>(std::lround(static_cast<float>(v) * scale));
            return std::max<std::uint32_t>(16u, n & ~1u);
        };
        width = scaled(width);
        height = scaled(height);
    }
    if (hdr_.valid() && hdr_.width() == width && hdr_.height() == height) {
        return {};
    }
    gpu::RenderTargetDesc desc{};
    desc.width = width;
    desc.height = height;
    desc.colorFormat = kHdrFormat;
    desc.depthFormat = kDepthFormat;
    desc.extraColorUsage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc; // HDR readback
    desc.label = "hdr-target";
    auto target = gpu::RenderTarget::create(context_, desc);
    if (!target) {
        return std::unexpected(target.error());
    }
    hdr_ = std::move(*target);
    if (auto r = createAuxTargets(width, height); !r) {
        return r;
    }
    rebuildFrameBindGroups();
    // Screen-space history only. Everything invalidated here was invalidated by the reallocation a
    // few lines above; the particle simulation was not, and used to be reset anyway.
    resetScreenHistory();
    tonemapBindGroup_ = nullptr;
    tonemapBoundView_ = nullptr;
    tonemapGroups_.clear();
    // The *scene* resolution, deliberately: every per-pixel number in the harness -- fragment cost,
    // overdraw, px/triangle -- is a number about the pixels the scene pass actually shaded, not
    // about the buffer they were later stretched onto.
    stats_.width = width;
    stats_.height = height;
    if (width != outputWidth_ || height != outputHeight_) {
        log::info("render scale {:.2f}: scene target {}x{} -> output {}x{}",
                  static_cast<double>(qualitySettings_.renderScale), width, height, outputWidth_,
                  outputHeight_);
    } else {
        log::debug("HDR target resized to {}x{}", width, height);
    }
    return {};
}

// ---- pass and quality arms -- the A/B measurement surface (ADR-117) -----------------------------

std::span<const SceneRenderer::PassArm> SceneRenderer::passArms() {
    using T = SceneRenderer::PassToggles;
    static constexpr SceneRenderer::PassArm kArms[] = {
        {"shadows", &T::shadows},           {"ao", &T::ao},
        {"volume", &T::volume},             {"post", &T::post},
        {"shadowmask", &T::shadowMask},     {"culling", &T::culling},
        {"water", &T::water},               {"transparency", &T::transparency},
        {"particles", &T::particles},       {"animation", &T::animation},
        {"cameramotion", &T::cameraMotion},  {"animationmotion", &T::animationMotion},
        {"auxstore", &T::auxTargetStores},   {"fxaa", &T::antialias},
        // ADR-207. Off: the frame block reports zero effects, so the per-fragment loop in
        // wave_effects.wgsl executes one uniform compare and returns. This is the arm that answers
        // "what do the surface waves cost when nothing is running", which §22 of the brief asks for
        // separately from "what does one cost when it is".
        {"waves", &T::waves},
        // ADR-230. Off: the sky-layer draw is skipped entirely, which is what makes the "effects
        // disabled" arm in §12 a real arm rather than a frame that renders the same pixels.
        {"atmospherics", &T::atmospherics},
        // ADR-1344. Off: the ecosystem dispatches every host (no CPU host cull); same picture, more threads.
        {"ecohostcull", &T::ecosystemHostCull},
        // ADR-390. Off: the Cosmic Ocean's `Draw(3)` is not recorded AND its uniform is not
    };
    return kArms;
}

bool SceneRenderer::setPassArm(PassToggles& toggles, std::string_view name, bool on) {
    for (const PassArm& arm : passArms()) {
        if (name == arm.name) {
            toggles.*(arm.flag) = on;
            return true;
        }
    }
    return false;
}

std::span<const SceneRenderer::QualityArm> SceneRenderer::qualityArms() {
    static constexpr SceneRenderer::QualityArm kArms[] = {
        // ADR-112's rule, off. Zero restores the pre-ADR-112 range of three scene radii -- which is
        // what the ADR's own `shadowTexelTarget` comment already promises, so this arm is a reader
        // of an existing contract rather than a new one.
        {"shadowrange", [](QualitySettings& q) { q.shadowTexelTarget = 0.0f; },
         "shadowTexelTarget=0 (the pre-ADR-112 range: three scene radii)"},
        // ADR-450. The Cosmic Ocean's two sample levers, separately, so that "what does an octave
        // of nebula cost" and "what does a cell of dust cost" are two measurements rather than one
        // tier that moved both and a guess about which mattered.
        {"cosmicoct", [](QualitySettings& q) { q.cosmicOctaveScale = 0.5f; },
         "cosmicOctaveScale=0.5 (nebula field octaves halved, and the domain warp down to one)"},
        {"cosmicsamples", [](QualitySettings& q) { q.cosmicSampleScale = 0.34f; },
         "cosmicSampleScale=0.34 (planet cells 3x3 -> 1x1, dust off)"},
        // ADR-450. Two arms and not one, because "is half enough" and "is quarter too far" are two
        // questions and the fraction was picked by measuring both rather than by choosing one.
        {"cosmicnebhalf", [](QualitySettings& q) { q.cosmicNebulaScale = 0.5f; },
         "cosmicNebulaScale=0.5 (the nebulae at half of each axis, a quarter of the pixels)"},
        {"cosmicnebquarter", [](QualitySettings& q) { q.cosmicNebulaScale = 0.25f; },
         "cosmicNebulaScale=0.25 (the nebulae at a quarter of each axis, a sixteenth of the pixels)"},
        // The screen-space contact march, off. It is the one shadow term the mask does not cover,
        // so it is the term that is still evaluated per pixel per directional light.
        {"contact", [](QualitySettings& q) { q.contactShadows = false; q.contactSteps = 0; },
         "contactShadows=false (no screen-space contact march)"},
        // PCSS for the key light, off: plain PCF instead. The blocker search is `pcssBlockerTaps`
        // uninterpolated textureLoads on top of the filter, and ADR-111 measured it as the largest
        // single contributor to the mask's residual.
        {"pcss", [](QualitySettings& q) { q.softShadows = false; },
         "softShadows=false (PCF instead of PCSS for the key light)"},
        // The mask at full resolution -- the High and Offline tiers' own setting, not a fabricated
        // one. Separates "the mask pass costs this" from "the mask's half resolution saves this".
        {"maskfull", [](QualitySettings& q) { q.shadowMaskScale = 1.0f; },
         "shadowMaskScale=1.0 (the mask computed per pixel, as High/Offline do)"},
        // ADR-255's fidelity arm, and the only configuration in the engine where the mask pass runs
        // at full resolution AND the lit pass reads it. Against the same frame without it, the
        // difference is the answer to "is the exported shadow AOV the term the lit pass computed,
        // or a second opinion about it" -- which ADR-087 asserted and nobody had differenced.
        // Diagnostic: no tier sets it and no deliverable should.
        {"maskconsume", [](QualitySettings& q) { q.shadowMaskFullConsume = true; },
         "the mask at FULL resolution and consumed by the lit pass (ADR-255's fidelity arm)"},
        // The positive control for that comparison (ADR-182): halve the shadow atlas. Both arms
        // read the same atlas, so both must move -- an agreement measured by an instrument that
        // cannot disagree is not agreement.
        {"shadowatlas1k", [](QualitySettings& q) { q.shadowResolution = 1024; },
         "shadowResolution=1024 (the control arm: it must move the masked and unmasked frames alike)"},
        // ADR-1165: the raymarched casters' shadow march at the map's own resolution, at half, at a quarter.
        {"astral0", [](QualitySettings& q) { q.astralTier = 0; }, "astralTier=0 (ADR-1222: the offline god: every particle, full march, exact seek)"},
        {"astral1", [](QualitySettings& q) { q.astralTier = 1; }, "astralTier=1 (ADR-1222: the live reference)"},
        {"astral2", [](QualitySettings& q) { q.astralTier = 2; }, "astralTier=2 (ADR-1222: 70% of the particles, 12 god-ray taps)"},
        {"astral3", [](QualitySettings& q) { q.astralTier = 3; }, "astralTier=3 (ADR-1222: 50%, 8 taps, no shards)"},
        {"astral4", [](QualitySettings& q) { q.astralTier = 4; }, "astralTier=4 (ADR-1222: 33%, no god rays, no shards)"},
        {"norefraction", [](QualitySettings& q) { q.refraction = false; }, "refraction=false (ADR-1603: refractive surfaces opaque, no phase)"},
        {"noglossyssr", [](QualitySettings& q) { q.glossySsr = false; }, "glossySsr=false (ADR-1820: the environment reflection alone)"},
        {"nodispersion", [](QualitySettings& q) { q.refractionDispersion = false; }, "refractionDispersion=false (ADR-1640: the single refraction read)"},
        {"waterssrhalf", [](QualitySettings& q) { q.waterSsrScale = 0.5f; }, "waterSsrScale=0.5 (ADR-1603: half the water's SSR steps and rays)"},
        {"nowaterssr", [](QualitySettings& q) { q.waterSsrScale = 0.0f; }, "waterSsrScale=0 (ADR-1603: no water SSR)"},
        {"nowaterblend", [](QualitySettings& q) { q.waterBlendedReflection = false; },
         "waterBlendedReflection=false (ADR-2022: no blended meshes drawn into the water's frame copy)"},
        {"nowhitewater", [](QualitySettings& q) { q.waterWhitewater = false; },
         "waterWhitewater=false (ADR-3183: no whitewater on the water)"},
        {"auroraplanes75", [](QualitySettings& q) { q.auroraStepScale = 0.75f; }, "auroraStepScale=0.75 (ADR-1651: 3/4 of the aurora ribbons' planes)"},
        {"auroraplaneshalf", [](QualitySettings& q) { q.auroraStepScale = 0.5f; }, "auroraStepScale=0.5 (ADR-1651: half the aurora ribbons' planes)"},
        {"cloudres", [](QualitySettings& q) { q.cloudResolutionScale = 0.6f; }, "cloudResolutionScale=0.6 (ADR-2134: the cloud march at 0.6 of its authored resolution)"},
        {"cloudsteps", [](QualitySettings& q) { q.cloudStepScale = 0.5f; }, "cloudStepScale=0.5 (ADR-2134: half the cloud march's view steps, reach kept)"},
        {"cloudlight", [](QualitySettings& q) { q.cloudLightStepScale = 0.5f; }, "cloudLightStepScale=0.5 (ADR-2134: half the cloud march's light taps)"},
        {"cloudoctaves", [](QualitySettings& q) { q.cloudErosionOctaves = 2; }, "cloudErosionOctaves=2 (ADR-2134: no fine erosion octave)"},
        {"bilinearupscale", [](QualitySettings& q) { q.spatialUpscaler = false; }, "spatialUpscaler=false (ADR-1607: the bilinear fetch)"},
        {"sdfshadowfull", [](QualitySettings& q) { q.sdfShadowScale = 1; },
         "sdfShadowScale=1 (raymarched SDF casters marched at the shadow map's own resolution)"},
        {"sdfshadowhalf", [](QualitySettings& q) { q.sdfShadowScale = 2; },
         "sdfShadowScale=2 (raymarched SDF casters marched at half the shadow map's resolution)"},
        {"sdfshadowquarter", [](QualitySettings& q) { q.sdfShadowScale = 4; },
         "sdfShadowScale=4 (raymarched SDF casters marched at a quarter, never under 512 texels)"},
        // ADR-133: the two material tiers, forced on every draw. These are *ceilings on the
        // saving*, not shippable configurations -- a shipping frame assigns the tier per draw from
        // importance, so only the small and distant reach it. Forcing the whole frame is how the
        // question "how much of the 8.4 ms residual can this rung reach at all" gets an answer
        // before anything is built on top of it.
        // The bound on D2: the clustered local-light loop reduced to nothing, with every other term
        // of the Full tier intact. Not shippable on a scene lit by 222 local lights -- it is the
        // ceiling the reduced rung is measured against, the way a pass arm is.
        {"matlights0",
         [](QualitySettings& q) {
             q.forcedMaterialTier = MaterialTier::ReducedLights;
             q.reducedTierLocalLights = 0;
         },
         "no local lights at all (the ceiling on what a light budget can save)"},
        {"matreduced",
         [](QualitySettings& q) { q.forcedMaterialTier = MaterialTier::ReducedLights; },
         "every draw at the reduced-lights tier (the ceiling on that rung's saving)"},
        {"matflat", [](QualitySettings& q) { q.forcedMaterialTier = MaterialTier::Flat; },
         "every draw at the flat tier (the ceiling on that rung's saving)"},
        // ADR-138's deciding arm: the flat tier on procedural draws only, entities left at Full.
        // The frame-global arms above measure a ceiling nobody can ship; this one measures the
        // share tier *assignment* could realize, which ADR-138 bounds at ~1.4 ms from a coverage
        // table and does not measure. Run this before building assignment, not after.
        {"matflatproc",
         [](QualitySettings& q) {
             q.proceduralMaterialTier = static_cast<int>(MaterialTier::Flat);
         },
         "the flat tier on procedural draws only (the assignable share, measured)"},
        // ADR-155: the shipping form of the same idea. `matflatproc` demotes every procedural draw
        // and fails §50 by flattening the foreground; these demote from a rung down, and rung
        // tracks projected size. The sweep is what says how much of that 5.64 ms survives sparing
        // what the camera is actually looking at.
        {"matrung1",
         [](QualitySettings& q) { q.materialTiers = true; q.flatTierFromRung = 1; },
         "flat from LOD rung 1 down (the foreground stays Full)"},
        {"matrung2",
         [](QualitySettings& q) { q.materialTiers = true; q.flatTierFromRung = 2; },
         "flat from LOD rung 2 down (only the far scatter is demoted)"},
        // ADR-139. The volumetric march at the resolution the High and Offline tiers ask for --
        // their own setting, not a fabricated one -- so the pair says what half resolution buys
        // rather than what an invented scale would.
        {"volumefull", [](QualitySettings& q) { q.volumeResolutionScale = 1.0f; },
         "volumeResolutionScale=1.0 (the march per pixel, as High/Offline do)"},
        // The Preview tier's volumetric settings, likewise its own: quarter resolution and half
        // the authored step count. Together with `volumefull` these bracket the shipped default.
        {"volumepreview",
         [](QualitySettings& q) { q.volumeResolutionScale = 0.25f; q.volumeStepScale = 0.5f; },
         "volumeResolutionScale=0.25, volumeStepScale=0.5 (the Preview tier's volume)"},
        // Resolution alone, at the Preview tier's scale, with the step count left where the scene
        // authored it. `volumepreview` moves both axes at once and so cannot say which one paid;
        // this arm and `volumesteps` are the two halves of it, and they do not divide evenly --
        // see ADR-141.
        // ADR-2218's reference arm: AO accumulated over 64 frames of history, the converged temporal picture the
        // stateless Offline resolve is judged against (render a still pose with enough frames before it). Diagnostic:
        // no tier sets it, and it brings back exactly the history ADR-2218 removed from offline output.
        {"aohistory64", [](QualitySettings& q) {
             q.aoHistoryFrames = 64;
             q.aoHistoryInRenders = true;
         },
         "aoHistoryFrames=64, kept in renders (converged temporal AO, the reference for ADR-2218's stateless resolve)"},
        {"noplantlean", [](QualitySettings& q) { q.plantsLean = false; },
         "plantsLean=false (no contact map, and plants stand whatever passes; ADR-3235)"},
        {"volumequarter", [](QualitySettings& q) { q.volumeResolutionScale = 0.25f; },
         "volumeResolutionScale=0.25 (quarter-resolution march, authored step count)"},
        // Resolution held at the default and only the ray sampling halved: the axis that trades
        // banding along the ray, separated from the one that trades detail at silhouettes.
        {"volumesteps", [](QualitySettings& q) { q.volumeStepScale = 0.5f; },
         "volumeStepScale=0.5 (half the authored march steps, resolution unchanged)"},
        // ---- the render scale (ADR-137, §15-§17) -------------------------------------------------
        //
        // The scene rendered below the output resolution, with the tonemap filtering it back up.
        // ADR-137 shipped the parameter and left it unset by every tier, and ADR-212 uses it only
        // above 1 for offline supersampling -- so until these arms existed the *downward* half of
        // the mechanism was reachable from one GPU test and from nothing a measurement could drive.
        //
        // They are the rungs of `app::kRenderScaleRungs`, so an A/B here and the adaptive
        // controller in the editor are moving the same lever by the same amounts, and a number
        // taken with one describes the other. Note these only do anything because
        // `setQualitySettings` now re-sizes: a quality arm is applied per block, after the targets
        // have been sized, which is precisely the ordering ADR-212 records as a silent no-op.
        {"scale85", [](QualitySettings& q) { q.renderScale = 0.85f; },
         "renderScale=0.85 (the scene at 72% of the canvas's pixels, filtered up)"},
        {"scale71", [](QualitySettings& q) { q.renderScale = 0.71f; },
         "renderScale=0.71 (half the pixels)"},
        {"scale58", [](QualitySettings& q) { q.renderScale = 0.58f; },
         "renderScale=0.58 (a third of the pixels)"},
        {"scale50", [](QualitySettings& q) { q.renderScale = 0.50f; },
         "renderScale=0.50 (a quarter of the pixels -- the adaptive ladder's floor)"},
        // ADR-1024: the live editor's antialiasing, on any run -- how a render or a bench reproduces
        // the live picture's FXAA without the editor.
        {"liveaa", [](QualitySettings& q) { q.antialiasFloor = kLiveAntialiasFloor; },
         "antialiasFloor=0.75 (the live editor's FXAA floor, ADR-1024)"},
        // ---- ADR-1094..1098: the live scalability levers, each as an arm so a profile can measure it ----
        {"nomotionblur", [](QualitySettings& q) { q.motionBlur = false; },
         "motionBlur=false (the live gate closed, ADR-1083)"},
        {"nodof", [](QualitySettings& q) { q.depthOfField = false; },
         "depthOfField=false (the live gate closed, ADR-1083)"},
        {"posttaps", [](QualitySettings& q) { q.postEffectQuality = 0.5f; },
         "postEffectQuality=0.5 (half the motion-blur samples and the depth-of-field tap cap)"},
        {"lodbias2", [](QualitySettings& q) { q.lodBias = 2.0f; },
         "lodBias=2 (every LOD switch at half the distance / twice the projected size; heroes exempt)"},
        {"drawdist75", [](QualitySettings& q) { q.drawDistanceScale = 0.75f; },
         "drawDistanceScale=0.75 (authored draw and entity/rig distances at three quarters; heroes exempt)"},
        {"castercull", [](QualitySettings& q) { q.shadowCasterMinPixels = 24.0f; },
         "shadowCasterMinPixels=24 (non-hero casters smaller than 24 px on screen cast no shadow)"},
        {"particlelod", [](QualitySettings& q) {
             q.particleSpawnScale = std::min(q.particleSpawnScale, 0.7f);
             q.particleCullDistance = 60.0f;
         },
         "particleSpawnScale<=0.7, particleCullDistance=60 m (non-hero emitters beyond it skipped)"},
        // ADR-3147: height maps drawn flat (normal map only), so the march's cost is a difference of two runs.
        {"noparallax", [](QualitySettings& q) { q.parallaxSteps = 0; q.parallaxShadowSteps = 0; },
         "parallaxSteps=0 (height maps drawn flat, with their normal maps)"},
        {"noparallaxshadow", [](QualitySettings& q) { q.parallaxShadowSteps = 0; },
         "parallaxShadowSteps=0 (the parallax march without self-shadowing)"},
        // ADR-3150: a terrain's relief not marched (its rock-into-ground height blend still drawn), and marched unshadowed.
        {"norelief", [](QualitySettings& q) { q.reliefSteps = 0; q.reliefShadowSteps = 0; },
         "reliefSteps=0 (a terrain's height maps blend rock into ground; nothing is marched)"},
        {"noreliefshadow", [](QualitySettings& q) { q.reliefShadowSteps = 0; },
         "reliefShadowSteps=0 (the terrain relief's march without self-shadowing)"},
        {"noprograms", [](QualitySettings& q) { q.materialProgramsOff = true; },
         "materialProgramsOff (programs bypassed: what they cost, a diagnostic arm only)"},
        {"nomultiscatter", [](QualitySettings& q) { q.multiScatter = false; },
         "multiScatter=false (single-scattering specular: the picture before ADR-1818)"},
        {"generallit", [](QualitySettings& q) { q.litGeneral = true; },
         "litGeneral (the general lit shader, no specialized variant: what ADR-1815 buys)"},
        {"aodepthnormals", [](QualitySettings& q) { q.aoDepthNormals = true; },
         "aoDepthNormals (GTAO normals from depth differences, no prepass normals: the picture before ADR-1813)"},
        {"interpreted", [](QualitySettings& q) { q.materialProgramsInterpreted = true; },
         "materialProgramsInterpreted (compiled material programs not drawn: what compiling buys, ADR-1812)"},
    };
    return kArms;
}

std::uint32_t SceneRenderer::litFeaturesInUse(const scene::Scene& scene, const FrameUniforms& frame,
                                              std::span<const std::pair<std::uint32_t, const scene::Entity*>> items,
                                              std::uint32_t lightCount) const {
    if (!scene.sdfs.empty()) {
        return kAllLitFeatures;
    }
    std::uint32_t mask = 0;
    // The frame's gates: each the condition the shader tests, read from the block the shader reads.
    if (frame.lightCounts.z > 0.5f) mask |= kLitStyled;
    if (frame.bandsSoft2.w > 0.5f) mask |= kLitBands;
    if (frame.waveCount.x > 0.0f) mask |= kLitWaves;
    const glm::vec3 ambient(frame.skyGround.ambient);
    const glm::vec3 point(frame.skyGround.pointColor);
    if (ambient.r + ambient.g + ambient.b > 0.0f || point.r + point.g + point.b > 0.0f) mask |= kLitAtmosGround;
    for (std::uint32_t i = 0; i < std::min<std::uint32_t>(lightCount, static_cast<std::uint32_t>(lightStaging_.size()));
         ++i) {
        if (lightStaging_[i].positionType.w > 2.5f) { // LIGHT_RECT and beyond (shadows.wgsl)
            mask |= kLitAreaLights;
        }
    }
    // The draws' gates, from the object uniforms staged for this frame and each material's program slot.
    for (const auto& [offset, entity] : items) {
        ObjectUniforms obj{};
        std::memcpy(&obj, objectStaging_.data() + offset, sizeof(obj));
        if (obj.fxA.z != 0.0f) mask |= kLitFx;
        if (obj.toon0.x > 0.5f) mask |= kLitToon;
        if (obj.optics.x > 0.0f || obj.optics.z != 0.0f) mask |= kLitOptics;
        if (obj.height.x > 0.0f) mask |= kLitHeight; // ADR-3147
        if (!qualitySettings_.materialProgramsOff && entity != nullptr && !entity->material.program.empty() &&
            materialPrograms_->slotOf(entity->material.program) >= 0) {
            mask |= kLitPrograms;
        }
    }
    return mask;
}

void SceneRenderer::setCompiledMaterials(CompiledMaterialsMode mode) {
    compiledMode_ = mode;
    procedurals_->setCompiledMaterials(mode != CompiledMaterialsMode::Off);
    if (entityMaterials_) {
        entityMaterials_->setMode(mode);
    }
    skinning_->setCompiledMaterials(mode);
    sdfs_->setCompiledMaterials(mode);
}

std::size_t SceneRenderer::compiledMaterialsPending() const {
    return procedurals_->pendingCompiles() + (entityMaterials_ ? entityMaterials_->pendingCompiles() : 0) +
           (surfaceShaders_ ? surfaceShaders_->pending() : 0) + // ADR-3345
           skinning_->compiledMaterialsPending() + sdfs_->compiledMaterialsPending();
}

bool SceneRenderer::compiledMaterialsActive() const {
    if (compiledMode_ == CompiledMaterialsMode::Off || compiledMaterialsPending() > 0) {
        return false;
    }
    return procedurals_->compiledMaterialsActive() || (entityMaterials_ && entityMaterials_->active());
}

bool SceneRenderer::setQualityArm(QualitySettings& settings, std::string_view name) {
    for (const QualityArm& arm : qualityArms()) {
        if (name == arm.name) {
            arm.apply(settings);
            return true;
        }
    }
    return false;
}

std::string SceneRenderer::qualityArmNames() {
    std::string names;
    for (const QualityArm& arm : qualityArms()) {
        names += names.empty() ? arm.name : std::string(",") + arm.name;
    }
    return names;
}

std::string_view SceneRenderer::qualityArmDescription(std::string_view name) {
    for (const QualityArm& arm : qualityArms()) {
        if (name == arm.name) {
            return arm.what;
        }
    }
    return {};
}

std::string SceneRenderer::passArmNames() {
    std::string names;
    for (const PassArm& arm : passArms()) {
        names += names.empty() ? arm.name : std::string(",") + arm.name;
    }
    return names;
}

void SceneRenderer::setPassToggles(const PassToggles& toggles) {
    // Arming the camera freeze captures nothing here: the *next* frame records the view it is asked
    // to freeze, and every frame after it reuses that. Capturing at the moment of the click would
    // freeze whatever the last rendered frame happened to be, which is one frame older than what the
    // person is looking at when they press it.
    if (toggles.cameraMotion && !toggles_.cameraMotion) {
        haveFrozenCamera_ = false;
    }
    toggles_ = toggles;
}

namespace {
// ADR-3150: a height map anywhere the Draft view's "Height maps" treatment reaches: a model's, or a terrain's relief.
bool hasHeightMaps(const scene::Scene& scene) {
    return std::any_of(scene.entities.begin(), scene.entities.end(),
                       [](const scene::Entity& e) { return e.material.heightTexture.valid() && e.material.heightDepth > 0.0f; }) ||
           std::any_of(scene.materialPrograms.begin(), scene.materialPrograms.end(),
                       [](const scene::MaterialProgram& p) { return p.relief.active() && p.relief.maxDepth() > 0.0f; });
}
} // namespace

bool SceneRenderer::draftCityLightsOn() const {
    return qualitySettings_.cityDraft && draftCityLights_ && !draftCityLightsDisabled(); // ADR-2515
}

namespace {
// ADR-2200: the Draft ceilings on the settings the caller asked for. Only ever lowers a lever; in Full it returns `s`
// unchanged, which is what keeps a Full frame bit-identical.
QualitySettings applyDraftCeilings(const QualitySettings& s, DraftTreatment shadows, DraftTreatment volume,
                                   DraftTreatment motionBlurDof, DraftTreatment volumetricLight,
                                   DraftTreatment clouds, DraftTreatment city, DraftTreatment heightMaps) {
    QualitySettings q = s;
    if (heightMaps == DraftTreatment::Reduced) { // ADR-3150: fewer steps, no self-shadowing (0 stays 0: flat stays flat)
        q.parallaxSteps = std::min(q.parallaxSteps, 8u);
        q.parallaxShadowSteps = 0;
        q.reliefSteps = std::min(q.reliefSteps, 4u);
        q.reliefShadowSteps = 0;
    }
    q.cityDraft = q.cityDraft || city == DraftTreatment::Reduced; // ADR-2421
    if (shadows == DraftTreatment::Reduced) {
        q.cascadeCount = std::min(q.cascadeCount, 1u);
        q.cascadeCeiling = 1; // a scene that asks for more does not get them in Draft (ADR-3376)
        q.shadowResolution = std::min(q.shadowResolution, 1024u);
        q.softShadows = false;
        q.shadowPcfTaps = std::min(q.shadowPcfTaps, 6u);
        q.pcssBlockerTaps = std::min(q.pcssBlockerTaps, 6u);
    }
    if (volume == DraftTreatment::Reduced) {
        q.volumeResolutionScale = std::min(q.volumeResolutionScale, 0.25f);
        q.volumeStepScale = std::min(q.volumeStepScale, 0.5f);
    }
    if (volumetricLight == DraftTreatment::Reduced) { // the Preview tier's grid (ADR-2213)
        q.volumetricLightTile = std::max(q.volumetricLightTile, 24.0f);
        q.volumetricLightSlices = std::min(q.volumetricLightSlices, 32u);
        q.volumetricLightSubsamples = std::min(q.volumetricLightSubsamples, 1u);
        q.volumetricLightLocalLights = std::min(q.volumetricLightLocalLights, 4u);
    }
    if (clouds == DraftTreatment::Reduced) { // the live ladder's cheap cloud arms (ADR-2134), all four
        q.cloudResolutionScale = std::min(q.cloudResolutionScale, 0.6f);
        q.cloudStepScale = std::min(q.cloudStepScale, 0.5f);
        q.cloudLightStepScale = std::min(q.cloudLightStepScale, 0.5f);
        q.cloudErosionOctaves = std::min(q.cloudErosionOctaves, 2u);
        q.cloudAmortize = true; // ADR-2380: and amortised -- a quarter of the pixels, no march while nothing changed
    }
    if (motionBlurDof == DraftTreatment::Hidden) {
        q.motionBlur = false;
        q.depthOfField = false;
    }
    return q;
}
} // namespace

std::vector<DraftDeclaration> SceneRenderer::draftDeclarations() const {
    std::vector<DraftDeclaration> out;
    for (const EnvironmentRenderer* env : environments_) {
        out.push_back(env->draftDeclaration());
    }
    out.push_back(VolumeRenderer::draftDeclaration());
    out.push_back(VolumetricLightRenderer::draftDeclaration());
    out.push_back(ShadowRenderer::draftDeclaration());
    out.push_back(PostProcessor::motionBlurDofDraftDeclaration());
    out.push_back(SkinningRenderer::draftDeclaration());
    out.push_back(ProceduralRenderer::draftDeclaration());
    out.push_back(particlesDraftDeclaration());
    out.push_back(waterDraftDeclaration());
    out.push_back(heightMapsDraftDeclaration());
    out.push_back(atmosphericsDraftDeclaration());
    return out;
}

DraftTreatment SceneRenderer::draftTreatment(std::string_view feature) const {
    if (draft_.mode == ViewMode::Full && draft_.hidden.empty()) {
        return DraftTreatment::Full;
    }
    for (const DraftDeclaration& d : draftDeclarations()) {
        if (d.feature == feature) {
            return resolveDraftTreatment(d, draft_);
        }
    }
    return DraftTreatment::Full;
}

std::vector<std::string> SceneRenderer::setDraft(const DraftRequest& request) {
    std::vector<std::string> ignored;
    const std::vector<DraftDeclaration> decls = draftDeclarations();
    for (const auto& [feature, t] : request.overrides) {
        const auto it = std::find_if(decls.begin(), decls.end(), [&](const DraftDeclaration& d) { return d.feature == feature; });
        if (it == decls.end()) {
            ignored.push_back(fmt::format("{}: no heavy feature has this id", feature));
        } else if (!it->supports(t)) {
            ignored.push_back(fmt::format("{}: '{}' is not a treatment it implements", feature, draftTreatmentName(t)));
        }
    }
    for (const std::string& feature : request.hidden) {
        const auto it = std::find_if(decls.begin(), decls.end(), [&](const DraftDeclaration& d) { return d.feature == feature; });
        if (it == decls.end()) {
            ignored.push_back(fmt::format("{}: no heavy feature has this id", feature));
        } else if (!it->supports(DraftTreatment::Hidden)) {
            ignored.push_back(fmt::format("{}: it cannot be hidden", feature));
        }
    }
    const bool changed = !(request == draft_);
    draft_ = request;
    for (EnvironmentRenderer* env : environments_) {
        env->setDraftTreatment(resolveDraftTreatment(env->draftDeclaration(), draft_));
    }
    setQualitySettings(requestedQuality_);
    if (changed) {
        resetScreenHistory(); // the addendum's accepted cost: a switch restarts the screen-space history
    }
    return ignored;
}

std::vector<std::string> SceneRenderer::hiddenLayers() const {
    std::vector<std::string> out;
    for (const DraftDeclaration& d : draftDeclarations()) {
        if (d.supports(DraftTreatment::Hidden) && resolveDraftTreatment(d, draft_) == DraftTreatment::Hidden &&
            std::find(draft_.hidden.begin(), draft_.hidden.end(), d.feature) != draft_.hidden.end()) {
            out.emplace_back(d.feature);
        }
    }
    return out;
}

std::vector<std::string> SceneRenderer::draftPresent(const scene::Scene& scene) const {
    std::vector<std::string> out;
    for (const EnvironmentRenderer* env : environments_) {
        if (env->wants(scene)) {
            out.emplace_back(env->draftDeclaration().feature);
        }
    }
    if (VolumeRenderer::enabled(scene)) {
        out.emplace_back("volume");
    }
    if (VolumetricLightRenderer::active(scene)) {
        out.emplace_back("volumetricLight");
    }
    if (std::any_of(scene.lights.begin(), scene.lights.end(),
                    [](const scene::PunctualLight& l) { return l.castsShadow; })) {
        out.emplace_back("shadows");
    }
    if (postOf(scene).motionBlurAmount > 1e-4f || postOf(scene).dofEnabled) {
        out.emplace_back("motionBlurDof");
    }
    if (!scene.rigs.empty()) {
        out.emplace_back("crowd");
    }
    if (!scene.procedurals.empty()) {
        out.emplace_back("city");
    }
    if (!scene.particles.empty()) {
        out.emplace_back("particles");
    }
    if (!scene.waters.empty()) {
        out.emplace_back("water");
    }
    if (hasHeightMaps(scene)) {
        out.emplace_back("heightMaps"); // ADR-3150
    }
    if (scene.atmospherics.any()) {
        out.emplace_back("atmospherics");
    }
    return out;
}

std::vector<DraftFeatureState> SceneRenderer::draftState(const scene::Scene& scene) const {
    std::vector<DraftFeatureState> out;
    if (draft_.mode == ViewMode::Full) {
        return out;
    }
    const auto row = [&](const DraftDeclaration& d, std::string detail) {
        const DraftTreatment t = resolveDraftTreatment(d, draft_);
        if (t != DraftTreatment::Full) {
            out.push_back({.feature = std::string(d.feature),
                           .label = std::string(d.label),
                           .treatment = t,
                           .standIn = t == DraftTreatment::StandIn ? std::string(d.standIn) : std::string(),
                           .detail = std::move(detail)});
        }
    };
    for (const EnvironmentRenderer* env : environments_) {
        if (env->wants(scene)) {
            row(env->draftDeclaration(), "");
        }
    }
    row(VolumeRenderer::draftDeclaration(), "quarter resolution, half the steps");
    if (VolumetricLightRenderer::active(scene)) {
        row(VolumetricLightRenderer::draftDeclaration(), "preview grid");
    }
    row(ShadowRenderer::draftDeclaration(), "1 cascade, 1024, plain filtering");
    row(PostProcessor::motionBlurDofDraftDeclaration(), "");
    if (!scene.rigs.empty()) {
        row(SkinningRenderer::draftDeclaration(), "the crowd casts no shadow, is posed less often and is hidden far away");
    }
    if (!scene.procedurals.empty()) {
        row(ProceduralRenderer::draftDeclaration(), "simplified by distance, nothing drawn out of view");
    }
    if (hasHeightMaps(scene)) {
        row(heightMapsDraftDeclaration(), "fewer steps, no self-shadowing");
    }
    // A Reduced or StandIn row says what it is; "hidden" needs no detail. The details above describe Reduced.
    for (DraftFeatureState& st : out) {
        if (st.treatment != DraftTreatment::Reduced) {
            st.detail.clear();
        }
    }
    return out;
}

void SceneRenderer::setQualitySettings(const QualitySettings& requested) {
    requestedQuality_ = requested;
    const QualitySettings settings =
        draft_.mode == ViewMode::Full && draft_.hidden.empty()
            ? requested
            : applyDraftCeilings(requested, draftTreatment("shadows"), draftTreatment("volume"),
                                 draftTreatment("motionBlurDof"), draftTreatment("volumetricLight"),
                                 draftTreatment("clouds"), draftTreatment("city"), draftTreatment("heightMaps"));
    const float before = qualitySettings_.renderScale;
    qualitySettings_ = settings;
    // Only when it actually moved, and only when there is something to re-size. `resize()` is
    // idempotent for an unchanged extent, but it is not free -- it reallocates the HDR target and
    // every auxiliary target and throws away the screen-space history -- so it must not run on
    // every per-frame settings assignment.
    if (before != settings.renderScale && hdr_.valid() && outputWidth_ > 0 && outputHeight_ > 0) {
        if (auto r = resize(outputWidth_, outputHeight_); !r) {
            log::error("render scale {:.2f}: {}", static_cast<double>(settings.renderScale),
                       r.error().message);
        }
    }
    // ADR-919: the tier's texture filtering. The material groups hold the samplers they were made
    // with, so they are dropped with the samplers; the next frame rebuilds both on first use.
    const std::uint32_t previousAnisotropy = samplers_->maxAnisotropy();
    if (samplers_->setMaxAnisotropy(settings.textureAnisotropy)) {
        materialBindGroups_.clear();
        log::info("texture filtering at {}x anisotropy ({}; it was {}x)", samplers_->maxAnisotropy(),
                  samplers_->maxAnisotropy() > 8 ? "the tier's floor raised it" : "the tier's setting",
                  previousAnisotropy);
    }
}

// ---- history, IBL and shader reload -------------------------------------------------------------

void SceneRenderer::resetTemporalHistory() {
    resetScreenHistory();
    // The particle pools are temporal history too, and they were the one kind this call did not
    // reset. A pool carries alive lists, emit carry and trail rings across frames, so a renderer
    // that had played forty frames and then seeked back to half a second did not agree with a fresh
    // one -- 63 channels of a hundred thousand, which is the size of difference that reads as noise
    // and is not. `ParticleRenderer::resetAll` has said in its own comment since it was written that
    // it is "used on seek/offline restarts"; nothing was calling it except the scene-pointer change,
    // so a seek that kept the same scene kept the simulation.
    //
    // It is HERE and not in `resetScreenHistory()` deliberately. A seek restarts the world's clock
    // and the pools are the world's state at that clock; a resize changes how many pixels the world
    // is drawn into and is not a world event at all.
    if (particles_ != nullptr) {
        particles_->resetAll();
    }
    // ADR-1114: the simulated grids are world state too, and this call never reached them. A seek
    // forwards left a grid lagging by the whole gap and paying it back at `maxSubSteps` a frame; a
    // seek backwards reset it and granted 240 steps. Now the next frame runs the whole backlog.
    if (astral_ != nullptr) {
        astral_->markDiscontinuity(); // ADR-1221: its particles are world state too
    }
    if (simulation_ != nullptr) {
        simulation_->markDiscontinuity();
    }
    // Forgetting which scene was last rendered belongs here for the same reason. `render()` reads
    // it as "has the scene been swapped under me", and answering yes makes the next frame call
    // this function again -- which is idempotent, and is how an external `resetTemporalHistory()`
    // on a seek is meant to work. Clearing it from the *screen* reset was the whole defect: a
    // resize left it null, the next frame concluded the scene had been swapped, and reset the
    // particle pools by that route instead of directly. The probe in
    // `test_particle_determinism_gpu.cpp` still read 101 alive out of 2,912 after the direct call
    // had been removed, which is the only reason this line was found.
    temporalScene_ = nullptr;
}

void SceneRenderer::resetScreenHistory() {
    havePrevViewProj_ = false;
    prevModels_.clear();
    prevModelsNext_.clear();
    previousRenderTime_ = -std::numeric_limits<double>::infinity();
    if (ao_ != nullptr) {
        ao_->resetHistory();
    }
    // ADR-410: the temporal ring is history in exactly the sense this function means. It rides the
    // existing hook rather than a second one, so a seek, a cut, a resize and a scene swap all
    // invalidate it without anyone having to remember a new call.
    if (temporal_ != nullptr) {
        temporal_->reset();
    }
}

void SceneRenderer::ensureTonemapBindGroup() {
    if (tonemapBindGroup_ && tonemapBoundView_.Get() == hdr_.colorView().Get()) {
        return;
    }
    std::array<wgpu::BindGroupEntry, 3> entries{};
    entries[0].binding = 0;
    entries[0].textureView = hdr_.colorView();
    entries[1].binding = 1;
    entries[1].buffer = tonemapUniforms_;
    entries[1].size = sizeof(TonemapUniforms);
    entries[2].binding = 2;
    entries[2].sampler = tonemapSampler_;
    wgpu::BindGroupDescriptor desc{};
    desc.label = "tonemap-bind-group";
    desc.layout = tonemapLayout_;
    desc.entryCount = entries.size();
    desc.entries = entries.data();
    tonemapBindGroup_ = context_.device().CreateBindGroup(&desc);
    tonemapBoundView_ = hdr_.colorView();
}

void SceneRenderer::setIbl(const IblResources& ibl) {
    ibl_ = ibl;
    rebuildIblBindGroup();
}

void SceneRenderer::rebuildIblBindGroup() {
    std::array<wgpu::BindGroupEntry, 6> entries{};
    entries[0].binding = 0;
    entries[0].sampler = iblSampler_;
    entries[1].binding = 1;
    entries[1].textureView = ibl_.valid ? ibl_.irradiance : blackCubeView_;
    entries[2].binding = 2;
    entries[2].textureView = ibl_.valid ? ibl_.prefiltered : blackCubeView_;
    entries[3].binding = 3;
    entries[3].textureView = ibl_.valid ? ibl_.brdfLut : blackLut_.view;
    // A procedural sky has no map, so the slot takes the 1x1 placeholder; skyExtra.x tells the
    // shader which of the two to read (ADR-049).
    entries[4].binding = 4;
    entries[4].textureView = (ibl_.valid && ibl_.background) ? ibl_.background : blackLut_.view;
    entries[5].binding = 5;
    entries[5].sampler = skySampler_;
    wgpu::BindGroupDescriptor desc{};
    desc.label = "ibl-bind-group";
    desc.layout = iblLayout_;
    desc.entryCount = entries.size();
    desc.entries = entries.data();
    iblBindGroup_ = context_.device().CreateBindGroup(&desc);
    iblEntries_ = entries; // ADR-1820: the SSR's group 3 extends these
}

Result<void> SceneRenderer::reloadEngineShaders() {
    Result<void> first{};
    auto keep = [&](const char* what, Result<void> r) {
        if (!r && first) {
            first = std::unexpected(Error{std::string(what) + ": " + r.error().message});
        }
    };
    if (auto pbr = shaders_.load("pbr.wgsl")) {
        auto a = createLitPipeline(*pbr, LitVariant::OpaqueCull);
        auto b = createLitPipeline(*pbr, LitVariant::OpaqueNoCull);
        auto c = createLitPipeline(*pbr, LitVariant::Blend);
        if (a && b && c) {
            litOpaqueCull_ = *a;
            litOpaqueNoCull_ = *b;
            litBlend_ = *c;
            pbrModule_ = *pbr;
            litTexturedOpaqueCull_ = nullptr; // ADR-1642: rebuilt from the reloaded module on next need
            litTexturedOpaqueNoCull_ = nullptr;
            litTexturedBlend_ = nullptr;
            litTexturedFailed_ = false;
            entityRefractCull_ = nullptr; // ADR-1819: rebuilt from the reloaded module on next need
            entityRefractNoCull_ = nullptr;
            entityRefractDepth_ = nullptr;
            entityRefractDepthCull_ = nullptr;
            entityRefractFailed_ = false;
            entityRefractBuilding_ = {};
            entitySsrBuilding_ = {};
            entitySsrCull_ = nullptr; // ADR-1820
            entitySsrNoCull_ = nullptr;
            entitySsrFailed_ = false;
            sdfs_->setMeshPipelines(litOpaqueCull_, litOpaqueNoCull_);
            if (entityMaterials_) {
                entityMaterials_->reset(); // ADR-1812: rebuilt from the reloaded source on the next frame
            }
            if (surfaceShaders_) {
                surfaceShaders_->reset(); // ADR-3345
            }
        } else {
            keep("pbr.wgsl", std::unexpected((!a ? a : !b ? b : c).error()));
        }
    } else {
        keep("pbr.wgsl", std::unexpected(pbr.error()));
    }
    keep("pbr_skinned.wgsl", skinning_->reload()); // ADR-086
    if (auto grid = shaders_.load("grid.wgsl")) {
        if (auto g = createGridPipeline(*grid)) {
            gridPipeline_ = *g;
        } else {
            keep("grid.wgsl", std::unexpected(g.error()));
        }
    } else {
        keep("grid.wgsl", std::unexpected(grid.error()));
    }
    if (auto sky = shaders_.load("skybox.wgsl")) {
        if (auto sp = createSkyboxPipeline(*sky)) {
            skyboxPipeline_ = *sp;
        } else {
            keep("skybox.wgsl", std::unexpected(sp.error()));
        }
    } else {
        keep("skybox.wgsl", std::unexpected(sky.error()));
    }
    if (auto atmosphere = shaders_.load("atmosphere.wgsl")) {
        if (auto ap = createAtmospherePipeline(*atmosphere)) {
            atmospherePipeline_ = *ap;
        } else {
            keep("atmosphere.wgsl", std::unexpected(ap.error()));
        }
    } else {
        keep("atmosphere.wgsl", std::unexpected(atmosphere.error()));
    }
    if (auto fogSky = shaders_.load("fog_sky.wgsl")) {
        if (auto fp = createFogSkyPipeline(*fogSky)) {
            fogSkyPipeline_ = *fp;
        } else {
            keep("fog_sky.wgsl", std::unexpected(fp.error()));
        }
    } else {
        keep("fog_sky.wgsl", std::unexpected(fogSky.error()));
    }
    if (auto tonemap = shaders_.load("tonemap.wgsl")) {
        tonemapModule_ = *tonemap;
        tonemapPipelines_.clear();
    } else {
        keep("tonemap.wgsl", std::unexpected(tonemap.error()));
    }
    if (auto r = particles_->reload(); !r) {
        keep("particles.wgsl", r);
    }
    if (auto r = procedurals_->reload(); !r) {
        keep("procedural.wgsl", r);
    }
    if (auto r = sdfs_->reload(); !r) {
        keep("sdf_raymarch.wgsl", r);
    }
    if (auto r = volumes_->reload(); !r) {
        keep("volume.wgsl", r);
    }
    if (auto r = volumetricLight_->reload(); !r) {
        keep("volumetric_light.wgsl", r);
    }
    if (auto r = simulation_->reload(); !r) {
        keep("simulate.wgsl", r);
    }
    if (auto r = postProcessor_->reload(); !r) {
        keep("post.wgsl", r);
    }
    if (auto r = closeCasters_->reload(); !r) {
        keep("shadow_mask.wgsl", r);
    }
    if (auto r = shadowMask_->reload(); !r) {
        keep("shadow_mask.wgsl", r);
    }
    if (auto r = water_->reload(shaders_); !r) {
        keep("water.wgsl", r);
    }
    if (auto r = distortion_->reload(); !r) {
        keep("distortion.wgsl", r);
    }
    if (auto r = ribbons_->reload(shaders_); !r) {
        keep("ribbon.wgsl", r);
    }
    if (auto r = contactMap_->reload(shaders_); !r) {
        keep("contact_map.wgsl", r);
    }
    if (auto r = contactAnswers_->reload(shaders_); !r) {
        keep("contact_glow.wgsl, contact_burst.wgsl", r);
    }
    if (auto r = contactMarks_->reload(shaders_); !r) {
        keep("contact_marks.wgsl", r);
    }
    if (auto r = meshWire_->reload(shaders_); !r) {
        keep("mesh_wire.wgsl", r);
    }
    for (EnvironmentRenderer* env : environments_) {
        if (auto r = env->reload(shaders_); !r) {
            keep(std::string(env->name()).c_str(), r);
        }
    }
    if (auto r = shells_->reload(shaders_); !r) {
        keep("shell.wgsl", r);
    }
    ++engineReloads_;
    if (first) {
        log::info("engine shaders reloaded");
    } else {
        log::error("engine shader reload kept previous pipelines: {}", first.error().message);
    }
    return first;
}

// ---- per-frame inputs: spectrum, post targets, tonemap ------------------------------------------

void SceneRenderer::updateSpectrum(const analysis::AnalysisFrame* frame) {
    if (frame == nullptr || frame->spectrum.empty()) {
        return;
    }
    const std::size_t bins = frame->spectrum.size();
    if (!spectrum_.valid() || spectrumBins_ != bins) {
        wgpu::TextureDescriptor desc{};
        desc.label = "audio-spectrum";
        desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {static_cast<std::uint32_t>(bins), 1, 1};
        desc.format = wgpu::TextureFormat::RGBA16Float;
        spectrum_.texture = context_.device().CreateTexture(&desc);
        spectrum_.view = spectrum_.texture.CreateView();
        spectrum_.width = static_cast<std::uint32_t>(bins);
        spectrum_.height = 1;
        spectrum_.format = desc.format;
        spectrumBins_ = bins;
        spectrumStaging_.resize(bins * 4);
    }
    for (std::size_t i = 0; i < bins; ++i) {
        spectrumStaging_[i * 4 + 0] = gpu::floatToHalf(frame->spectrum[i]);
        spectrumStaging_[i * 4 + 1] = gpu::floatToHalf(i < frame->magnitude.size() ? frame->magnitude[i] : 0.0f);
        spectrumStaging_[i * 4 + 2] = gpu::floatToHalf(0.0f);
        spectrumStaging_[i * 4 + 3] = gpu::floatToHalf(1.0f);
    }
    wgpu::TexelCopyTextureInfo dst{};
    dst.texture = spectrum_.texture;
    wgpu::TexelCopyBufferLayout layout{};
    layout.bytesPerRow = static_cast<std::uint32_t>(bins * 8);
    layout.rowsPerImage = 1;
    wgpu::Extent3D extent{static_cast<std::uint32_t>(bins), 1, 1};
    context_.queue().WriteTexture(&dst, spectrumStaging_.data(), spectrumStaging_.size() * 2, &layout, &extent);
}

void SceneRenderer::updateWaveform(const audio::WaveformWindow* window) {
    constexpr std::size_t kSamples = audio::WaveformWindow::kSamples;
    if (!waveform_.valid()) {
        wgpu::TextureDescriptor desc{};
        desc.label = "audio-waveform";
        desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {static_cast<std::uint32_t>(kSamples), 1, 1};
        desc.format = wgpu::TextureFormat::RGBA16Float;
        waveform_.texture = context_.device().CreateTexture(&desc);
        waveform_.view = waveform_.texture.CreateView();
        waveform_.width = static_cast<std::uint32_t>(kSamples);
        waveform_.height = 1;
        waveform_.format = desc.format;
        waveformStaging_.resize(kSamples * 4);
    }
    const std::uint16_t one = gpu::floatToHalf(1.0f);
    for (std::size_t i = 0; i < kSamples; ++i) {
        waveformStaging_[i * 4 + 0] = gpu::floatToHalf(window != nullptr ? window->left[i] : 0.0f);
        waveformStaging_[i * 4 + 1] = gpu::floatToHalf(window != nullptr ? window->right[i] : 0.0f);
        waveformStaging_[i * 4 + 2] = gpu::floatToHalf(window != nullptr ? window->mono[i] : 0.0f);
        waveformStaging_[i * 4 + 3] = one;
    }
    wgpu::TexelCopyTextureInfo dst{};
    dst.texture = waveform_.texture;
    wgpu::TexelCopyBufferLayout layout{};
    layout.bytesPerRow = static_cast<std::uint32_t>(kSamples * 8);
    layout.rowsPerImage = 1;
    wgpu::Extent3D extent{static_cast<std::uint32_t>(kSamples), 1, 1};
    context_.queue().WriteTexture(&dst, waveformStaging_.data(), waveformStaging_.size() * 2, &layout, &extent);
}

Result<void> SceneRenderer::ensurePostTargets(std::uint32_t width, std::uint32_t height) {
    for (auto& t : post_) {
        if (t.valid() && t.width() == width && t.height() == height) {
            continue;
        }
        gpu::RenderTargetDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.colorFormat = kHdrFormat;
        desc.depthFormat = wgpu::TextureFormat::Undefined;
        desc.extraColorUsage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
        desc.label = "post-target";
        auto made = gpu::RenderTarget::create(context_, desc);
        if (!made) {
            return std::unexpected(made.error());
        }
        t = std::move(*made);
    }
    return {};
}

wgpu::BindGroup SceneRenderer::tonemapBindGroupFor(const wgpu::TextureView& view) {
    auto it = tonemapGroups_.find(view.Get());
    if (it != tonemapGroups_.end()) {
        return it->second;
    }
    std::array<wgpu::BindGroupEntry, 3> entries{};
    entries[0].binding = 0;
    entries[0].textureView = view;
    entries[1].binding = 1;
    entries[1].buffer = tonemapUniforms_;
    entries[1].size = sizeof(TonemapUniforms);
    entries[2].binding = 2;
    entries[2].sampler = tonemapSampler_;
    wgpu::BindGroupDescriptor desc{};
    desc.label = "tonemap-bind-group";
    desc.layout = tonemapLayout_;
    desc.entryCount = entries.size();
    desc.entries = entries.data();
    wgpu::BindGroup group = context_.device().CreateBindGroup(&desc);
    tonemapGroups_[view.Get()] = group;
    return group;
}

// ---- uploads and per-material state -------------------------------------------------------------
//
// From here on is per-frame work.

void SceneRenderer::uploadMeshes(const scene::Scene& scene) {
    // Address, identity and version, all three. The address alone is not an identity: a scene
    // destroyed and another built in its place lands at the same one, and every fresh Scene starts
    // its meshVersion at the same value -- so a new world with the same number of meshes was drawn
    // with the old world's geometry until something happened to bump the counter.
    if (&scene == meshScene_ && scene.identity == meshIdentity_ && scene.meshVersion == meshVersion_ &&
        meshes_.size() == scene.meshes.size()) {
        return;
    }
    // TEMPORARY (ui-responsiveness phase 2): this early-out was not taken, so every mesh in the
    // scene is about to be destroyed and re-created -- all of them, not the ones that changed.
    const probe2::Add probeUpload(probe2::frame().meshUploadMs);
    ++probe2::frame().meshUploadPasses;
    probe2::frame().meshesUploaded += scene.meshes.size();
    meshes_.clear();
    mirroredIndices_.clear(); // ADR-3365: keyed by the meshes about to go
    meshes_.reserve(scene.meshes.size());
    meshWire_->invalidate(); // ADR-1862: its bind groups name the buffers about to go
    // ADR-351. Rebuilt with the meshes and from the same version, because a chain is geometry and
    // a chain left behind by a scene that has been re-flattened is the derived-copy defect this
    // engine has found nine of.
    meshLods_.assign(scene.meshes.size(), GpuMeshLod{});
    anyMeshLod_ = false;
    representation_.reset();
    for (std::size_t i = 0; i < scene.meshes.size(); ++i) {
        const auto& mesh = scene.meshes[i];
        GpuMesh gpuMesh;
        if (!mesh.valid()) {
            log::warn("mesh {} is invalid and will not be drawn", i);
            meshes_.push_back(std::move(gpuMesh));
            continue;
        }
        wgpu::BufferDescriptor vdesc{};
        vdesc.label = "mesh-vertices";
        vdesc.size = mesh.vertices.size() * sizeof(scene::Vertex);
        // ADR-1862: Storage too, so the mesh wire reads a mesh's triangles where the lit pass does (no copy).
        vdesc.usage = wgpu::BufferUsage::Vertex | wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        gpuMesh.vertices = context_.device().CreateBuffer(&vdesc);
        gpu::writeBuffer(context_.queue(), gpuMesh.vertices, 0, mesh.vertices.data(), vdesc.size);
        wgpu::BufferDescriptor idesc{};
        idesc.label = "mesh-indices";
        idesc.size = mesh.indices.size() * sizeof(std::uint32_t);
        idesc.usage = wgpu::BufferUsage::Index | wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        gpuMesh.indices = context_.device().CreateBuffer(&idesc);
        gpu::writeBuffer(context_.queue(), gpuMesh.indices, 0, mesh.indices.data(), idesc.size);
        gpuMesh.indexCount = static_cast<std::uint32_t>(mesh.indices.size());
        if (mesh.skinned()) { // ADR-086
            wgpu::BufferDescriptor sdesc{};
            sdesc.label = "mesh-skin";
            sdesc.size = mesh.skin.size() * sizeof(scene::SkinInfluence);
            sdesc.usage = wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst;
            gpuMesh.skin = context_.device().CreateBuffer(&sdesc);
            gpu::writeBuffer(context_.queue(), gpuMesh.skin, 0, mesh.skin.data(), sdesc.size);
        }
        meshes_.push_back(std::move(gpuMesh));
    }
    // The rungs. Uploaded exactly the way LOD0 was, which is the point of holding them as MeshData:
    // there is one upload path and one GpuMesh, so a rung cannot be drawn through a path the source
    // mesh has never been through.
    for (const scene::MeshLodChain& chain : scene.meshLods) {
        if (chain.base >= meshLods_.size() || chain.levels.empty()) {
            continue;
        }
        GpuMeshLod& out = meshLods_[chain.base];
        out.hysteresis = chain.hysteresis;
        out.maxScreenError = chain.maxScreenError;
        // Rung 0 is the source, so the selector's level index and this array agree without an
        // off-by-one anywhere: `levels[n - 1]` is what rung n draws.
        out.rungs.push_back(LodRung{
            .surfaceArea = chain.sourceSurfaceArea, .triangles = chain.sourceTriangles, .error = 0.0f});
        for (std::size_t l = 0; l < chain.levels.size(); ++l) {
            const scene::MeshLodLevel& level = chain.levels[l];
            if (!level.mesh.valid() || level.mesh.indices.empty()) {
                continue;
            }
            GpuMesh rung;
            rung.sourceLevel = static_cast<int>(l);
            wgpu::BufferDescriptor vdesc{};
            vdesc.label = "mesh-lod-vertices";
            vdesc.size = level.mesh.vertices.size() * sizeof(scene::Vertex);
            vdesc.usage = wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst;
            rung.vertices = context_.device().CreateBuffer(&vdesc);
            gpu::writeBuffer(context_.queue(), rung.vertices, 0, level.mesh.vertices.data(), vdesc.size);
            wgpu::BufferDescriptor idesc{};
            idesc.label = "mesh-lod-indices";
            idesc.size = level.mesh.indices.size() * sizeof(std::uint32_t);
            idesc.usage = wgpu::BufferUsage::Index | wgpu::BufferUsage::CopyDst;
            rung.indices = context_.device().CreateBuffer(&idesc);
            gpu::writeBuffer(context_.queue(), rung.indices, 0, level.mesh.indices.data(), idesc.size);
            rung.indexCount = static_cast<std::uint32_t>(level.mesh.indices.size());
            out.levels.push_back(std::move(rung));
            out.rungs.push_back(LodRung{
                .surfaceArea = level.surfaceArea, .triangles = level.triangles, .error = level.error});
        }
        if (out.levels.empty()) {
            out.rungs.clear();
        } else {
            anyMeshLod_ = true;
        }
    }
    meshScene_ = &scene;
    meshIdentity_ = scene.identity;
    meshVersion_ = scene.meshVersion;
}

const wgpu::Buffer& SceneRenderer::mirroredIndices(const scene::Scene& scene, std::uint32_t mesh,
                                                   const GpuMesh& geometry) {
    if (const auto it = mirroredIndices_.find(&geometry); it != mirroredIndices_.end()) {
        return it->second;
    }
    const std::vector<std::uint32_t>* source = geometry.sourceLevel < 0 ? &scene.meshes[mesh].indices : nullptr;
    if (source == nullptr) {
        for (const scene::MeshLodChain& chain : scene.meshLods) {
            if (chain.base == mesh && static_cast<std::size_t>(geometry.sourceLevel) < chain.levels.size()) {
                source = &chain.levels[static_cast<std::size_t>(geometry.sourceLevel)].mesh.indices;
            }
        }
    }
    if (source == nullptr || source->size() != geometry.indexCount) {
        return geometry.indices;
    }
    const std::vector<std::uint32_t> wound = mirroredWinding(*source);
    wgpu::BufferDescriptor desc{};
    desc.label = "mesh-indices-mirrored";
    desc.size = wound.size() * sizeof(std::uint32_t);
    desc.usage = wgpu::BufferUsage::Index | wgpu::BufferUsage::CopyDst;
    wgpu::Buffer buffer = context_.device().CreateBuffer(&desc);
    gpu::writeBuffer(context_.queue(), buffer, 0, wound.data(), desc.size);
    return mirroredIndices_.emplace(&geometry, std::move(buffer)).first->second;
}

void SceneRenderer::uploadTerrainHeight(const scene::Scene& scene) {
    // ADR-715. The bake is made once per terrain build and cached on `TerrainProducts`; this is the
    // matching once-per-build upload. A frame whose field is the resident one costs a compare.
    const world::TerrainGround& ground = scene.terrainGround;
    if (!ground.valid()) {
        if (terrainHeight_.valid()) {
            terrainHeight_ = gpu::GpuTexture{};
            terrainHeightHash_ = 0;
            terrainHeightField_ = nullptr;
        }
        return;
    }
    const world::TerrainHeightField& field = *ground.field;
    if (terrainHeight_.valid() && terrainHeightField_ == ground.field.get() && terrainHeightHash_ == field.hash) {
        return;
    }
    const auto& device = context_.device();
    wgpu::TextureDescriptor desc{};
    desc.label = "terrain-height";
    desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
    desc.dimension = wgpu::TextureDimension::e2D;
    desc.size = {field.width, field.depth, 1};
    // ADR-717: two channels -- r = the ground, g = the low-passed basin a pooling layer is measured
    // from. A field without a basin (never baked, only hand-built) repeats the ground in g; its
    // pooling lane is 0 (`TerrainGround::poolingLane`), so nothing reads that channel.
    desc.format = wgpu::TextureFormat::RG32Float;
    gpu::GpuTexture uploaded;
    uploaded.texture = device.CreateTexture(&desc);
    uploaded.view = uploaded.texture.CreateView();
    uploaded.width = field.width;
    uploaded.height = field.depth;
    uploaded.format = desc.format;
    wgpu::TexelCopyTextureInfo destination{};
    destination.texture = uploaded.texture;
    wgpu::TexelCopyBufferLayout layout{};
    layout.bytesPerRow = field.width * 8;
    layout.rowsPerImage = field.depth;
    const wgpu::Extent3D size = {field.width, field.depth, 1};
    std::vector<float> texels(field.heights.size() * 2);
    const bool pooled = field.pooled();
    for (std::size_t k = 0; k < field.heights.size(); ++k) {
        texels[k * 2] = field.heights[k];
        texels[k * 2 + 1] = pooled ? field.basin[k] : field.heights[k];
    }
    context_.queue().WriteTexture(&destination, texels.data(), texels.size() * sizeof(float), &layout, &size);
    terrainHeight_ = std::move(uploaded);
    terrainHeightHash_ = field.hash;
    terrainHeightField_ = ground.field.get();
}

bool SceneRenderer::compressionActive() const {
    return compressionSettings_.enabled && context_.capabilities().textureCompressionAstc;
}

void SceneRenderer::setTextureCompression(const TextureCompressionSettings& settings) {
    if (settings == compressionSettings_) {
        return;
    }
    const bool wasActive = compressionActive();
    compressionSettings_ = settings;
    if (compressionActive() && (!compressor_ || compressor_->quality() != settings.quality)) {
        compressor_ = std::make_unique<assets::TextureCompressor>(
            assets::TextureCompressor::Options{settings.cacheDir, settings.quality, 0});
        compressorGeneration_ = ~0ull;
    }
    if (compressor_) {
        compressor_->setCacheDir(settings.cacheDir);
        compressor_->setEncodingAllowed(settings.encodingAllowed);
    }
    if (wasActive != compressionActive()) {
        // Turned on: every texture is keyed and requested at the next upload. Turned off: back to RGBA8.
        textureVersion_ = ~0ull;
        programTextureVersion_ = ~0ull;
    }
}

TextureCompressionStats SceneRenderer::textureCompressionStats() const {
    TextureCompressionStats s;
    for (std::size_t i = 0; i < textures_.size(); ++i) {
        const gpu::GpuTexture& t = textures_[i];
        if (!t.valid()) {
            continue;
        }
        ++s.materialTextures;
        if (i < textureSlots_.size()) {
            s.eligibleTextures += textureSlots_[i].eligible ? 1u : 0u;
            s.compressedTextures += textureSlots_[i].compressed ? 1u : 0u;
        }
        s.materialTextureBytes += gpu::textureBytes(t.format, t.width, t.height, t.mipLevels);
    }
    for (const gpu::GpuTexture* a : {&programTexturesSrgb_, &programTexturesLinear_}) {
        if (a->valid()) {
            s.materialTextureBytes +=
                gpu::textureBytes(a->format, a->width, a->height, a->mipLevels, a->texture.GetDepthOrArrayLayers());
        }
    }
    s.programArraysCompressed = (programSrgbSlot_.compressed ? 1u : 0u) + (programLinearSlot_.compressed ? 1u : 0u);
    s.pending = compressor_ ? compressor_->stats().pending : 0;
    return s;
}

void SceneRenderer::waitForTextureCompression() {
    if (compressor_) {
        compressor_->waitIdle();
    }
}

void SceneRenderer::retainCompressedKeys() {
    if (!compressor_) {
        return;
    }
    std::vector<Hash128> keep;
    for (const TextureSlot& slot : textureSlots_) {
        if (slot.eligible) {
            keep.push_back(slot.key);
        }
    }
    keep.insert(keep.end(), programSrgbSlot_.keys.begin(), programSrgbSlot_.keys.end());
    keep.insert(keep.end(), programLinearSlot_.keys.begin(), programLinearSlot_.keys.end());
    compressor_->retain(keep);
}

void SceneRenderer::pollCompressedTextures(std::optional<std::chrono::steady_clock::time_point> deadline) {
    if (!compressor_ || !compressionActive()) {
        return;
    }
    const std::uint64_t generation = compressor_->generation();
    if (generation == compressorGeneration_) {
        return;
    }
    compressorGeneration_ = generation;
    bool changed = false;
    for (std::size_t i = 0; i < textureSlots_.size() && i < textures_.size(); ++i) {
        TextureSlot& slot = textureSlots_[i];
        if (!slot.eligible || slot.compressed) {
            continue;
        }
        if (const auto ready = compressor_->find(slot.key)) {
            auto tex = gpu::uploadCompressedTexture(context_, *ready, "material-texture-astc");
            if (tex) {
                textures_[i] = std::move(*tex);
                slot.compressed = true;
                changed = true;
            } else {
                log::warn("compressed texture {} not uploaded: {}", i, tex.error().message);
                slot.eligible = false;
            }
            if (deadline && std::chrono::steady_clock::now() >= *deadline) {
                compressorGeneration_ = ~0ull; // the rest next time
                break;
            }
        }
    }
    const auto swapArray = [&](ProgramArraySlot& slot, gpu::GpuTexture& target, const char* label) {
        if (slot.keys.empty() || slot.compressed) {
            return;
        }
        std::vector<std::shared_ptr<const assets::CompressedTexture>> held;
        std::vector<const assets::CompressedTexture*> layers;
        for (const Hash128& key : slot.keys) {
            auto ready = compressor_->find(key);
            if (!ready) {
                return; // an array swaps whole
            }
            layers.push_back(ready.get());
            held.push_back(std::move(ready));
        }
        auto tex = gpu::uploadCompressedTextureArray(context_, layers, label);
        if (!tex) {
            log::warn("compressed texture array '{}' not uploaded: {}", label, tex.error().message);
            slot.keys.clear();
            return;
        }
        target = std::move(*tex);
        slot.compressed = true;
        changed = true;
    };
    swapArray(programSrgbSlot_, programTexturesSrgb_, "program-textures-srgb-astc");
    swapArray(programLinearSlot_, programTexturesLinear_, "program-textures-linear-astc");
    if (changed) {
        materialBindGroups_.clear(); // the groups hold the RGBA8 views
    }
}

namespace {

std::vector<image::MipSource> mipSources(const scene::Scene& scene) {
    std::vector<image::MipSource> out(scene.textures.size());
    for (std::size_t i = 0; i < out.size(); ++i) {
        const scene::TextureData& data = scene.textures[i];
        if (!data.isHdr() && data.valid()) {
            out[i] = {&data.data, data.width, data.height, data.format == scene::TextureFormat::Rgba8Srgb};
        }
    }
    return out;
}

} // namespace

struct SceneMips {
    std::uint64_t identity = 0;
    std::uint64_t version = 0;
    std::size_t count = 0;
    image::MipPrep prep;
    explicit SceneMips(const scene::Scene& scene)
        : identity(scene.identity), version(scene.textureVersion), count(scene.textures.size()), prep(mipSources(scene)) {}
    [[nodiscard]] bool of(const scene::Scene& scene) const {
        return identity == scene.identity && version == scene.textureVersion && count == scene.textures.size();
    }
};

bool SceneRenderer::texturesUploaded(const scene::Scene& scene) const {
    return &scene == textureScene_ && scene.identity == textureIdentity_ && scene.textureVersion == textureVersion_ &&
           textures_.size() == scene.textures.size();
}

void SceneRenderer::uploadTextures(const scene::Scene& scene) {
    if (texturesUploaded(scene)) {
        pollCompressedTextures();
        return;
    }
    // TEMPORARY (ui-responsiveness phase 2): same shape as the mesh probe above.
    const probe2::Add probeTexUpload(probe2::frame().textureUploadMs);
    probe2::frame().texturesUploaded += scene.textures.size();
    // The chains on several threads, waited for here: nothing is drawn with a texture missing (ADR-3374).
    image::MipPrep mips(mipSources(scene));
    mips.wait();
    beginTextureUpload(scene);
    for (std::size_t i = 0; i < scene.textures.size(); ++i) {
        uploadNextTexture(scene, &mips.chain(i));
        mips.chain(i) = {};
    }
    finishTextureUpload(scene);
}

bool SceneRenderer::prepareTextures(const scene::Scene& scene, std::shared_ptr<SceneMips>& mips,
                                    std::chrono::steady_clock::time_point deadline) {
    if (texturesUploaded(scene)) {
        return true;
    }
    if (!mips || !mips->of(scene)) {
        textureUploadFor_ = nullptr;
        mips = std::make_shared<SceneMips>(scene);
    }
    if (!mips->prep.ready()) {
        return false;
    }
    if (textureUploadFor_ != mips.get() || textureScene_ != nullptr) {
        beginTextureUpload(scene);
        textureUploadFor_ = mips.get();
    }
    while (textures_.size() < scene.textures.size()) {
        uploadNextTexture(scene, &mips->prep.chain(textures_.size()));
        if (textures_.size() < scene.textures.size() && std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
    }
    finishTextureUpload(scene);
    return true;
}

// ADR-3452. One texture at a time: the window's thread copies level 0 (the scene a window shows can be changed or
// replaced at any moment) and uploads; workers do the rest from the copy -- the compression key, and the mip chain
// where an RGBA8 upload needs one.
struct WorldPrep {
    static constexpr std::size_t kCopyPiece = std::size_t{4} << 20;  // of one texture, between two looks at the clock
    static constexpr std::size_t kHeldBytes = std::size_t{256} << 20; // of copies not yet uploaded

    struct Item {
        std::shared_ptr<scene::TextureData> image;
        image::MipPrep::Chain chain;
        Hash128 key;
        assets::TextureRole role = assets::TextureRole::Color;
        std::size_t bytes = 0;
        bool compress = false;
        bool normal = false;
        bool keyed = false;
        bool onDisk = false;
        bool wantChain = false;
        std::atomic<bool> done{false}; // the workers' part is over; until then the item is theirs
    };

    std::uint64_t identity = 0;
    std::uint64_t version = 0;
    std::vector<std::unique_ptr<Item>> items;
    std::size_t next = 0; // the first texture not yet copied
    std::size_t held = 0;
    bool compress = false;
    bool encodesQueued = false; // something here waits on the encoder, not on a cache file
    std::filesystem::path cacheDir;
    assets::CompressionQuality quality = assets::CompressionQuality::Medium;
    WorldPrepStats stats;
    std::thread noise;
    std::atomic<bool> noiseDone{false};

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Item*> queue;
    std::vector<std::thread> workers;
    std::atomic<bool> stop{false};
    std::atomic<bool> waiting{false}; // a viewport is on screen without the world

    WorldPrep(const scene::Scene& scene, bool compressing, const TextureCompressionSettings& settings)
        : identity(scene.identity), version(scene.textureVersion), compress(compressing), cacheDir(settings.cacheDir),
          quality(settings.quality) {
        stats.textures = scene.textures.size();
        items.resize(scene.textures.size());
    }
    ~WorldPrep() {
        {
            const std::lock_guard lock(mutex);
            stop = true;
        }
        wake.notify_all();
        for (std::thread& t : workers) {
            t.join();
        }
        if (noise.joinable()) {
            noise.join();
        }
    }
    [[nodiscard]] bool of(const scene::Scene& scene) const {
        return identity == scene.identity && version == scene.textureVersion && stats.textures == scene.textures.size();
    }
    void submit(Item& item) {
        item.done.store(false, std::memory_order_relaxed);
        {
            const std::lock_guard lock(mutex);
            queue.push_back(&item);
        }
        if (workers.empty()) {
            const unsigned threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);
            for (unsigned i = 0; i < threads; ++i) {
                workers.emplace_back([this] { work(); });
            }
        }
        wake.notify_one();
    }
    void work() {
#ifdef __APPLE__
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0); // behind the window's thread
#endif
        for (;;) {
            Item* item = nullptr;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return stop.load() || !queue.empty(); });
                if (stop) {
                    return;
                }
                item = queue.front();
                queue.pop_front();
            }
            const scene::TextureData& image = *item->image;
            if (item->compress && !item->keyed) {
                item->role = item->normal && image.format != scene::TextureFormat::Rgba8Srgb
                                 ? assets::TextureRole::Normal
                                 : assets::defaultRole(image);
                item->key = assets::compressionKey(image, {item->role, quality});
                std::error_code ec;
                item->onDisk = !cacheDir.empty() &&
                               std::filesystem::exists(assets::compressedTexturePath(cacheDir, item->key), ec);
                item->keyed = true;
            }
            if (item->chain.empty() && (!item->compress || item->wantChain || (waiting.load() && !item->onDisk))) {
                const bool srgb = image.format == scene::TextureFormat::Rgba8Srgb;
                std::uint32_t w = image.width;
                std::uint32_t h = image.height;
                while ((w > 1 || h > 1) && !stop) {
                    const std::uint32_t dw = std::max(1u, w / 2);
                    const std::uint32_t dh = std::max(1u, h / 2);
                    item->chain.push_back(image::downsampleRgba8(
                        item->chain.empty() ? image.data : item->chain.back(), w, h, dw, dh, srgb));
                    w = dw;
                    h = dh;
                }
            }
            item->done.store(true, std::memory_order_release);
        }
    }
};

WorldPrepStats SceneRenderer::worldPrepStats(const WorldPrep& prep) { return prep.stats; }

bool SceneRenderer::prepareWorld(const scene::Scene& scene, std::shared_ptr<WorldPrep>& prep,
                                 std::chrono::steady_clock::time_point deadline, bool waiting) {
    // A `render` or another upload between two calls takes the half-made set away: begun again, whole.
    const bool interrupted = prep && !texturesUploaded(scene) &&
                             (textureUploadFor_ != prep.get() || textureScene_ != nullptr);
    const bool fresh = !prep || !prep->of(scene) || prep->compress != compressionActive() || interrupted;
    if (fresh) {
        textureUploadFor_ = nullptr;
        prep = std::make_shared<WorldPrep>(scene, compressionActive(), compressionSettings_);
    }
    WorldPrep& p = *prep;
    p.waiting.store(waiting);
    // While somebody waits, no encode starts: it would take the cores the mip chains need, and the picture would come
    // later than a first frame brings it. Cache files are still read; the encodes run when this is done.
    const auto allowEncoding = [&](bool allowed) {
        if (compressor_) {
            compressor_->setEncodingAllowed(compressionSettings_.encodingAllowed && allowed);
        }
    };
    allowEncoding(!waiting);
    // The cloud noise is made once a process, on the CPU, by the first frame with clouds: made here, off this thread.
    if (scene.clouds.active() && !p.noise.joinable()) {
        p.noise = std::thread([&p] {
            static_cast<void>(cloudNoiseVolume());
            p.noiseDone.store(true, std::memory_order_release);
        });
    }
    const auto noiseReady = [&] { return !p.noise.joinable() || p.noiseDone.load(std::memory_order_acquire); };
    if (texturesUploaded(scene)) {
        if (noiseReady()) {
            allowEncoding(true);
            return true;
        }
        return false;
    }
    if (fresh) {
        beginTextureUpload(scene);
        textureUploadFor_ = &p;
    }
    const auto spent = [&] { return std::chrono::steady_clock::now() >= deadline; };
    while (textures_.size() < scene.textures.size()) {
        bool moved = false;
        // A piece of the next copy.
        if (p.next < scene.textures.size() && (p.held < WorldPrep::kHeldBytes || p.next == textures_.size())) {
            const scene::TextureData& data = scene.textures[p.next];
            std::unique_ptr<WorldPrep::Item>& item = p.items[p.next];
            if (data.isHdr() || !data.valid()) {
                ++p.next;
            } else {
                if (!item) {
                    item = std::make_unique<WorldPrep::Item>();
                    item->image = std::make_shared<scene::TextureData>();
                    item->image->name = data.name;
                    item->image->width = data.width;
                    item->image->height = data.height;
                    item->image->format = data.format;
                    item->image->data.reserve(data.data.size());
                }
                std::vector<std::uint8_t>& copy = item->image->data;
                const std::size_t piece = std::min(WorldPrep::kCopyPiece, data.data.size() - copy.size());
                const auto from = data.data.begin() + static_cast<std::ptrdiff_t>(copy.size());
                copy.insert(copy.end(), from, from + static_cast<std::ptrdiff_t>(piece));
                if (copy.size() == data.data.size()) {
                    item->bytes = copy.size();
                    item->compress = p.compress && assets::compressible(*item->image);
                    item->normal = p.next < textureIsNormal_.size() && textureIsNormal_[p.next];
                    p.held += item->bytes;
                    p.stats.chainsBuilt += item->compress ? 0 : 1;
                    p.submit(*item);
                    ++p.next;
                }
            }
            moved = true;
        }
        // Ask the compressor for everything keyed so far, so that it works ahead of the upload.
        for (std::size_t i = textures_.size(); i < p.next; ++i) {
            WorldPrep::Item* item = p.items[i].get();
            if (item != nullptr && item->done.load(std::memory_order_acquire) && item->compress &&
                !compressor_->find(item->key) && !compressor_->failed(item->key)) {
                p.encodesQueued = p.encodesQueued || !item->onDisk;
                compressor_->request(item->key, item->image, item->role);
            }
        }
        // The next upload, in order.
        const std::size_t slot = textures_.size();
        if (slot < p.next) {
            WorldPrep::Item* item = p.items[slot].get();
            bool upload = item == nullptr;
            if (item != nullptr && item->done.load(std::memory_order_acquire)) {
                upload = true;
                if (item->compress && !compressor_->find(item->key)) {
                    // No compressed version yet. Nobody waiting: wait for it, so that only it is ever held. Somebody
                    // waiting: wait only for a cache file; for an encode, upload RGBA8 as a first frame does.
                    const bool asRgba = compressor_->failed(item->key) ||
                                        (waiting && (!item->onDisk || p.encodesQueued));
                    upload = asRgba && !item->chain.empty();
                    if (asRgba && item->chain.empty()) {
                        item->wantChain = true;
                        ++p.stats.chainsBuilt;
                        p.submit(*item);
                    }
                }
            }
            if (upload) {
                if (item != nullptr) {
                    const PreparedTexture ready{item->key, item->role, item->image};
                    uploadNextTexture(scene, item->chain.empty() ? nullptr : &item->chain,
                                      item->compress ? &ready : nullptr);
                    p.held -= item->bytes;
                    p.items[slot].reset();
                } else {
                    uploadNextTexture(scene, nullptr);
                }
                const gpu::GpuTexture& made = textures_.back();
                if (made.valid()) {
                    p.stats.bytes += gpu::textureBytes(made.format, made.width, made.height, made.mipLevels);
                }
                p.stats.uploaded = textures_.size();
                moved = true;
            }
        }
        if (textures_.size() < scene.textures.size()) {
            if (spent() || (!moved && !waiting)) {
                return false;
            }
            if (!moved) {
                std::this_thread::sleep_for(std::chrono::microseconds(200)); // on the workers, inside the budget
            }
        }
    }
    finishTextureUpload(scene);
    allowEncoding(true);
    return noiseReady();
}

void SceneRenderer::beginTextureUpload(const scene::Scene& scene) {
    textureScene_ = nullptr; // until it is finished, a `render` starts it again, whole
    textureUploadFor_ = nullptr;
    textures_.clear();
    textures_.reserve(scene.textures.size());
    textureSlots_.assign(scene.textures.size(), TextureSlot{});
    // ADR-3124: a texture any material reads as its normal map is encoded as one (more effort, never sRGB).
    textureIsNormal_.assign(scene.textures.size(), false);
    const bool compress = compressionActive();
    if (compress) {
        const auto mark = [&](const scene::Material& m) {
            if (m.normalTexture.valid() && m.normalTexture.texture < textureIsNormal_.size()) {
                textureIsNormal_[m.normalTexture.texture] = true;
            }
        };
        for (const auto& e : scene.entities) {
            mark(e.material);
        }
        for (const auto& p : scene.procedurals) {
            mark(p.material);
        }
        for (const auto& o : scene.sdfs) {
            mark(o.material);
        }
    }
}

void SceneRenderer::uploadNextTexture(const scene::Scene& scene, const std::vector<std::vector<std::uint8_t>>* chain,
                                      const PreparedTexture* prepared) {
    const std::size_t i = textures_.size();
    const bool compress = compressionActive();
    // Environment maps are consumed by the EnvironmentProcessor, not bound as material textures.
    const scene::TextureData& data = scene.textures[i];
    if (data.isHdr()) {
        textures_.push_back(gpu::GpuTexture{});
        return;
    }
    if (compress && assets::compressible(data)) {
        const assets::TextureRole role = prepared != nullptr ? prepared->role
                                         : textureIsNormal_[i] && data.format != scene::TextureFormat::Rgba8Srgb
                                             ? assets::TextureRole::Normal
                                             : assets::defaultRole(data);
        TextureSlot& slot = textureSlots_[i];
        slot.key = prepared != nullptr ? prepared->key
                                       : assets::compressionKey(data, {role, compressionSettings_.quality});
        slot.eligible = true;
        auto ready = compressor_->find(slot.key);
        if (!ready) {
            ready = compressor_->request(slot.key,
                                         prepared != nullptr ? prepared->image
                                                             : std::make_shared<const scene::TextureData>(data),
                                         role);
        }
        if (ready) {
            if (auto tex = gpu::uploadCompressedTexture(context_, *ready, data.name.c_str())) {
                textures_.push_back(std::move(*tex));
                slot.compressed = true;
                return;
            }
            slot.eligible = false;
        }
    }
    auto tex = gpu::uploadTexture(context_, data, true, chain);
    if (!tex) {
        log::warn("texture {} not uploaded: {}", i, tex.error().message);
        textures_.push_back(gpu::GpuTexture{});
        return;
    }
    textures_.push_back(std::move(*tex));
}

void SceneRenderer::finishTextureUpload(const scene::Scene& scene) {
    materialBindGroups_.clear();
    textureUploadFor_ = nullptr;
    textureScene_ = &scene;
    textureIdentity_ = scene.identity;
    textureVersion_ = scene.textureVersion;
    stats_.textures = static_cast<std::uint32_t>(textures_.size());
    retainCompressedKeys();
}

void SceneRenderer::uploadProgramTextures(const scene::Scene& scene) {
    if (programTexturesSrgb_.valid() && scene.programTextureVersion == programTextureVersion_) {
        pollCompressedTextures();
        return;
    }
    if (!programTextureSampler_) {
        wgpu::SamplerDescriptor sd{};
        sd.label = "program-texture-sampler";
        sd.addressModeU = wgpu::AddressMode::Repeat;
        sd.addressModeV = wgpu::AddressMode::Repeat;
        sd.magFilter = wgpu::FilterMode::Linear;
        sd.minFilter = wgpu::FilterMode::Linear;
        sd.mipmapFilter = wgpu::MipmapFilterMode::Linear;
        programTextureSampler_ = context_.device().CreateSampler(&sd);
    }
    std::vector<const scene::TextureData*> srgb;
    std::vector<const scene::TextureData*> linear;
    std::vector<std::shared_ptr<const scene::TextureData>> srgbImages;
    std::vector<std::shared_ptr<const scene::TextureData>> linearImages;
    programTextureLayers_.clear();
    for (const scene::ProgramTexture& t : scene.programTextures) {
        if (t.image == nullptr || !t.image->valid() || t.image->isHdr()) {
            continue;
        }
        auto& list = t.srgb ? srgb : linear;
        programTextureLayers_[t.key] = static_cast<int>(list.size());
        list.push_back(t.image.get());
        (t.srgb ? srgbImages : linearImages).push_back(t.image);
    }
    auto s = gpu::uploadTextureArray(context_, srgb, true, {255, 255, 255, 255}, "program-textures-srgb");
    auto l = gpu::uploadTextureArray(context_, linear, false, {128, 128, 255, 255}, "program-textures-linear");
    bool uploaded = s && l;
    if (!s || !l) {
        log::warn("program textures not uploaded: {} -- texture ops read color 1 and a flat normal (ADR-1642)",
                  !s ? s.error().message : l.error().message);
        programTextureLayers_.clear();
        s = gpu::uploadTextureArray(context_, {}, true, {255, 255, 255, 255}, "program-textures-srgb");
        l = gpu::uploadTextureArray(context_, {}, false, {128, 128, 255, 255}, "program-textures-linear");
    }
    programTexturesSrgb_ = std::move(*s);
    programTexturesLinear_ = std::move(*l);
    programTextureVersion_ = scene.programTextureVersion;
    materialBindGroups_.clear(); // every group binds the arrays
    // ADR-3124: an array is requested for compression when every layer is compressible and all are one size (an array
    // has one format and one size; the RGBA8 path resamples, the compressed one does not). It swaps in whole.
    programSrgbSlot_ = {};
    programLinearSlot_ = {};
    if (uploaded && compressionActive()) {
        const auto request = [&](const std::vector<std::shared_ptr<const scene::TextureData>>& images, bool isSrgb,
                                 ProgramArraySlot& slot) {
            if (images.empty()) {
                return;
            }
            for (const auto& img : images) {
                if (!assets::compressible(*img) || img->width != images.front()->width ||
                    img->height != images.front()->height ||
                    (img->format == scene::TextureFormat::Rgba8Srgb) != isSrgb) {
                    return;
                }
            }
            for (const auto& img : images) {
                const assets::TextureRole role = assets::defaultRole(*img);
                const Hash128 key = assets::compressionKey(*img, {role, compressionSettings_.quality});
                slot.keys.push_back(key);
                if (!compressor_->find(key)) {
                    compressor_->request(key, img, role);
                }
            }
        };
        request(srgbImages, true, programSrgbSlot_);
        request(linearImages, false, programLinearSlot_);
        compressorGeneration_ = ~0ull; // some may be ready already: the poll below swaps them in
        pollCompressedTextures();
    }
    retainCompressedKeys();
}

const gpu::GpuTexture& SceneRenderer::textureOrDefault(const scene::TextureRef& ref,
                                                        const gpu::GpuTexture& fallback) const {
    if (ref.valid() && ref.texture < textures_.size() && textures_[ref.texture].valid()) {
        return textures_[ref.texture];
    }
    return fallback;
}

// `aabbInsideFrustum` moved to rendering/shadow_math.hpp, where `casterState` needs the same test.
// Two copies of a six-line frustum test in two files is how a diagnostic and the pass it describes
// come to disagree about one entity, which is the whole subject of the Shadow Lab's §37 note.

const wgpu::BindGroup& SceneRenderer::materialBindGroup(const scene::Material& material,
                                                        const SurfaceShaders::Version* surface) {
    // The program slot is part of the key: the same textures with a different program need their
    // own group (it binds a different 16-byte region of the select buffer).
    // ADR-1098: the `noprograms` diagnostic arm draws every program-driven material as its base material, so the live
    // profiler can MEASURE what the programs cost. Part of the key below, so both states keep their own groups.
    const int programSlot = qualitySettings_.materialProgramsOff ? -1 : materialPrograms_->slotOf(material.program);
    std::uint64_t key = materialKey(material) * 31ull + static_cast<std::uint64_t>(programSlot + 1);
    if (surface != nullptr) {
        key = (key ^ (surface->serial + 0x51ull)) * 0x9e3779b97f4a7c15ull; // ADR-3345
    }
    if (auto it = materialBindGroups_.find(key); it != materialBindGroups_.end()) {
        return it->second;
    }
    if (!programTexturesSrgb_.valid()) {
        uploadProgramTextures(scene::Scene{}); // ADR-1642: the 1x1 defaults, before any scene names an image
    }
    std::array<wgpu::BindGroupEntry, 15> entries{};
    entries[0].binding = 0;
    entries[0].sampler = samplers_->get(materialSamplerRef(material));
    entries[1].binding = 1;
    entries[1].textureView = textureOrDefault(material.baseColorTexture, whiteSrgb_).view;
    entries[2].binding = 2;
    entries[2].textureView = textureOrDefault(material.metallicRoughnessTexture, whiteLinear_).view;
    entries[3].binding = 3;
    entries[3].textureView = textureOrDefault(material.normalTexture, flatNormal_).view;
    entries[4].binding = 4;
    entries[4].textureView = textureOrDefault(material.emissiveTexture, whiteSrgb_).view;
    entries[5].binding = 5;
    entries[5].textureView = textureOrDefault(material.occlusionTexture, whiteLinear_).view;
    entries[6].binding = 6;
    entries[6].buffer = materialPrograms_->buffer();
    entries[6].size = MaterialPrograms::kBufferSize;
    entries[7].binding = 7;
    entries[7].buffer = materialPrograms_->selectBuffer();
    entries[7].offset = MaterialPrograms::selectOffset(programSlot);
    entries[7].size = MaterialPrograms::kSelectSize;
    entries[8].binding = 8;
    entries[8].buffer = fields_->buffer();
    entries[8].size = FieldUniforms::kBufferSize;
    entries[9].binding = 9; // ADR-1642
    entries[9].textureView = programTexturesSrgb_.view;
    entries[10].binding = 10;
    entries[10].textureView = programTexturesLinear_.view;
    entries[11].binding = 11;
    entries[11].sampler = programTextureSampler_;
    entries[12].binding = 12; // ADR-3147: white (no relief) when the material has none
    entries[12].textureView = textureOrDefault(material.heightTexture, whiteLinear_).view;
    wgpu::BindGroupDescriptor desc{};
    desc.label = "material-bind-group";
    desc.layout = materialLayout_;
    desc.entryCount = 13;
    if (surface != nullptr) { // ADR-3345
        entries[13].binding = 13;
        entries[13].buffer = surface->std;
        entries[13].size = sizeof(shaders::StdUniforms);
        entries[14].binding = 14;
        entries[14].buffer = surface->inputs;
        entries[14].size = surface->inputsSize;
        desc.layout = surfaceMaterialLayout_;
        desc.entryCount = 15;
    }
    desc.entries = entries.data();
    return materialBindGroups_.emplace(key, context_.device().CreateBindGroup(&desc)).first->second;
}

// Packs this frame's lights, chooses the shadow views, uploads both and encodes the froxel build
// (ADR-033). `frame` gains the cluster and light counts the shading pass reads.
void SceneRenderer::updateLights(wgpu::CommandEncoder& encoder, const scene::Scene& scene, const glm::mat4& view,
                                 float aspect, FrameUniforms& frame) {
    const std::uint32_t directional = orderLightsForShading(scene.lights, lightOrder_);
    // ADR-703 (LIGHTMOD): the effect pool, after authored and ecology lights and before the froxel
    // build. Point lights from the 16 slots the ecology cap leaves for them
    // (composition.cpp) -- so this appends into room that is reserved, and the `kMaxSceneLights`
    // guard below is a backstop, not the budget. Converted into storage this renderer owns so
    // `lightOrder_` can point at it without allocating.
    const auto poolFirst = static_cast<std::uint32_t>(lightOrder_.size()); // where the pool's lights begin
    {
        const world::EffectLightFrame& pool = scene.entityFx.lights;
        const std::uint32_t count = std::min<std::uint32_t>(pool.count, world::kEffectLightBudget);
        for (std::uint32_t i = 0; i < count && lightOrder_.size() < kMaxSceneLights; ++i) {
            const world::EffectLight& in = pool.lights[i];
            scene::PunctualLight& out = effectLightScratch_[i];
            out.type = scene::PunctualLight::Type::Point;
            out.role = scene::PunctualLight::Role::Practical;
            out.position = in.position;
            out.color = in.color;
            out.intensity = in.intensity;
            out.range = std::max(in.range, 0.01f);
            out.castsShadow = false;
            out.contactShadow = false;
            out.volumetricStrength = in.volumetric;
            out.enabled = true;
            lightOrder_.push_back(&out);
        }
    }
    // ADR-3461: the strongest flashes that ask for shadows get one view each.
    std::array<std::uint32_t, kFlashShadowViews> flashes{};
    std::uint32_t flashCount = 0;
    {
        const world::EffectLightFrame& pool = scene.entityFx.lights;
        const auto candidates = static_cast<std::uint32_t>(lightOrder_.size()) - poolFirst;
        std::array<bool, world::kEffectLightBudget> taken{};
        while (flashCount < kFlashShadowViews) {
            std::uint32_t best = candidates;
            for (std::uint32_t i = 0; i < candidates; ++i) {
                if (!taken[i] && pool.lights[i].castsShadow &&
                    (best == candidates || pool.lights[i].intensity > pool.lights[best].intensity)) {
                    best = i;
                }
            }
            if (best == candidates) {
                break;
            }
            taken[best] = true;
            effectLightScratch_[best].castsShadow = true;
            flashes[flashCount++] = poolFirst + best;
        }
    }
    const auto total = static_cast<std::uint32_t>(lightOrder_.size());

    // A radius that covers what the camera can see: the lit bounds when there are any, otherwise
    // how far the camera stands off its target. It sizes the cascades and the caster range.
    const auto [lo, hi] = scene.bounds();
    float sceneRadius = glm::length(hi - lo) * 0.5f;
    sceneRadius = std::max(sceneRadius, glm::length(scene.camera.target - scene.camera.position));
    sceneRadius = std::clamp(sceneRadius, 1.0f, std::max(scene.camera.farPlane, 2.0f));

    const double shadowMs = stats_.shadows.shadowMs;
    // A scene may ask for more cascades than its tier, for a large view; never for fewer (ADR-3376). It used to replace
    // the tier's count, so a scene that said 2 to save time in the editor had 2 in its final render as well.
    QualitySettings shadowQuality = qualitySettings_;
    shadowQuality.cascadeCount =
        cascadesFor(qualitySettings_.cascadeCount, scene.environment.shadowCascades, qualitySettings_.cascadeCeiling);
    // ADR-1867: a scene may ask for a finer shadow map than its tier; never a coarser one.
    if (scene.environment.shadowResolution > 0) {
        shadowQuality.shadowResolution = std::max(shadowQuality.shadowResolution,
                                                  std::clamp(scene.environment.shadowResolution, 256u, 8192u));
    }
    // ADR-1866: the cascades are fitted to the camera's basis -- the eye, the view's axes and the half-angle tangents the
    // frame block already carries (ADR-1807) -- in double, not to the float inverse view-projection.
    ShadowCamera shadowCamera;
    {
        const glm::dmat4 invView = glm::inverse(glm::dmat4(view));
        shadowCamera.eye = glm::dvec3(invView[3]);
        shadowCamera.right = glm::normalize(glm::dvec3(invView[0]));
        shadowCamera.up = glm::normalize(glm::dvec3(invView[1]));
        shadowCamera.forward = -glm::normalize(glm::dvec3(invView[2]));
        shadowCamera.tanHalfX = static_cast<double>(frame.cameraRight.w);
        shadowCamera.tanHalfY = static_cast<double>(frame.cameraUp.w);
    }
    shadows_->update(lightOrder_, shadowCamera, scene.camera.nearPlane, scene.camera.farPlane, sceneRadius,
                     shadowQuality, scene.environment.shadowRange, scene.environment.shadowCasterReach,
                     scene.environment.shadowSplitLambda, std::span(flashes.data(), flashCount),
                     scene.entityFx.lights.flashShadows);
    stats_.shadows = shadows_->stats();
    stats_.shadows.shadowMs = shadowMs;

    for (std::uint32_t i = 0; i < total; ++i) {
        bool cascaded = false;
        bool cube = false;
        const int shadowView = shadows_->viewForLight(i, cascaded, cube);
        lightStaging_[i] = packLight(*lightOrder_[i], shadowView, cascaded, cube);
        if (shadowView >= 0 &&
            std::find(flashes.begin(), flashes.begin() + flashCount, i) != flashes.begin() + flashCount) {
            lightStaging_[i].cone.w += static_cast<float>(kLightFlagAimedFlash); // ADR-3461
        }
    }
    if (total > 0) {
        gpu::writeBuffer(context_.queue(), lightBuffer_, 0, lightStaging_.data(),
                                     static_cast<std::size_t>(total) * sizeof(GpuLight));
    }

    // ---- the froxel grid: local lights only, in view space ----
    const bool clustered = qualitySettings_.clusteredLighting;
    ClusterGrid grid;
    grid.zNear = std::max(scene.camera.nearPlane, 0.01f);
    grid.zFar = std::max(scene.camera.farPlane, grid.zNear * 2.0f);
    grid.tanHalfFovY = std::tan(scene.camera.effectiveFovY() * 0.5f);
    grid.aspect = aspect;
    frame.clusterParams = glm::vec4(static_cast<float>(grid.x), static_cast<float>(grid.y),
                                    static_cast<float>(grid.z), clustered ? 1.0f : 0.0f);
    frame.clusterDepth = glm::vec4(grid.sliceScale(), grid.sliceBias(), grid.zNear, grid.zFar);
    frame.lightCounts = glm::vec4(static_cast<float>(directional), static_cast<float>(total), 0.0f, 0.0f);
    stats_.clusteredLights = clustered ? total - directional : 0;
    stats_.shadedLights = total;
    stats_.directionalLights = directional;
    stats_.haveClusters = false;
    stats_.clusterRankOrder = false;
    if (!clustered) {
        return;
    }
    ClusterParamsGpu params{};
    params.grid = glm::uvec4(grid.x, grid.y, grid.z, total - directional);
    params.depth = glm::vec4(grid.zNear, grid.zFar, grid.tanHalfFovY * grid.aspect, grid.tanHalfFovY);
    // ADR-2515: the Draft city's lights write every froxel best first, so the ReducedLights tier's "first N" are the
    // N brightest. Index order otherwise -- every Full and offline frame, exactly as before.
    stats_.clusterRankOrder = draftCityLightsOn();
    params.options = glm::uvec4(static_cast<std::uint32_t>(stats_.clusterRankOrder ? ClusterOrder::Rank : ClusterOrder::Index),
                                0u, 0u, 0u);
    for (std::uint32_t i = directional; i < total; ++i) {
        const scene::PunctualLight& light = *lightOrder_[i];
        const glm::vec3 viewPos = glm::vec3(view * glm::vec4(light.position, 1.0f));
        params.lights[i - directional] = glm::vec4(viewPos, lightInfluenceRadius(light));
        const std::uint32_t local = i - directional;
        if (local < kMaxSceneLights) {
            params.peaks[local / 4][local % 4] = lightPeak(light);
        }
    }
    gpu::writeBuffer(context_.queue(), clusterParams_, 0, &params, sizeof(params));
    // ADR-114: the grid's occupancy, from the same inputs the compute pass is about to be given.
    // Reading the cluster buffer back instead would stall the frame being measured, which is the
    // one frame a performance run must not stall -- so this is a CPU replica of the pass, using
    // the reference implementation that tests/rendering/test_shadows_gpu.cpp already checks the
    // pass's own output against index for index. It is off by default: it is real CPU work inside
    // a measured frame, and a diagnostic that silently taxes the measurement is worse than none.
    if (clusterStats_) {
        // Clamped to the uniform's own array: the encode above fills only that much, and a
        // count read past it would describe lights the pass was never handed.
        const std::uint32_t localCount = std::min(total - directional, kMaxSceneLights);
        std::vector<glm::vec3> viewPositions;
        std::vector<float> radii;
        viewPositions.reserve(localCount);
        radii.reserve(localCount);
        for (std::uint32_t i = 0; i < localCount; ++i) {
            viewPositions.emplace_back(params.lights[i]);
            radii.push_back(params.lights[i].w);
        }
        stats_.clusters = clusterOccupancy(grid, viewPositions, radii, kMaxLightsPerCluster);
        stats_.haveClusters = true;
    }
    wgpu::ComputePassDescriptor desc{};
    desc.label = "cluster-build-pass";
    desc.timestampWrites = timeline_->mark("clusters", gpu::FrameTimeline::PassKind::Compute);
    ++clusterDispatches_;
    wgpu::ComputePassEncoder pass = encoder.BeginComputePass(&desc);
    pass.SetPipeline(clusterPipeline_);
    pass.SetBindGroup(0, clusterBindGroup_);
    pass.DispatchWorkgroups((grid.x + 3) / 4, (grid.y + 3) / 4, (grid.z + 3) / 4);
    pass.End();
}

// ADR-128. The object cap used to be `kMaxObjects = 256`, a number that fell out of allocating one
// 128 KB uniform buffer at init() and never touching it again -- and Glowmere already flattens to
// 278 entities, so the only thing holding the scene together was that the camera never framed all
// of it. The fix is not a bigger number; it is that the allocation is a per-frame decision. The
// ABI is deliberately unchanged: still one uniform buffer of 512-byte slots addressed by dynamic
// offset, so every shader, every pipeline layout and every CPU/WGSL layout guard reads exactly as
// it did. What changed is that the buffer's *size* stopped being a compile-time constant.
//
// Growth is doubling with a floor, so a scene that walks its entity count up one at a time does not
// reallocate once per entity; and it never shrinks, because a camera turn that drops the count is
// about to raise it again.
bool SceneRenderer::drawable(const scene::Entity& entity) const {
    return entity.visible && entity.mesh < meshes_.size() && meshes_[entity.mesh].indexCount != 0;
}

void SceneRenderer::ensureObjectCapacity(std::uint32_t objects) {
    if (objects > kMaxObjectCapacity) {
        // The one remaining limit, and it is a byte budget rather than a slot count. Logged at the
        // moment of clamping with both numbers, because the failure this replaces -- entities that
        // silently stop drawing -- is precisely the one nobody could diagnose.
        log::warn("scene wants {} object slots; the object-uniform budget ({} MiB) allows {}",
                  objects, kObjectBufferByteBudget / (1024 * 1024), kMaxObjectCapacity);
        objects = kMaxObjectCapacity;
    }
    if (objectUniforms_ && objects <= objectCapacity_) {
        return;
    }
    std::uint32_t capacity = std::max(objectCapacity_, kInitialObjects);
    while (capacity < objects) {
        capacity = capacity <= kMaxObjectCapacity / 2 ? capacity * 2 : kMaxObjectCapacity;
    }
    if (objectUniforms_ && capacity == objectCapacity_) {
        return;
    }
    objectCapacity_ = capacity;
    objectStaging_.assign(static_cast<std::size_t>(capacity) * kObjectStride, 0);

    const auto& device = context_.device();
    wgpu::BufferDescriptor desc{};
    desc.label = "object-uniforms";
    desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
    desc.size = static_cast<std::uint64_t>(capacity) * kObjectStride;
    objectUniforms_ = device.CreateBuffer(&desc);

    rebuildObjectBindGroups();
}

// ADR-703 (FXL). The record buffer grows by doubling like the object buffer and never shrinks; a
// new WebGPU buffer is zero-filled, so the neutral record 0 needs no upload.
void SceneRenderer::ensureEntityFxCapacity(std::uint32_t records) {
    records = std::min(std::max(records, 1u), world::kMaxEntityFxRecords);
    if (entityFxBuffer_ && records <= entityFxCapacity_) {
        return;
    }
    std::uint32_t capacity = std::max(entityFxCapacity_, 16u);
    while (capacity < records) {
        capacity = std::min(capacity * 2, world::kMaxEntityFxRecords);
    }
    entityFxCapacity_ = capacity;
    wgpu::BufferDescriptor desc{};
    desc.label = "entity-fx-records";
    desc.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
    desc.size = static_cast<std::uint64_t>(capacity) * sizeof(world::EntityFxRecord);
    entityFxBuffer_ = context_.device().CreateBuffer(&desc);
    if (objectUniforms_) {
        rebuildObjectBindGroups();
    }
}

void SceneRenderer::rebuildObjectBindGroups() {
    // The object binding stays `sizeof(ObjectUniforms)` wide whatever the buffer's size: a dynamic
    // offset is added to the bound range, so a whole-buffer binding would run off the end on the
    // first non-zero offset. This is the same reasoning skinning.cpp records for its palette slices.
    // The effect records are bound whole: they are indexed, not offset.
    std::array<wgpu::BindGroupEntry, 2> entries{};
    entries[0].binding = 0;
    entries[0].buffer = objectUniforms_;
    entries[0].size = sizeof(ObjectUniforms);
    entries[1].binding = 2;
    entries[1].buffer = entityFxBuffer_;
    entries[1].size = static_cast<std::uint64_t>(entityFxCapacity_) * sizeof(world::EntityFxRecord);
    wgpu::BindGroupDescriptor groupDesc{};
    groupDesc.label = "object-bind-group";
    groupDesc.layout = objectLayout_;
    groupDesc.entryCount = entries.size();
    groupDesc.entries = entries.data();
    objectBindGroup_ = context_.device().CreateBindGroup(&groupDesc);

    // The skinned path binds the same slots from the same buffers (ADR-086), so its group 1 names
    // them too and goes stale the instant either is replaced. A skinned character rendering from a
    // freed buffer is the exact bug this hand-off exists to prevent.
    if (skinning_) {
        skinning_->setObjectBuffer(objectUniforms_, sizeof(ObjectUniforms), entityFxBuffer_,
                                   entries[1].size);
    }
}

// ---- the frame ----------------------------------------------------------------------------------
//
// `render` below is **1,942 lines** -- longer than most files in this repository and by far
// the largest function in it. Sections inside it are marked with `// -- ` sub-headers rather
// than split out, because the QA pass of 2026-09-23 that added these headers did not have the
// evidence to say where the seams are: it is one pass sequence sharing a great deal of local
// state, and carving it up on a guess is how a renderer acquires a subtle frame-ordering bug.
// docs/reports/qa-2026-09-22.md records it as the largest single decomposition question left.

// ADR-2445: finish what has been encoded so far, submit it, and carry on in a fresh encoder. Only called between
// passes, where nothing is open; the caller's own encoder variable is the one replaced, so the frame's last commands
// (the readback copy and the execution stamp) land in the final buffer, and a buffer the OS aborted makes that stamp
// miss, as it does for a single buffer.
void SceneRenderer::setSplitSubmissions(bool on) {
    splitSubmissions_ = on;
    clouds_->setMarchUnitsPerSubmit(on ? kCloudMarchUnitsPerSubmitOffline : kCloudMarchUnitsPerSubmit);
    clouds_->setMarchBandTargetMs(on && std::getenv("AVGEN_NO_BAND_TARGET") == nullptr ? kCloudMarchBandTargetMs : 0.0); // ADR-2710
    slicer_->setEnabled(on);
}

void SceneRenderer::setLiveMarchTiming(bool on) {
    liveWindow_ = on;
    clouds_->setMarchLiveTiming(on);
    slicer_->setTuning(on ? gpu::SliceTuning::live() : gpu::SliceTuning::render());
}

const std::string& SceneRenderer::stoppedWork() const { return slicer_->failure(); }
bool SceneRenderer::stoppedTooHeavy() const { return slicer_->tooHeavy(); }

SceneRenderer::DrawCounters::DrawCounters(SceneRenderer& owner, bool first) : owner_(owner) {
    if (!first) {
        frame_ = std::make_unique<RenderStats>(owner.stats_);
        procedurals_ = std::make_unique<ProceduralStats>(owner.procedurals_->stats());
        skinnedDraws_ = owner.skinning_->stats().draws;
    }
}

SceneRenderer::DrawCounters::~DrawCounters() {
    if (frame_) {
        owner_.stats_ = *frame_;
        owner_.procedurals_->restoreStats(*procedurals_);
        owner_.skinning_->restoreDraws(skinnedDraws_);
    }
}

void SceneRenderer::splitSubmission(wgpu::CommandEncoder& encoder, const char* endedSegment) {
    if (!splitSubmissions_ || slicer_->failed()) { // a frame that lost a piece sends nothing after it (ADR-3274)
        return;
    }
    wgpu::CommandBuffer commands = context_.finishStamped(encoder, endedSegment);
    // AVGEN_SEGMENT_TIMING=1: wait for each buffer and say how long the GPU took over it (the queue is empty at
    // submit, so submit-to-drain is that buffer's own time). Diagnostic only; it adds a wait per split.
    static const bool timing = std::getenv("AVGEN_SEGMENT_TIMING") != nullptr;
    const auto mark = std::chrono::steady_clock::now();
    context_.submit(commands);
    if (timing) {
        context_.waitForQueue();
        std::fprintf(stderr, "[segment] %s %.1f ms\n", endedSegment,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mark).count());
    }
    encoder = context_.device().CreateCommandEncoder();
    slicer_->noteCut();
    ++frameSubmissions_;
}

Result<void> SceneRenderer::render(wgpu::CommandEncoder& encoder, const scene::Scene& scene, const FrameTime& time,
                                   const gpu::TargetView& target, const ShaderFrameInputs* shaderInputs) {
    if (!initialised_) {
        return fail("renderer not initialized");
    }
    frameSubmissions_ = 0;
    // The Layers switches that hide a thing by not drawing it (resolved once: draftTreatment builds the declarations).
    const bool particlesHidden = draftTreatment("particles") == DraftTreatment::Hidden;
    const bool waterHidden = draftTreatment("water") == DraftTreatment::Hidden;
    if (!hdr_.valid() || target.width != hdr_.width() || target.height != hdr_.height()) {
        if (auto r = resize(target.width, target.height); !r) {
            return r;
        }
    }
    // ADR-2254: a traced frame is this render's and no other's -- taken here, so no return below can leave it for the
    // next frame. A resize above that changed the target's size leaves it unusable, and it is refused, not stretched.
    const std::shared_ptr<const TracedFrame> tracedFrame = std::exchange(traced_, nullptr);
    if (tracedFrame != nullptr && (tracedFrame->width != hdr_.width() || tracedFrame->height != hdr_.height())) {
        return fail("traced frame is {}x{} but the scene target is now {}x{}", tracedFrame->width, tracedFrame->height,
                    hdr_.width(), hdr_.height());
    }
    const bool traced = tracedFrame != nullptr;
    // ADR-2340: a view switched to Draft after the frame was handed over still refuses it, with the same reason.
    if (traced) {
        if (const std::string why = tracedOpaqueRefusal(); !why.empty()) {
            return fail("{}", why);
        }
    }
    if (traced) {
        if (auto r = ensureTracedResources(hdr_.width(), hdr_.height()); !r) {
            return r;
        }
        uploadTracedFrame(*tracedFrame);
    }
    // ADR-3274: before the portal's world is drawn, because a piece lost there ends this frame too.
    slicer_->beginFrame();
    // ADR-1879: a portal's destination world, drawn first into its own target so this frame can composite it. Once
    // the camera has crossed, the destination's renderer draws the frame itself (its own post chain: the worlds share
    // the post settings) and nothing of this world is drawn -- three nested worlds would otherwise all render.
    if (portalDepth_ == 0) {
        if (!registry_) registry_ = std::make_shared<std::unordered_map<const scene::Scene*, SceneRenderer*>>();
        (*registry_)[&scene] = this;
    }
    // ADR-2235: a simulate-only frame draws no portal view (the job never asks for one in a scene with a portal).
    const bool portalOn = !simulateOnly_ && !plain_ && scene.portal.active() && portalDepth_ < kMaxPortalDepth;
    if (portalOn && scene.portal.crossed && !handingOff_) {
        handingOff_ = true;
        auto r = encodePortalView(encoder, scene, time, target.width, target.height, &target);
        handingOff_ = false;
        if (r) return r;
    }
    // ADR-1885: from here this renderer draws its own world into this encoder. Its per-frame buffers are written once
    // per submit, so a second draw of the same renderer in the same frame (a nested view back into this world) would
    // overwrite them for both; such a view is skipped (see encodePortalView).
    struct BusyGuard {
        bool& flag;
        bool was;
        ~BusyGuard() { flag = was; }
    } busyGuard{busy_, busy_};
    busy_ = true;
    if (portalOn) {
        (void)encodePortalView(encoder, scene, time, target.width, target.height);
        if (slicer_->failed()) {
            return {}; // `stoppedWork()` says so, as for a piece of this world's
        }
    }
    // Open this frame's timestamp timeline before anything is encoded: the first pass to mark
    // itself also writes the frame origin, and every later pass's cost is the interval from the
    // previous pass's end to its own.
    timeline_->beginFrame();
    if (gpu::frameinput::enabled()) {
        static std::uint64_t renderCalls = 0; // one diagnostic line per render call (AVGEN_FRAME_INPUT_HASH)
        gpu::frameinput::beginFrame(renderCalls++);
    }
    const bool sceneChanged = temporalScene_ != &scene || temporalSceneIdentity_ != scene.identity;
    if (sceneChanged) {
        resetTemporalHistory();
        temporalScene_ = &scene;
        temporalSceneIdentity_ = scene.identity;
    }
    slicer_->setBesideRender(workContext_.besideRender);
    slicer_->watch({workContext_.edits, scene.identity, scene.camera.cutSerial},
                   std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                   !liveWindow_         ? gpu::ChangeWatch::Place::Render
                   : workContext_.show ? gpu::ChangeWatch::Place::Show
                                       : gpu::ChangeWatch::Place::Window);
    // ADR-912: a cut. The scene says so by changing `camera.cutSerial`, and a cut is a
    // discontinuity of the PICTURE -- not of the world, so the particle pools stay -- which is
    // exactly `resetScreenHistory`: the previous view-projection and models (so this frame's
    // velocity is zero, and the blur with it), the AO history and the temporal ring. Without it the
    // first frame of every shot was blurred along a "movement" from the old camera to the new one,
    // at the blur's full length -- measured on GV3's final at 20-40% of its neighbours' sharpness.
    if (!sceneChanged && scene.camera.cutSerial != lastCutSerial_) {
        resetScreenHistory();
        ++stats_.cameraCuts;
    }
    lastCutSerial_ = scene.camera.cutSerial;
    if (sceneChanged || time.renderTime < previousRenderTime_) {
        // A seek/reverse is a discontinuity, not motion. Reusing forward temporal history would
        // create false object/camera velocities and make the first reversed frame differ from a
        // fresh renderer at the same timeline second.
        havePrevViewProj_ = false;
        prevModels_.clear();
        prevModelsNext_.clear();
    }
    // ADR-360: the wind deformation is a function of time, so the velocity target needs the time
    // the PREVIOUS frame was at, and `previousRenderTime_` is about to stop being that. Captured
    // rather than read later: the object fill runs several hundred lines below this line, and
    // reading `previousRenderTime_` there quietly gave every swaying vertex a zero velocity --
    // correct-looking, silently wrong, and exactly the class of defect a motion-blur pass hides.
    // On a discontinuity the previous frame is not a previous frame, so the velocity is zero by
    // construction, which is what a seek should produce.
    windPrevTime_ = (havePrevViewProj_ && std::isfinite(previousRenderTime_))
                        ? static_cast<float>(previousRenderTime_)
                        : static_cast<float>(time.renderTime);
    previousRenderTime_ = time.renderTime;
    clusterDispatches_ = 0;
    // The CPU side of the frame, stage by stage (ADR-077). The boundary rolls: every interval
    // between two marks is charged to the stage the mark names, so the stages partition render()
    // in submission order the way the timeline's intervals partition the GPU frame. What is left
    // after the last mark is `unattributedMs()`, and it should be microseconds.
    const auto renderStart = std::chrono::steady_clock::now();
    CpuFrameBreakdown& cpu = stats_.cpu;
    cpu = CpuFrameBreakdown{};
    auto stageStart = renderStart;
    const auto stage = [&stageStart](double& field) {
        const auto now = std::chrono::steady_clock::now();
        field += std::chrono::duration<double, std::milli>(now - stageStart).count();
        stageStart = now;
    };
    // Reset here rather than beside the draw counters below: the shadow-caster selection and the
    // shadow passes both record into these, and they run before that point.
    stats_.geometry = GeometryCounters{};
    stats_.state = StateChangeCounters{};
    stats_.shadowCasters = 0;
    uploadMeshes(scene);
    // ADR-128: size the object buffer for this frame before anything binds it. The bound is the
    // number of *drawable* entities, which is the most slots the two entity loops below can
    // between them consume -- each entity is offered a slot at most once across both. It is
    // computed after uploadMeshes() because `drawable` asks whether the mesh reached the GPU.
    {
        std::uint32_t drawableEntities = 0;
        for (const auto& entity : scene.entities) {
            drawableEntities += drawable(entity) ? 1u : 0u;
        }
        ensureObjectCapacity(drawableEntities);
    }
    // ADR-703 (FXL): this frame's per-entity effect records, before anything binds group 1. With no
    // lane effect live the frame block is empty, nothing is uploaded, and every draw's lanes stay
    // zero -- the shader's early-out -- so such a frame is the frame from before FXL existed.
    if (!scene.entityFx.empty()) {
        const auto count = static_cast<std::uint32_t>(
            std::min<std::size_t>(scene.entityFx.records.size(), world::kMaxEntityFxRecords));
        ensureEntityFxCapacity(count);
        gpu::writeBuffer(context_.queue(), entityFxBuffer_, 0, scene.entityFx.records.data(),
                                     static_cast<std::size_t>(count) * sizeof(world::EntityFxRecord));
    }
    uploadTextures(scene);
    uploadTerrainHeight(scene);
    // ADR-086: this frame's joint palettes. The renderer never *poses* anything -- the scene
    // arrives already posed by scene::updateRigs -- it only moves matrices the scene computed.
    skinning_->resetFrameStats();
    // Bind pose when animation is isolated out: the palettes are simply not uploaded, so every
    // skinned mesh draws from its rest vertices. Not "freeze the clip", which would still be a pose
    // and still be animation -- this is the arm that removes skinning from the frame.
    if (toggles_.animation) {
        // ...and `animationMotion` is the other arm: the palettes stay as they are, so a character
        // stops moving in place. The two together are what separate "the character's pose is wrong"
        // from "the character's pose is not changing".
        skinning_->setFrozen(!toggles_.animationMotion);
        skinning_->update(scene);
    }
    {
        const probe2::Add probeEnv(probe2::frame().environmentMs); // TEMPORARY: phase 2
        updateEnvironment(scene);
    }
    ensureTonemapBindGroup();

    // ---- user shader layers: sync GPU objects, spectrum texture, background intermediate passes ----
    const shaders::ShaderLayerSet* layerSet = shaderInputs ? shaderInputs->layers : nullptr;
    ShaderFrameContext shaderCtx;
    shaderCtx.width = hdr_.width();
    shaderCtx.height = hdr_.height();
    shaderCtx.frameIndex = time.frameIndex;
    shaderCtx.timeline = timeline_.get();
    if (layerSet != nullptr) {
        shaderStack_->sync(*layerSet);
        updateSpectrum(shaderInputs->frame);
        shaderCtx.audioSpectrum = spectrum_.view;
        if (!layerSet->layers().empty()) {
            updateWaveform(shaderInputs->waveform);
            shaderCtx.audioWaveform = waveform_.view;
        }
        for (const auto& layer : layerSet->layers()) {
            if (layer->enabled && layer->opacity <= 0.0f) { // ADR-3390: nothing of it runs, whatever its stage
                if (auto* gpuLayer = shaderStack_->find(layer->id)) {
                    gpuLayer->noteFadedOut();
                }
            }
            if (layer->shown() && layer->stage == shaders::LayerStage::Background) {
                if (auto* gpuLayer = shaderStack_->find(layer->id)) {
                    gpuLayer->renderPasses(encoder, *layer, shaderCtx);
                }
            }
        }
    }

    stage(cpu.uploadsMs);

    const auto& queue = context_.queue();
    const float aspect = static_cast<float>(hdr_.width()) / static_cast<float>(hdr_.height());
    glm::mat4 view = scene.camera.view();
    glm::mat4 proj = scene.camera.projection(aspect);
    // A frozen camera keeps the matrices it had while the world goes on moving. Everything
    // downstream -- culling, shadows, the object uniforms, the diagnostics -- reads these two, so
    // the freeze reaches all of them from one place rather than each having to know about it.
    if (!toggles_.cameraMotion) {
        if (!haveFrozenCamera_) {
            frozenView_ = view;
            frozenProjection_ = proj;
            frozenCameraPosition_ = scene.camera.position;
            haveFrozenCamera_ = true;
        }
        view = frozenView_;
        proj = frozenProjection_;
    }
    if (!finiteMatrix(view) || !finiteMatrix(proj)) {
        return fail("scene render: camera produced a non-finite view or projection matrix");
    }
    diagnosticFrame_ = RendererDiagnosticFrame{};
    diagnosticFrame_.frameIndex = time.frameIndex;
    diagnosticFrame_.cameraPosition = scene.camera.position;
    diagnosticFrame_.view = view;
    diagnosticFrame_.projection = proj;
    diagnosticFrame_.viewProjection = proj * view;
    diagnosticFrame_.nearPlane = scene.camera.nearPlane;
    diagnosticFrame_.farPlane = scene.camera.farPlane;
    diagnosticFrame_.aspect = aspect;
    diagnosticFrame_.fovY = scene.camera.effectiveFovY();
    diagnosticFrame_.viewportWidth = hdr_.width();
    diagnosticFrame_.viewportHeight = hdr_.height();
    const FrustumPlanes diagnosticPlanes = frustumPlanes(diagnosticFrame_.viewProjection);
    // ADR-1081: the per-object records only when something will read them. The finiteness check
    // below is not a diagnostic -- it refuses the frame -- so it runs either way.
    diagnosticRecordsBuilt_ = diagnosticRecords_ || !diagnosticEntity_.empty();
    if (diagnosticRecordsBuilt_) {
        diagnosticFrame_.objects.reserve(scene.entities.size());
    }
    for (const scene::Entity& entity : scene.entities) {
        const glm::mat4 model = entity.transform.matrix();
        if (!finiteMatrix(model)) {
            return fail("scene render: entity '{}' produced a non-finite model matrix", entity.name);
        }
        if (!diagnosticRecordsBuilt_) {
            continue;
        }
        RenderObjectDiagnostic diagnostic;
        diagnostic.name = entity.name;
        diagnostic.entityIndex = diagnosticFrame_.objects.size();
        diagnostic.worldPosition = entity.transform.position;
        diagnostic.mesh = entity.mesh;
        // A fingerprint of the surface, not the surface. Enough to answer "is this the same
        // material" in a capture comparison, which is the question a diff asks; the fields
        // themselves live in the scene.
        {
            std::uint64_t h = 1469598103934665603ull;
            const auto mix = [&h](const void* data, std::size_t size) {
                const auto* bytes = static_cast<const std::uint8_t*>(data);
                for (std::size_t i = 0; i < size; ++i) {
                    h ^= bytes[i];
                    h *= 1099511628211ull;
                }
            };
            const scene::Material& m = entity.material;
            mix(&m.baseColor, sizeof(m.baseColor));
            mix(&m.emissiveColor, sizeof(m.emissiveColor));
            mix(&m.emissiveIntensity, sizeof(m.emissiveIntensity));
            mix(&m.roughness, sizeof(m.roughness));
            mix(&m.metallic, sizeof(m.metallic));
            mix(&m.opacity, sizeof(m.opacity));
            mix(&m.alphaMode, sizeof(m.alphaMode));
            mix(&m.alphaCutoff, sizeof(m.alphaCutoff));
            mix(m.program.data(), m.program.size());
            diagnostic.materialHash = h;
        }
        diagnostic.worldMatrix = model;
        if (entity.rig != scene::kInvalidRig && entity.rig < scene.rigs.size()) {
            const scene::SkinnedRig& rig = scene.rigs[entity.rig];
            diagnostic.rigIndex = entity.rig;
            diagnostic.jointCount = static_cast<std::uint32_t>(rig.palette.size());
            diagnostic.paletteVersion = rig.paletteVersion;
            diagnostic.paletteTime = rig.paletteTime;
        }
        diagnostic.visible = entity.visible;
        diagnostic.cameraCulled = entity.cameraCulled;
        diagnostic.finite = finiteMatrix(model);
        if (entity.mesh >= scene.meshes.size()) {
            diagnostic.cullReason = "invalid-mesh";
        } else {
            // The box the cull actually used, asked of the function that built it -- not a second
            // transform of the bind-pose bounds written out here.
            //
            // It was the latter, and it disagreed twice over: `entityCullBounds` pads by a quarter
            // of the extent plus a quarter of a metre, and for a skinned entity it uses the *posed*
            // palette, while this rebuilt an unpadded box from the bind pose. A T-pose bind is wider
            // than the poses it animates into, so the two boxes are not even reliably ordered.
            // Swept over 72 cameras, all 72 margins differed, worst by 2.03 m, and 48 disagreed
            // about whether the object was inside the frustum at all. A margin is the answer to
            // "how close was this to being culled", and it was answering it about a box nothing
            // culled against (§37: the renderer is the source of truth, so the diagnostic was
            // wrong).
            // Two boxes, because two questions are being asked and they are not the same one.
            //
            // `worldBounds` is what this object's bounds *are*, and somebody reading it wants the
            // object -- so it is asked for with no padding. It still comes from `entityCullBounds`
            // rather than from a transform of the mesh's corners written out here, because that
            // function also uses the *posed* palette for a skinned entity, and a T-pose bind box is
            // not the box the thing occupies.
            //
            // `frustumMargins` answers "how close was this to being culled", so it must use the box
            // the cull actually tested -- padded by a quarter of the extent plus a quarter of a
            // metre. Measured over 72 cameras when this was one box: all 72 margins differed, worst
            // by 2.03 m, and 48 disagreed about whether the object was inside the frustum at all.
            //
            // Answering both from the padded box is the mistake this comment exists to prevent: it
            // makes the reported bounds 0.25 m larger than the object in every direction, which a
            // GPU test caught immediately and a person reading the panel would have believed.
            //
            // ADR-2136: for a skinned entity both now start from the per-joint posed box, which holds
            // the skinned mesh and is larger than it (about 10% of the body's size per side on a
            // clip). Exact would mean skinning every vertex every frame of every render again -- the
            // cost ADR-2136 removed -- and the margins have to be the cull's own box in any case.
            const scene::CullBounds trueBounds = scene::entityCullBounds(scene, entity, 0.0f, 0.0f);
            diagnostic.worldBoundsMin = trueBounds.min;
            diagnostic.worldBoundsMax = trueBounds.max;
            const scene::CullBounds culled = scene::entityCullBounds(scene, entity);
            for (std::size_t plane = 0; plane < diagnosticPlanes.size(); ++plane) {
                const glm::vec4& p = diagnosticPlanes[plane];
                const glm::vec3 far(p.x >= 0.0f ? culled.max.x : culled.min.x,
                                    p.y >= 0.0f ? culled.max.y : culled.min.y,
                                    p.z >= 0.0f ? culled.max.z : culled.min.z);
                diagnostic.frustumMargins[plane] = glm::dot(glm::vec3(p), far) + p.w;
            }
            diagnostic.cullReason = !entity.visible ? "hidden" : entity.cameraCulled ? "camera-frustum" : "eligible";
        }
        diagnosticFrame_.objects.push_back(std::move(diagnostic));
    }

    // ---- frame uniforms ----
    FrameUniforms frame{};
    frame.viewProj = proj * view;
    frame.invViewProj = glm::inverse(frame.viewProj);
    frame.cameraPos = glm::vec4(scene.camera.position, 1.0f);
    frame.prevViewProj = havePrevViewProj_ ? prevViewProj_ : frame.viewProj;
    {
        const glm::mat4 invView = glm::inverse(view);
        // ADR-1807: w = the tangent of the half field of view on each axis, so the sky, cloud and
        // atmosphere shaders can build the view ray from this basis (`cameraViewRay`) instead of
        // unprojecting through `invViewProj`, which f32 rounds badly at large far planes. The
        // projection is a symmetric perspective, so 1 / proj[0][0] and 1 / proj[1][1] are exact.
        frame.cameraRight = glm::vec4(glm::normalize(glm::vec3(invView[0])), 1.0f / proj[0][0]);
        frame.cameraUp = glm::vec4(glm::normalize(glm::vec3(invView[1])), 1.0f / proj[1][1]);
        // The camera looks down -Z in view space; the froxel grid and the contact-shadow march
        // measure depth along this axis.
        frame.cameraForward = glm::vec4(-glm::normalize(glm::vec3(invView[2])), 0.0f);
    }
    // ADR-1870: the depth mapping of the projection just used, in the form f32 can invert without cancellation.
    // For glm::perspectiveRH_ZO, depth = -proj[2][2] - proj[3][2] / zView, so the view depth is
    // -proj[3][2] / ((1 - depth) - (proj[2][2] + 1)). `1 - depth` is exact in f32 wherever the precision matters
    // (depth >= 0.5), and proj[2][2] + 1 -- about near / far, a cancellation in f32 -- is formed here in double from
    // the float the GPU used.
    frame.depthRange = glm::vec4(static_cast<float>(-static_cast<double>(proj[3][2])),
                                 static_cast<float>(-(static_cast<double>(proj[2][2]) + 1.0)), 0.0f, 0.0f);
    frame.targetSize = glm::vec4(static_cast<float>(hdr_.width()), static_cast<float>(hdr_.height()),
                                 1.0f / static_cast<float>(hdr_.width()), 1.0f / static_cast<float>(hdr_.height()));
    // The IBL is live either from an HDR map or from the procedural sky (ADR-036). The sky carries
    // its own intensity, so `env/intensity` (which existing scenes often set to 0 because it did
    // nothing without a map) never silences it.
    const bool skyIbl = ibl_.valid && ibl_.fromSky;
    const bool ibl = ibl_.valid && (skyIbl || scene.environment.environmentMap != scene::kInvalidTexture);
    const float envIntensity = skyIbl ? scene.environment.sky.intensity : scene.environment.environmentIntensity;
    frame.params = glm::vec4(static_cast<float>(time.renderTime), scene.environment.gridIntensity,
                             scene.environment.brightness, envIntensity);
    std::uint32_t lightCount = 0;
    for (const auto& light : scene.lights) {
        if (!light.enabled || lightCount >= kMaxLights) {
            continue;
        }
        LightUniform& u = frame.lights[lightCount++];
        u.positionType = glm::vec4(light.position, static_cast<float>(light.type));
        const glm::vec3 dir = glm::length(light.direction) > 1e-6f ? glm::normalize(light.direction) : glm::vec3(0, -1, 0);
        u.directionRange = glm::vec4(dir, light.range);
        u.colorIntensity = glm::vec4(light.color * light.intensity, 1.0f);
        const float cosOuter = std::cos(light.outerConeAngle);
        const float cosInner = std::cos(light.innerConeAngle);
        // z carries the volumetric strength: shaders/volume.wgsl weights each light's in-scatter
        // by it, so a rig decides which sources are visible in the air (ADR-032/ADR-033).
        u.cone = glm::vec4(cosOuter, 1.0f / std::max(cosInner - cosOuter, 1e-4f),
                           std::max(light.volumetricStrength, 0.0f), 0.0f);
    }
    frame.envParams = glm::vec4(scene.environment.environmentRotation,
                                static_cast<float>(ibl ? ibl_.prefilteredMips - 1 : 0), static_cast<float>(lightCount),
                                ibl ? 1.0f : 0.0f);
    frame.skyParams = glm::vec4(scene.environment.backgroundColor, scene.environment.skyboxBlur);
    // ADR-049: zw carry the two controls the background pass owns and shading does not -- how
    // bright the sky is drawn, and how much of it the selective-bloom mask sees.
    frame.skyExtra = glm::vec4(skyIbl ? 1.0f : 0.0f,
                               (!skyIbl || scene.environment.sky.showBackground) ? 1.0f : 0.0f,
                               std::max(scene.environment.skyIntensity, 0.0f),
                               std::clamp(scene.environment.skyBloom, 0.0f, 1.0f));
    // The same answer the sky cube was built from, so the disc drawn over the sky lands on the one
    // inside it. `resolveSky` is pure and cheap, and asking it again is better than keeping a second
    // rule about which light the moon follows -- two rules is how they came to disagree.
    {
        const scene::SkyRuntime resolved = scene::resolveSky(scene.environment.sky, scene.lights);
        frame.skySun = glm::vec4(resolved.sunDirection, skyIbl ? 1.0f : 0.0f);
        // ADR-345: the same resolved sky, handed to the background pass as parameters rather than
        // as a cube. `resolveSky` is already being called here, so this costs nothing and cannot
        // disagree with the disc drawn above it.
        frame.skyZenithColor = glm::vec4(resolved.zenithColor, resolved.hazeWidth);
        frame.skyHorizonColor = glm::vec4(resolved.horizonColor, resolved.sunAngularRadius);
        frame.skyGroundColor = glm::vec4(resolved.groundColor, resolved.sunGlowWidth);
        // The flag only means anything when a map is the IBL: with the procedural sky already the
        // IBL there is nothing to decouple, and the existing cube path is the better one because
        // it is what the lighting was built from.
        const bool analyticBackground =
            scene::skyBackgroundFor(scene.environment, ibl, skyIbl) == scene::SkyBackground::Analytic;
        frame.skySunRadiance = glm::vec4(resolved.sunColor, analyticBackground ? 1.0f : 0.0f);
        // ADR-1070: live, the procedural sky's background is drawn from these values rather than
        // from the cube the lighting schedule rebuilds at its capped rate. A blurred background
        // (skyboxBlur > 0) is a prefiltered mip and stays on the cube.
        // ADR-1864: a sky with cirrus is drawn from these values offline too -- a cube face cannot hold a streak a
        // pixel wide, so its own analytic form is the only sharp one (the cube still carries it for the lighting
        // and reflections).
        const auto cirrus = scene::packSkyCirrus(resolved.cirrus, resolved.intensity);
        frame.skyCirrus0 = cirrus[0];
        frame.skyCirrus1 = cirrus[1];
        frame.skyCirrus2 = cirrus[2];
        frame.skyCirrus3 = cirrus[3];
        frame.skyCirrus4 = cirrus[4];
        // ADR-1873: the corruption block; all zero (and the shaders' gate shut) unless the scene authored one.
        const auto corruption = scene::packCorruption(scene.corruption, scene.corruption.active());
        frame.corruption0 = corruption[0];
        frame.corruption1 = corruption[1];
        frame.corruption2 = corruption[2];
        frame.corruption3 = corruption[3];
        frame.corruption4 = corruption[4];
        frame.corruption5 = corruption[5];
        frame.corruption6 = corruption[6];
        frame.corruption7 = corruption[7];
        frame.corruption8 = corruption[8];
        frame.corruption9 = corruption[9];
        {
            // ADR-3461
            const world::EffectLightFrame& pool = scene.entityFx.lights;
            const glm::vec3 to = pool.skyFlashFrom - glm::vec3(frame.cameraPos);
            const float distance = glm::length(to);
            frame.flashSky = glm::vec4(pool.skyFlash, 0.0f);
            frame.flashFrom = glm::vec4(distance > 1e-3f ? to / distance : glm::vec3(0.0f, 1.0f, 0.0f), 0.0f);
        }
        frame.portalClip = scene.portalClip; // Gate C 2
        contactMap_->update(qualitySettings_.plantsLean ? scene.presses : scene::Scene::Presses{}, scene.camera.position); // ADR-3235: before the bind groups name its view
        frame.contactMap = contactMap_->lane();
        frame.contactBounds = contactMap_->bounds();
        stats_.contactPresses = contactMap_->stats().presses;
        contactAnswers_->update(scene.answers, scene.camera.position); // ADR-3238: likewise
        frame.contactGlow = contactAnswers_->lane();
        frame.contactGlowBounds = contactAnswers_->bounds();
        stats_.contactGlows = contactAnswers_->stats().glows;
        stats_.contactRipples = contactAnswers_->stats().ripples;
        contactMarks_->update(scene.answers.marks, scene.camera.position, scene.camera.target, glm::degrees(scene.camera.effectiveFovY())); // ADR-3247: likewise
        frame.contactMarks = contactMarks_->lane();
        frame.contactMarkBounds = contactMarks_->bounds();
        stats_.contactMarks = contactMarks_->stats().marks;
        stats_.contactMarkBytes = contactMarks_->stats().bytes;
        frame.skyTint = glm::vec4(scene.environment.skyTint, 0.0f); // ADR-2103
        // ADR-2124: the fronts through the world (zero count: every consumer's branch is skipped)
        frame.pulseInfo = glm::vec4(static_cast<float>(std::min<std::size_t>(scene.pulses.count, world::kMaxPulseFronts)),
                                    scene.pulses.sourceClear, scene.pulses.sourceEdge, // y: ADR-2128, z: ADR-2130
                                    scene.pulses.sourceColumn ? 1.0f : 0.0f);           // w: ADR-2130
        for (std::size_t i = 0; i < world::kMaxPulseFronts; ++i) {
            const world::PulseFront& f = scene.pulses.fronts[i];
            frame.pulses[4 * i] = f.centreRadius;
            frame.pulses[4 * i + 1] = f.motion;
            frame.pulses[4 * i + 2] = f.flash;
            frame.pulses[4 * i + 3] = f.shape;
        }
        const bool liveBackground = (liveSky_.enabled || resolved.cirrus.amount > 0.0f) && skyIbl &&
                                    scene.environment.skyboxBlur <= 0.0f;
        frame.skyLive = liveBackground
                            ? glm::vec4(1.0f, resolved.sunIntensity, resolved.intensity,
                                        1.5f * 1.5707963f / static_cast<float>(std::max(ibl_.sourceCubeSize, 1u)))
                            : glm::vec4(0.0f);
    // ADR-379: the vortex's own light on what floats above it. Zero intensity when there is no
    // vortex, which is the gate the surface shader tests.
    // ADR-562: read out of the medium's packed lanes. The lane map is declared beside each kind's
    // `packMedium`; the five this needs are named here rather than indexed inline, because
    // `slot.lane[12].x` is not a thing anybody should have to decode at a call site.
    //
    // `spill` is why lane 12 exists. It is a SURFACE irradiance consumed by the lit pass, not a
    // per-metre coefficient the march integrates, so it appears in none of the twelve lanes the
    // march needs -- and packing the medium without it would have silently broken this glow. It was
    // the one reader of the authored struct that genuinely needed something the march does not.
    //
    // FIRST medium only, which is a real limit and not an oversight: `frame.vortexGlow` is one
    // sphere and one colour in the surface shader, so N media would need N of them or a sum, and
    // summing irradiances from media at different distances is wrong in a way that is worth an
    // measurement rather than a guess. The march draws all of them; only the glow on what floats
    // above is limited. Recorded so the next person finds a stated limit rather than a surprise --
    // which is the whole lesson of ADR-560.
    if (scene.atmospherics.mediumCount > 0) {
        const world::MediumSlot& m = scene.atmospherics.media[0];
        const glm::vec3 centre(m.lane[0]);
        const float radius = m.lane[0].w;
        const glm::vec3 colorMid(m.lane[10]);
        const glm::vec3 colorAccent(m.lane[11]);
        const float spill = m.lane[12].x;
        if (radius > 0.0f) {
            frame.vortexGlow = glm::vec4(centre, std::max(radius, 1.0f));
            // The colour the eye reads out of the funnel is the mid tone lifted toward the accent.
            //
            // The strength is `spill` ALONE and is deliberately not derived from `emission`. My
            // first version multiplied the two, and that is a units error: `emission` is an
            // emissive density PER METRE integrated along a march, while this is a surface
            // irradiance. Scaling one by the other gave 0.24 where about 2.5 was wanted, and the
            // island brightened by 0.09 of 255 -- invisible, and it took an A/B with the vortex on
            // in both arms to see that, because switching it off to get a baseline moves the whole
            // background and swamps it.
            frame.vortexGlowColor = glm::vec4(glm::mix(colorMid, colorAccent, 0.45f),
                                              std::max(spill, 0.0f));
        } else {
            frame.vortexGlow = glm::vec4(0.0f);
            frame.vortexGlowColor = glm::vec4(0.0f);
        }
    } else {
        frame.vortexGlow = glm::vec4(0.0f);
        frame.vortexGlowColor = glm::vec4(0.0f);
    }
    }
    // ADR-705: ONE law and ONE density. The surface pass's extinction is the march's own --
    // `volumeDensity * volumeAbsorption`, the product `fs_march` turns density into extinction with
    // -- and it is Beer--Lambert in both. There is no second density to set; `fogDensity` is gone.
    // ADR-2580: a local volume bounds the air to the froxel grid's reach, so the surface fog that would carry the
    // unbounded layer beyond the hand-over has no air to integrate.
    const bool airBounded = VolumetricLightRenderer::active(scene) &&
                            scene.environment.volumetricLight.region.shape != scene::VolumetricRegionShape::None;
    frame.fogParams = glm::vec4(scene.environment.fogColor,
                                airBounded ? 0.0f
                                           : std::max(scene.environment.volumeDensity, 0.0f) *
                                                 std::max(scene.environment.volumeAbsorption, 0.0f));
    // ADR-058: the surface fog borrows the volumetric's mist layer rather than declaring one of
    // its own, so the air a ray is drawn through and the air it is marched through are the same
    // air. Amount 0 (the default) leaves applyFog on its uniform-distance branch.
    frame.fogHeight = glm::vec4(scene.environment.fogHeight,
                                std::max(scene.environment.fogHeightFalloff, 0.0f),
                                std::clamp(scene.environment.fogHeightAmount, 0.0f, 1.0f),
                                VolumeRenderer::surfaceFogStart(scene));
    // ADR-568 (§7): the same two numbers the march and the particle estimate read. Clamped here
    // rather than trusted, because `applyFog` divides by the layer's falloff and a negative
    // `upper` would make the distance through the air shorter than the ray.
    // ADR-715: z is the ground follow, and it is 0 -- the flat branch, the old frame to the bit --
    // whenever there is no terrain to follow, whatever the parameter says.
    frame.fogShape = glm::vec4(std::clamp(scene.environment.fogUpperDensity, 0.0f, 1.0f),
                               std::clamp(scene.environment.fogHeightCurve, 0.0f, 1.0f),
                               scene.terrainGround.valid() ? std::clamp(scene.environment.fogGroundFollow, 0.0f, 1.0f)
                                                           : 0.0f,
                               std::clamp(scene.environment.horizonDensity, 0.0f, scene::kHorizonDensityMax));
    frame.terrainMap0 = scene.terrainGround.map0();
    frame.terrainMap1 = scene.terrainGround.map1();
    // ADR-717: x is the pooling, 0 -- ADR-715's branch, its frame to the bit -- whenever there is no
    // basin to pool in. The march reads this same lane.
    // ADR-1908: yzw = the surface fog's extinction weights by colour (0 = grey)
    frame.fogPool = glm::vec4(scene.terrainGround.poolingLane(scene.environment.fogPooling), scene.environment.fogSpectral);
    // ADR-1910: the water column (all zero = off, the frame every scene had before)
    frame.waterColumn = glm::vec4(scene.environment.waterSurface, glm::max(scene.environment.waterDownwelling, glm::vec3(0.0f)));
    frame.tileGlow = scene.environment.tileDynamics.glow; // ADR-1963
    { // ADR-1967: the key light and the sky's ambient, for material programs
        const scene::KeyLight key = scene::frameKeyLight(scene.lights);
        frame.keyLightDirection = glm::vec4(key.toLight, key.valid ? 1.0f : 0.0f);
        const float lum = 0.2126f * key.radiance.r + 0.7152f * key.radiance.g + 0.0722f * key.radiance.b;
        frame.keyLightColor = glm::vec4(key.radiance, lum);
        const scene::SkyRuntime sky = scene::resolveSky(scene.environment.sky, scene.lights);
        frame.skyAmbient = glm::vec4(0.5f * (sky.zenithColor + sky.horizonColor) * sky.intensity,
                                     scene.environment.sky.enabled ? 1.0f : 0.0f);
    }
    {
        const auto& td = scene.environment.tileDynamics;
        frame.landingGlow = glm::vec4(td.landingColor * td.landingGain, td.landingGain); // ADR-1960
        // ADR-2008: the balls' impacts still lit (the newest kMaxBallImpacts), world space
        const scene::TileBallSpec& b = td.balls;
        frame.ballGlow = glm::vec4(b.glowColor * b.glowGain, b.tint);              // ADR-2009: w = tint
        frame.ballSpark = glm::vec4(b.sparkColor * b.sparkGain, b.sparkMinPixels); // ADR-2009: w = min pixels
        frame.ballFx = glm::vec4(b.glowRadius, b.sparkSpeed, b.sparkReach, b.sparkLife);
        const auto now = static_cast<float>(time.renderTime);
        const float horizon = 6.0f * std::max(b.glowLife, b.sparkLife);
        std::size_t n = 0;
        for (auto it = td.ballImpacts.rbegin(); it != td.ballImpacts.rend() && n < scene::kMaxBallImpacts; ++it) {
            const float age = now - it->time;
            if (age < 0.0f || age > horizon) continue;
            frame.ballImpacts[n++] = glm::vec4(it->position.x, it->position.y, it->time, std::abs(it->strength));
        }
        for (std::size_t i = n; i < scene::kMaxBallImpacts; ++i) frame.ballImpacts[i] = glm::vec4(0.0f);
        frame.ballFx2 = glm::vec4(static_cast<float>(n), b.sparkWidth, b.edgeBand, b.glowLife);
    }
    {
        // ADR-1151: the reflection-only bands; all zero (the gate closed) unless the scene authored them.
        const scene::ReflectionBandLanes lanes = scene::packReflectionBands(scene.environment.bands);
        frame.bandsInfo = lanes.info;
        frame.bandsSoft = lanes.soft;
        frame.bandsSoft2 = lanes.soft2;
        // ADR-1882: z (spare in the bands' lane) = 1 drops the fallback hemisphere ambient (no map, no sky)
        frame.bandsSoft2.z = scene.environment.fallbackAmbient ? 0.0f : 1.0f;
        frame.bandsRate = lanes.rate;
        frame.bands = lanes.bands;
    }
    // ADR-918: the surface fog's colour from the sky. Only when there is air to colour and the
    // scene asks; otherwise the lane is zero, `applyFog` never reads the map and the map's pass is
    // skipped, so the frame is the one every scene had before, to the bit. `y` says whether the
    // sky is actually drawn behind the world -- the map must hold what is there, and with the
    // skybox off that is the flat background colour, whatever the IBL would have shown.
    {
        const float amount = std::clamp(scene.environment.fogSky, 0.0f, 1.0f);
        drawFogSky_ = amount > 0.0f && frame.fogParams.w > 0.0f && fogSkyPipeline_ != nullptr;
        const bool skyDrawn =
            scene::skyBackgroundFor(scene.environment, ibl, skyIbl) != scene::SkyBackground::FlatColour;
        // z: the distance at which the fog is fully the sky's colour -- the scene's, or three of
        // the fog's extinction lengths (a level ray 95% fog there).
        const float extinction = frame.fogParams.w;
        const float automatic = extinction > 0.0f ? 3.0f / extinction : 0.0f;
        const float fullAt = scene.environment.fogSkyDistance > 0.0f ? scene.environment.fogSkyDistance : automatic;
        frame.fogSky = glm::vec4(drawFogSky_ ? amount : 0.0f, skyDrawn ? 1.0f : 0.0f, std::max(fullAt, 1e-3f),
                                 std::max(scene.environment.fogSkyBeyond, 0.0f)); // ADR-2108: w = sky beyond (0 = off)
        stats_.fogSkyMap = drawFogSky_;
    }
    // Effect Library Wave 2: the Stars effect's field. All zero with no live instance, which the
    // background pass reads as "draw your own fixed field", so the frame is unchanged.
    if (const world::StarField& stars = scene.stars; stars.on) {
        // x is the mode: 1 = on, 2 = on over the whole sphere (ADR-1350)
        frame.starsA = glm::vec4(stars.wholeSky ? 2.0f : 1.0f, stars.density, stars.brightness * stars.envelope,
                                 stars.magnitudeSlope);
        frame.starsB = glm::vec4(stars.colorSpread, stars.twinkle, stars.twinkleRate, stars.horizonFade);
        frame.starsC = glm::vec4(stars.band, stars.bandTilt, stars.daylight, stars.seconds);
    } else {
        frame.starsA = glm::vec4(0.0f);
        frame.starsB = glm::vec4(0.0f);
        frame.starsC = glm::vec4(0.0f);
    }
    // ADR-058: the styled hemisphere, authorable because a scene that is lit mostly by its ambient
    // needs to say how dark the side facing away from the sky is allowed to get.
    frame.styledSky = glm::vec4(scene.environment.styledSkyAmbient,
                                std::clamp(scene.environment.styledAmbientFloor, 0.0f, 1.0f));
    // ADR-1492: w = 1 when nothing reads the velocity target this frame (the live editor only, see
    // setVelocityOnDemand): the motion-blur gate below closed or its shutter at zero, and no aux debug view.
    {
        const float shutter = std::clamp(scene.camera.lens.shutterAngle, 0.0f, 360.0f) / 360.0f;
        const bool blurReads = toggles_.post && qualitySettings_.motionBlur && postOf(scene).motionBlurAmount * shutter > 1e-4f;
        velocitySkipped_ = velocityOnDemand_ && !blurReads && auxDebugView_ == AuxDebugView::None;
    }
    frame.styledGround = glm::vec4(scene.environment.styledGroundAmbient, velocitySkipped_ ? 1.0f : 0.0f);
    // ADR-055: the wind, packed once per frame. Wavenumbers are pre-divided here so no vertex ever
    // spends a divide on them, and the shadow views inherit the block verbatim.
    frame.wind = wind::packWind(scene.environment.wind);
    // ADR-133: the material tier table, as the shader reads it. A budget of kUnlimitedLocalLights
    // is written as the froxel cap rather than as 4 billion, so the float lane stays exact.
    const auto tierBudgetLane = [](std::uint32_t budget) {
        return static_cast<float>(std::min<std::uint32_t>(budget, kMaxLightsPerCluster));
    };
    frame.materialTier =
        glm::vec4(static_cast<float>(static_cast<std::uint8_t>(qualitySettings_.forcedMaterialTier)),
                  tierBudgetLane(qualitySettings_.reducedTierLocalLights),
                  tierBudgetLane(qualitySettings_.flatTierLocalLights),
                  qualitySettings_.proceduralMaterialTier < 0
                      ? -1.0f
                      : static_cast<float>(qualitySettings_.proceduralMaterialTier));
    // ---- lights, shadow views and the froxel grid (ADR-033/034) ----
    updateLights(encoder, scene, view, aspect, frame);
    frame.lightCounts.z = scene.environment.stylized ? 1.0f : 0.0f;
    frame.lightCounts.w = qualitySettings_.multiScatter ? 1.0f : 0.0f; // ADR-1818
    frame.shadowParams = glm::vec4(static_cast<float>(shadows_->resolution()), 1.5f,
                                   qualitySettings_.contactShadows && scene.environment.contactShadows // ADR-1406
                                       ? static_cast<float>(qualitySettings_.contactSteps)
                                       : 0.0f,
                                   0.6f);
    // ADR-030 audio inputs, from the analysis frame the caller passed (zero without one): the same
    // band picks as the user-shader std uniforms (engine.cpp), plus the centroid and the flux.
    if (shaderInputs != nullptr && shaderInputs->frame != nullptr) {
        const analysis::AnalysisFrame& af = *shaderInputs->frame;
        const auto band = [&af](std::size_t i) { return i < af.bandCount ? af.bands[i] : 0.0f; };
        frame.audio = glm::vec4(af.rms, band(0), band(2), band(4));
        frame.audioBands = glm::vec4(band(1), band(3), af.centroidNorm, af.flux);
        frame.beat = glm::vec4(af.beatPhase, 1.0f - af.beatPhase, std::min(1.0f, af.onsetStrength / 2.0f), 0.0f);
    }
    // ADR-896: the bar phase is the engine's (its meter, its clock -- a MIDI clock with no audio has
    // one too), not a count derived from the analysis frame here.
    if (shaderInputs != nullptr) {
        frame.beat.w = shaderInputs->barPhase;
    }
    // ---- ambient occlusion (ADR-034): sized here so the frame block can carry its resolution ----
    {
        // Musical Geography, Phase 5: an authored radius wins (metres); 0 keeps the automatic one.
        const float aoRadius = scene.environment.aoRadius > 0.0f
                                   ? std::clamp(scene.environment.aoRadius, 0.05f, 16.0f)
                                   : std::clamp(glm::length(scene.camera.target - scene.camera.position) * 0.05f,
                                                0.15f, 4.0f);
        QualitySettings aoQuality = qualitySettings_;
        aoQuality.ambientOcclusion = aoQuality.ambientOcclusion && toggles_.ao && scene.environment.ambientOcclusion;
        // ADR-2218: an offline render job's AO is stateless at every tier, so a range render that starts mid-film
        // delivers the frame the full render does. The live view and the editor keep their history.
        if (offlineDeliverable_ && !aoQuality.aoHistoryInRenders) {
            aoQuality.aoHistoryFrames = 0;
        }
        ao_->update(hdr_.width(), hdr_.height(), linearDepth_.view, prepassNormal_.view, aoQuality, time.frameIndex,
                    time.frameNonce(),
                    scene.camera.effectiveFovY(), aspect, scene.camera.nearPlane, scene.camera.farPlane,
                    aoRadius, 1.0f, scene.environment.aoFadeStart, scene.environment.aoFadeEnd);
        stats_.ao = ao_->stats();
        const bool on = ao_->active();
        frame.aoFade = glm::vec4(scene.environment.aoFadeStart, scene.environment.aoFadeEnd,
                                 std::clamp(scene.environment.horizonFill, 0.0f, 1.0f), 0.0f); // z: Phase 5 horizon fill
        frame.aoParams = glm::vec4(on ? 1.0f : 0.0f, on ? 1.0f : 0.0f,
                                   static_cast<float>(std::max(stats_.ao.width, 1u)),
                                   static_cast<float>(std::max(stats_.ao.height, 1u)));
    }
    // ---- the half-resolution directional shadow mask (ADR-087): sized here for the same reason ----
    // It reads the linear depth the prepass resolves, so it can only run when there is a prepass;
    // and the prepass only runs when something needs it, which now includes this.
    {
        // ADR-1406: the mask shades directional SHADOWS; with no directional light casting one there is nothing to mask
        // (and the mask alone would keep the depth prepass -- the whole opaque geometry drawn twice -- for nothing)
        const bool directionalCasts = std::any_of(scene.lights.begin(), scene.lights.end(), [](const scene::PunctualLight& l) {
            return l.enabled && l.type == scene::PunctualLight::Type::Directional && l.castsShadow;
        });
        shadowMask_->update(hdr_.width(), hdr_.height(), qualitySettings_, toggles_.shadowMask,
                            // ... but an exported shadow AOV (ADR-255) is asked for on its own account: it keeps its lights
                            directionalCasts || shadowMask_->exportRequested()
                                ? static_cast<std::uint32_t>(frame.lightCounts.x + 0.5f)
                                : 0u,
                            scene.camera.effectiveFovY(), aspect, scene.camera.nearPlane,
                            scene.camera.farPlane);
        stats_.shadowMask = shadowMask_->stats();
        const bool on = shadowMask_->active();
        // ADR-3376: with no mask to take the second look at the cascades, a pass of its own does.
        closeCasters_->update(hdr_.width(), hdr_.height(), qualitySettings_,
                              !on && directionalCasts && shadows_->stats().cascades > 1,
                              static_cast<std::uint32_t>(frame.lightCounts.x + 0.5f), scene.camera.effectiveFovY(), aspect,
                              scene.camera.nearPlane, scene.camera.farPlane);
        const bool close = closeCasters_->active();
        const ShadowMaskStats& read = close ? closeCasters_->stats() : stats_.shadowMask;
        frame.shadowMaskParams = glm::vec4(close ? 2.0f : on ? 1.0f : 0.0f,
                                           on || close ? static_cast<float>(read.lights) : 0.0f,
                                           static_cast<float>(std::max(read.width, 1u)),
                                           static_cast<float>(std::max(read.height, 1u)));
    }
    // ADR-207/702: the surface waves (RenderStage::Material), already resolved and packed by whoever owns the scene. The
    // renderer copies them and never resolves them -- a source is a hero name or the camera's
    // trajectory, and a renderer that knew about either would be a renderer that has to be given
    // the director.
    if (toggles_.waves) {
        const std::uint32_t effects =
            std::min<std::uint32_t>(scene.waves.count, world::kMaxGpuWaves);
        frame.waveCount = glm::vec4(static_cast<float>(effects), 0.0f, 0.0f, 0.0f);
        for (std::uint32_t i = 0; i < effects; ++i) {
            frame.waves[i] = scene.waves.effects[i];
        }
        stats_.waves = effects;
    } else {
        stats_.waves = 0;
    }
    // ADR-230: the atmospheric effects, on the same terms. `drawAtmosphere_` is read again at the
    // draw site, so the toggle removes the fragment work and the uniform content together -- an arm
    // that zeroed the counts but still ran a fullscreen draw would be measuring the wrong thing.
    drawAtmosphere_ = false;
    if (toggles_.atmospherics && scene.atmospherics.any() && draftTreatment("atmospherics") != DraftTreatment::Hidden) {
        const auto& atmos = scene.atmospherics;
        const std::uint32_t comets = std::min<std::uint32_t>(atmos.cometCount, world::kMaxGpuComets);
        const std::uint32_t auroras = std::min<std::uint32_t>(atmos.auroraCount, world::kMaxGpuAuroras);
        frame.atmosCount = glm::vec4(static_cast<float>(comets), static_cast<float>(auroras),
                                     static_cast<float>(std::max<std::uint32_t>(atmos.cometSteps, 4)), 0.0f);
        for (std::uint32_t i = 0; i < comets; ++i) {
            frame.comets[i] = atmos.comets[i];
        }
        for (std::uint32_t i = 0; i < auroras; ++i) {
            frame.auroras[i] = atmos.auroras[i];
            // ADR-1651: the live ladder's lever on the ribbons' planes; a no-op on curtains and at 1.
            world::applyAuroraStepScale(frame.auroras[i], qualitySettings_.auroraStepScale);
        }
        frame.skyGround = atmos.ground;
        stats_.comets = comets;
        stats_.auroras = auroras;
        drawAtmosphere_ = true;
    } else {
        frame.atmosCount = glm::vec4(0.0f);
        frame.skyGround = world::SkyGroundGpu{};
        stats_.comets = 0;
        stats_.auroras = 0;
    }
    gpu::writeBuffer(queue, frameUniforms_, 0, &frame, sizeof(frame));
    // Each shadow view is the same block with its own light-space matrix, so the depth-only passes
    // reuse the ordinary vertex shaders (ADR-034).
    shadows_->upload(&frame, sizeof(frame));
    // The AO output and the shadow atlas are bound through the frame group, and both change layer
    // count / target as the frame is set up.
    rebuildFrameBindGroups();
    stage(cpu.lightsMs);

    const auto waterSlotFor = [&scene](const std::string& program) -> std::uint32_t {
        for (std::size_t i = 0; i < scene.waters.size() && i < kMaxWaterMaterials; ++i) {
            if (scene.waters[i].program == program) {
                return static_cast<std::uint32_t>(i);
            }
        }
        return 0; // a water entity whose surface was not registered draws with the first one
    };

    // ---- object uniforms (one 256-byte slot per visible entity) ----
    struct DrawItem {
        std::uint32_t offset;
        const scene::Entity* entity;
        float viewDepth;
        // ADR-086: where this entity's joint palette sits in the joint buffer. A zero slice means
        // a static mesh, which is every entity in a scene with no character in it.
        SkinningRenderer::Slice skin;
        // ADR-099: which of the scene's water surfaces this entity draws with, resolved once here
        // from the material-program name rather than looked up per draw.
        std::uint32_t water = 0;
        // ADR-351: which geometry this item draws. `meshes_[entity->mesh]` unless the selector
        // chose a rung, and a pointer rather than a level index so that every draw site reads one
        // field and none of them can look the choice up a second time and get a different answer.
        const GpuMesh* geometry = nullptr;
        // ADR-3365: the index buffer every pass binds: the geometry's, or its mirrored winding.
        const wgpu::Buffer* indices = nullptr;
        std::uint8_t lodLevel = 0;
        // Effect Library Wave 2 (FXL): the owner is clipped (Dissolve, Growth), so its inside shows
        // through the holes -- drawn without back-face culling, as a double-sided material is.
        bool fxTwoSided = false;
        // ADR-1819: a glass exported BLEND (its fallback) that refracts this frame: staged and listed as opaque, so it
        // reaches the refraction phase. Where the ladder has no refraction it stays the blend it was exported as.
        bool blendGlassRefracts = false;
        [[nodiscard]] bool skinned() const { return skin.valid(); }
        // ADR-3365: whether the colour pass leaves its back faces out; the prepass asks the same.
        [[nodiscard]] bool cullsBack() const {
            // A skinned mesh's lit pipelines have no variant for an effect's holes: its back faces stay culled there.
            return cullsBackFaces(entity->material, fxTwoSided && !skinned(), blendGlassRefracts);
        }
    };
    // Which lit pipeline an entity's material asks for: opaque, opaque two-sided, blended (LitVariant's order).
    const auto litVariantOf = [](const DrawItem& item) -> std::size_t {
        const scene::Material& m = item.entity->material;
        return m.alphaMode == scene::AlphaMode::Blend ? 2u : (m.doubleSided || item.fxTwoSided) ? 1u : 0u;
    };
    std::vector<DrawItem> opaque;
    std::vector<DrawItem> grid;
    std::vector<DrawItem> blended;
    std::vector<DrawItem> water;
    // Model history belongs to the scene entity, not to whether this frame happened to submit a
    // camera or shadow draw. Advancing it for every entity prevents a moving object from carrying
    // a stale transform through several culled frames and producing a false re-entry velocity.
    prevModelsNext_.clear();
    for (const scene::Entity& entity : scene.entities) {
        prevModelsNext_.insert_or_assign(entity.name, entity.transform.matrix());
    }
    // ADR-086. Everything a skinned entity does differently at a draw site: the skinned pipeline, a
    // second dynamic offset naming its slice of the joint buffer, and the influence stream in
    // vertex slot 1. A frame with no skinned entity in it never reaches this, and records exactly
    // the command stream it recorded before skinning existed.
    const auto bindSkinned = [&](wgpu::RenderPassEncoder& rp, const DrawItem& item, const GpuMesh& mesh,
                                 const wgpu::RenderPipeline& pipeline, bool& skinnedBound) {
        rp.SetPipeline(pipeline);
        const std::array<std::uint32_t, 2> offsets = {item.offset, item.skin.offset};
        rp.SetBindGroup(1, skinning_->objectBindGroup(), static_cast<std::uint32_t>(offsets.size()),
                        offsets.data());
        rp.SetVertexBuffer(SkinningRenderer::kInfluenceSlot, mesh.skin);
        skinning_->countDraw();
        ++stats_.state.vertexBufferBinds; // the influence stream; the draw site counts slot 0
        skinnedBound = true;
    };
    // The shadow passes' candidate list. It is the opaque draw list plus the entities the *camera*
    // frustum rejected that a cascade can still see, because "off screen" is not a reason to stop
    // casting (ADR-046): a hill behind the camera throws its shadow across the frame. Camera-culled
    // candidates are added in a second pass so they can never take a uniform slot from something
    // that is actually on screen.
    std::vector<DrawItem> shadowCasters;
    // Each cascade's own frustum, built once: the entity loop uses it to decide whether an
    // off-screen caster is worth a slot, and the passes below reuse it per view.
    const auto& shadowViewList = shadows_->views();
    std::uint32_t shadowViews = toggles_.shadows && draftTreatment("shadows") != DraftTreatment::Hidden // ADR-2200
                                    ? std::min(shadows_->stats().views, kMaxShadowViews)
                                    : 0;
    std::vector<FrustumPlanes> cascadePlanes(shadowViews);
    for (std::uint32_t v = 0; v < shadowViews && v < shadowViewList.size(); ++v) {
        cascadePlanes[v] = frustumPlanes(shadowViewList[v].viewProj);
    }
    // The bounds and the second cull both moved to rendering/shadow_math.hpp, and they moved for
    // the Shadow Lab's reason rather than for tidiness: these three lambdas *were* the caster rule,
    // and a rule that lives inside a 1,450-line render function cannot be asked a question by
    // anything else. An overlay that wants to colour an entity by whether this frame made it a
    // caster had the choice of reaching into the renderer or writing the rule again, and a rule
    // written twice is one that disagrees with itself the first time somebody edits a copy (§37).
    // Now the renderer and the overlay call the same function, and it needs no device.
    const auto entityWorldBounds = [&](const scene::Entity& entity) {
        return rendering::entityWorldBounds(entity, scene.meshBounds(entity.mesh));
    };
    const std::span<const FrustumPlanes> viewPlanes(cascadePlanes.data(),
                                                    std::min(cascadePlanes.size(), shadowViewList.size()));
    // ---- ADR-351: which rung each entity draws this frame ---------------------------------------
    //
    // The selector and the importance evaluator already existed (ADR-122 / ADR-123 / ADR-124) and
    // were consumed by nothing: this is the wiring, not a second system. Three properties are worth
    // stating because each is what keeps an existing scene's frame byte-identical.
    //
    //   * The whole block is skipped unless some mesh in this scene carries a chain, and a scene
    //     only carries one if a node asked. Nothing that does not opt in reaches the selector.
    //   * The kind bands -- proxy, impostor, cull -- are switched off, because those
    //     representations are declared and not built. Without that, an entity a hundred metres away
    //     with a chain would be selected into a billboard that does not exist and would stop being
    //     drawn. The selector can therefore only return LOD0 or a rung.
    //   * `forceTopRepresentation` comes from the tier and from the scene's DetailLimits. The
    //     offline tier sets it, which is §5.9's promise that a render never inherits a realtime
    //     compromise, and `--render-limits unlimited` sets it too, because that is what the flag
    //     already means for every other ladder in the engine.
    const ViewContext lodView = [&] {
        // `fromCamera` and not a second copy of its arithmetic: `pixelsPerUnit` is the same constant
        // shaders/cull.wgsl packs into cameraPos.w, and two subsystems disagreeing about how big
        // something is on screen is a defect that shows up as a seam between a scatter and the
        // hand-placed copy of the same asset (ADR-122's own warning).
        ViewContext v = ViewContext::fromCamera(scene.camera, hdr_.width(), hdr_.height());
        // A frozen view chooses rungs from where the camera was told to stay, not from where it is.
        // Everything else downstream reads `view` and `proj`; a selector reading scene.camera would
        // be the one subsystem disagreeing about where the frame is drawn from.
        if (!toggles_.cameraMotion) {
            v.cameraPosition = frozenCameraPosition_;
            v.viewProjection = proj * view;
        }
        return v;
    }();
    RepresentationPolicy lodPolicy = RepresentationPolicy::forTier(tier_);
    // Negative rather than zero: a projected radius is never negative, and an entity behind the
    // camera has a radius of exactly zero, which a threshold of zero would read as "small enough to
    // cull". An off-screen shadow caster demoted to a representation that does not exist is a
    // shadow that disappears, and it would have been reached by a comparison that looks disabled.
    lodPolicy.proxyRadius = -1.0f;
    lodPolicy.impostorRadius = -1.0f;
    lodPolicy.cullRadius = -1.0f;
    if (!scene.detailLimits.proceduralLodRungs) {
        lodPolicy.forceTopRepresentation = true;
    }
    entityLod_ = EntityLodStats{};
    // The selector remembers last frame's choice per *entity index*, so a renumbered entity list
    // would have it reading one object's history against another -- the derived-copy defect this
    // engine has found nine of. `uploadMeshes` resets it when the geometry changes, which covers
    // most rebuilds; this covers the rest, because a flatten can reorder entities without touching
    // a mesh. Cheap, and it fails towards forgetting rather than towards remembering wrongly.
    if (scene.identity != lodSceneIdentity_ || scene.entities.size() != lodEntityCount_) {
        representation_.reset();
        lodSceneIdentity_ = scene.identity;
        lodEntityCount_ = scene.entities.size();
    }
    // Returns the geometry to draw for one entity, and records what it decided.
    const auto chooseGeometry = [&](const scene::Entity& entity,
                                    std::size_t thisEntity) -> const GpuMesh* {
        const GpuMesh* source = &meshes_[entity.mesh];
        if (!anyMeshLod_ || entity.mesh >= meshLods_.size()) {
            return source;
        }
        const GpuMeshLod& chain = meshLods_[entity.mesh];
        if (chain.levels.empty()) {
            return source;
        }
        ++entityLod_.drawables;
        const auto& [lo, hi] = scene.meshBounds(entity.mesh);
        const glm::mat4 model = entity.transform.matrix();
        const glm::vec3 centre = glm::vec3(model * glm::vec4((lo + hi) * 0.5f, 1.0f));
        // The world-space radius of the mesh's bounding sphere under this instance's transform.
        // Taken from the transformed corners rather than from `length(hi - lo) * 0.5 * scale`,
        // because a non-uniform scale makes those two different numbers and the corners are the
        // one that is right.
        float radius = 0.0f;
        for (int corner = 0; corner < 8; ++corner) {
            const glm::vec3 p{(corner & 1) != 0 ? hi.x : lo.x, (corner & 2) != 0 ? hi.y : lo.y,
                              (corner & 4) != 0 ? hi.z : lo.z};
            radius = std::max(radius, glm::length(glm::vec3(model * glm::vec4(p, 1.0f)) - centre));
        }
        const float areaScale = scene::MeshMetrics::areaScale(entity.transform.scale);
        ImportanceInput in;
        in.center = centre;
        in.radius = radius;
        in.surfaceArea = chain.rungs.front().surfaceArea * areaScale;
        in.triangles = chain.rungs.front().triangles;
        // ADR-1097: a hero (inferred from Composition::heroes(), or a node marked so) keeps the policy's hero floor.
        in.hero = entity.importance == scene::Importance::Hero;
        const ImportanceRecord record =
            ImportanceEvaluator::evaluate(lodView, in, static_cast<std::uint32_t>(thisEntity));
        // The rungs, at this instance's scale. Rebuilt per entity because two instances of one mesh
        // at different scales cost differently, which is the whole of what px/triangle measures.
        std::vector<LodRung> rungs = chain.rungs;
        // The largest axis scale for the error, not the area scale: a deviation is a distance and
        // it grows by whichever axis stretches it most. Taking the smaller number would understate
        // the error of a non-uniformly scaled instance, and understating the error is the one
        // direction this must never fail in.
        const float lengthScale = std::max({std::abs(entity.transform.scale.x),
                                            std::abs(entity.transform.scale.y),
                                            std::abs(entity.transform.scale.z)});
        for (LodRung& rung : rungs) {
            rung.surfaceArea *= areaScale;
            rung.error *= lengthScale;
        }
        RepresentationPolicy policy = lodPolicy;
        policy.hysteresis = chain.hysteresis;
        if (chain.maxScreenError >= 0.0f) {
            policy.maxScreenError = chain.maxScreenError;
        }
        // ADR-1094: the live LOD bias. More screen error allowed is a coarser rung sooner; a hero is exempt, a
        // background node takes it harder (scene::importanceLeverWeight).
        if (qualitySettings_.lodBias != 1.0f) {
            const float weight = scene::importanceLeverWeight(entity.importance);
            policy.maxScreenError *= std::max(0.25f, 1.0f + (qualitySettings_.lodBias - 1.0f) * weight);
        }
        const RepresentationChoice choice = representation_.select(record, rungs, policy);
        // The kinds that are not built map to the coarsest rung rather than to nothing. They cannot
        // be reached with the radii zeroed above; this is the belt to that brace, and it fails
        // towards drawing the object.
        std::size_t level = choice.kind == Representation::FullMesh ? 0
                            : choice.kind == Representation::MeshLod ? choice.lodLevel
                                                                     : chain.levels.size();
        level = std::min(level, chain.levels.size());
        entityLod_.changed += choice.changed ? 1u : 0u;
        entityLod_.held += choice.held ? 1u : 0u;
        entityLod_.sourceTriangles += chain.rungs.front().triangles;
        entityLod_.drawnTriangles += chain.rungs[level].triangles;
        if (level < entityLod_.rungCounts.size()) {
            ++entityLod_.rungCounts[level];
        }
        if (level == 0) {
            return source;
        }
        ++entityLod_.demoted;
        return &chain.levels[level - 1];
    };

    std::uint32_t objectIndex = 0;
    // ADR-3150: the programs with a marched relief this frame (a terrain's height-mapped ground), by name.
    std::vector<std::pair<std::string_view, glm::vec4>> reliefs;
    for (const scene::MaterialProgram& mp : scene.materialPrograms) {
        if (const glm::vec4 packed = packRelief(mp.relief, qualitySettings_); packed.x > 0.0f) {
            reliefs.emplace_back(mp.name, packed);
        }
    }
    // ADR-1819: whether a glass refracts this frame (the ladder's refraction, and pipelines that have not failed).
    const bool glassRefracts = qualitySettings_.refraction && !entityRefractFailed_;
    // Writes one 256-byte object slot and returns the draw item, or nothing when the budget is
    // spent. Shared by the camera pass and the shadow-only pass so the two cannot describe the
    // same entity differently.
    const auto makeItem = [&](const scene::Entity& entity, std::size_t thisEntity,
                              bool shadowOnly = false) -> std::optional<DrawItem> {
        // A backstop, not the budget: ensureObjectCapacity() above sized the buffer for every
        // drawable entity in the scene, so this only fires if that arithmetic and this loop
        // disagree -- and then it drops a draw rather than writing past the staging mirror.
        if (objectIndex >= objectCapacity_) {
            return std::nullopt;
        }
        const scene::Material* material = &entity.material;
        scene::Material substitute;
        if (const MaterialCheck check = checkMaterial(entity.material); !check.ok) {
            // Named, with the value, and once per entity per frame rather than per draw: a guard
            // that floods the log is a guard people turn off.
            log::warn("scene render: entity '{}' has a non-finite material ({} = {}); drawing it in "
                      "magenta instead",
                      entity.name, check.field, check.value);
            substitute.baseColor = glm::vec3(1.0f, 0.0f, 1.0f);
            substitute.roughness = 1.0f;
            substitute.metallic = 0.0f;
            substitute.alphaMode = scene::AlphaMode::Opaque;
            material = &substitute;
        }
        const auto& m = *material;
        ObjectUniforms obj{};
        obj.model = entity.transform.matrix();
        obj.normalMatrix = glm::transpose(glm::inverse(obj.model));
        // Velocity needs last frame's matrix; keyed by name so reordering entities cannot make an
        // object inherit another's motion (ADR-035).
        {
            const auto previous = prevModels_.find(entity.name);
            obj.prevModel = previous != prevModels_.end() ? previous->second : obj.model;
        }
        obj.baseColor = glm::vec4(m.baseColor, m.opacity);
        obj.emissive = glm::vec4(m.emissiveColor, m.emissiveIntensity);
        obj.material = glm::vec4(m.roughness, m.metallic, m.normalScale, m.occlusionStrength);
        // ADR-903: the owning node's emissiveBoost, applied after the program. No hue lane here.
        obj.emission = glm::vec4(entity.emissionGain, 0.0f, 0.0f, 0.0f);
        {
            const auto toon = packToon(m.toon); // ADR-1071
            obj.toon0 = toon[0];
            obj.toon1 = toon[1];
            obj.toon2 = toon[2];
        }
        obj.optics = packOptics(m); // ADR-1143
        {
            // ADR-1819: an entity's refraction lanes (an imported glass, or a material that asks). Zero for every
            // material without refraction, the bytes from before ADR-1819.
            const PackedRefraction refraction = packRefraction(m, qualitySettings_.refractionDispersion);
            obj.refraction0 = refraction.lane0;
            obj.refraction1 = refraction.lane1;
        }
        std::uint32_t mask = 0;
        auto has = [&](const scene::TextureRef& ref) {
            return ref.valid() && ref.texture < textures_.size() && textures_[ref.texture].valid();
        };
        if (has(m.baseColorTexture)) mask |= 1;
        if (has(m.metallicRoughnessTexture)) mask |= 2;
        if (has(m.normalTexture)) mask |= 4;
        if (has(m.emissiveTexture)) mask |= 8;
        if (has(m.occlusionTexture)) mask |= 16;
        obj.height = packHeight(m, qualitySettings_, has(m.heightTexture)); // ADR-3147
        if (obj.height.x > 0.0f) {
            mask |= kHeightTextureBit;
        } else if (!reliefs.empty() && !m.program.empty()) { // ADR-3150: the lane is free; a relief takes it
            for (const auto& [name, packed] : reliefs) {
                if (name == m.program) {
                    obj.height = packed;
                    mask |= kReliefTextureBit;
                    break;
                }
            }
        }
        obj.flags = glm::vec4(static_cast<float>(m.alphaMode), m.alphaCutoff, m.unlit ? 1.0f : 0.0f,
                              static_cast<float>(mask));
        // ADR-086: a skinned entity only counts as one if its mesh carries influences and the
        // scene posed its rig. Anything short of that draws as the static mesh it is.
        SkinningRenderer::Slice skin;
        if (toggles_.animation && entity.rig != scene::kInvalidRig && entity.mesh < meshes_.size() &&
            meshes_[entity.mesh].skin) {
            skin = skinning_->slice(entity.rig);
        }
        // x = the ADR-030 `objectId` input; y = material id and z = bloom weight feed the
        // identifier and emission targets (ADR-035); w = the joint count, which is how the skinned
        // vertex stage finds the previous frame's half of its palette slice.
        // Tagged as an entity id, so the picker knows which numbering to resolve it against; the
        // material programs' `objectId` input is the untagged index and the shader strips it back.
        obj.ids = glm::vec4(
            static_cast<float>(scene::packPickId(scene::PickSpace::Entity, thisEntity)),
            static_cast<float>(thisEntity + 1), 1.0f,
                            static_cast<float>(skin.jointCount));
        // Morph targets: where the mesh's offsets and its run's active targets are (zero: no morph branch).
        if (skin.valid() && entity.morphFirst != scene::Entity::kNoMorph) {
            obj.morph = skinning_->morphLane(scene, entity, skin);
        }
        // ADR-360: the wind body, if this mesh is part of one. Everything here is the body's, not
        // the mesh's, so five meshes of one tree hand the shader identical numbers and cannot come
        // apart at the joints between them. Off (strength 0) leaves all three lanes zero and the
        // vertex stage returns before it reads them.
        if (entity.wind.active()) {
            const scene::Entity::WindBody& w = entity.wind;
            obj.windOrigin = glm::vec4(w.origin, 1.0f / std::max(w.height, 1e-3f));
            obj.windShape = glm::vec4(1.0f / std::max(w.radius, 1e-3f), w.strength, w.branch, w.foliage);
            obj.windTune = glm::vec4(w.trunk, w.flutter, w.lag, windPrevTime_);
        }
        if (entity.press.give > 0.0f) { // ADR-3235
            obj.press = glm::vec4(entity.press.give * entity.sway.motion.givesWay, obj.model[3].y + entity.press.rootAbove, entity.press.height, 0.0f);
            obj.pressRoot = glm::vec4(obj.model[3].x + entity.press.rootAside.x, obj.model[3].z + entity.press.rootAside.y, entity.press.halfWidth, 0.0f);
        }
        obj.press.w = entity.unmarked ? 1.0f : 0.0f; // ADR-3247
        // A model swaying as one tree: the species response, once per draw, and the model's shared frame.
        if (entity.sway.active && entity.sway.motion.active() && scene.environment.wind.active()) {
            const scene::Entity::Sway& sw = entity.sway;
            const wind::MotionResponse r = wind::motionResponse(scene.environment.wind, sw.motion);
            obj.swayRoot = glm::vec4(sw.root, sw.height);
            obj.swayGain = glm::vec4(r.steadyGain, r.gustGain, r.flutterGain, 1.0f);
            obj.swayTiming = glm::vec4(r.swayDelay, r.flutterOmega, r.bendCurve, r.bendLimit);
            obj.swayRandom = glm::vec4(sw.random.x, sw.random.y, sw.random.z, r.amplitudeVariance);
            obj.windTune.w = windPrevTime_; // the previous frame's time, for the velocity target
        }
        // ADR-376: the energy shares the wind body's frame, so it is only meaningful when that
        // frame exists -- an energy pulse needs to know where the root and the crown are.
        if (entity.energy.active() && entity.wind.height > 0.0f) {
            const scene::Entity::TreeEnergy& e = entity.energy;
            if (!entity.wind.active()) {
                // The body's frame without its motion: a tree can conduct while standing still.
                obj.windOrigin = glm::vec4(entity.wind.origin, 1.0f / std::max(entity.wind.height, 1e-3f));
                obj.windShape.x = 1.0f / std::max(entity.wind.radius, 1e-3f);
            }
            obj.energy0 = glm::vec4(e.intensity, e.pulseSpeed, std::max(e.pulseWidth, 1e-3f), e.propagation);
            obj.energy1 = glm::vec4(e.root, e.trunk, e.branch, e.canopy);
            obj.energy2 = glm::vec4(e.noiseAmount, e.noiseScale, e.noiseSpeed, e.bloom);
            obj.energy3 = glm::vec4(e.shimmer, e.shimmerSpeed, e.shimmerScale, e.shimmerVariation);
            obj.energyA = glm::vec4(e.colorNear, 0.0f);
            obj.energyB = glm::vec4(e.colorFar, 0.0f);
        }
        // ADR-703 (FXL): the entity's effect lanes, copied from its owner's record -- the inline
        // pair every draw reads, and the record index the shader follows for the rest. An entity no
        // lane effect touches keeps both zero.
        bool fxTwoSided = false;
        if (const std::uint32_t record = scene.entityFx.recordFor(thisEntity);
            record != 0 && record < scene.entityFx.records.size() && record < entityFxCapacity_) {
            obj.fxA = scene.entityFx.records[record].lanes[world::kFxLaneA];
            obj.fxB = scene.entityFx.records[record].lanes[world::kFxLaneB];
            // Wave 2: the previous frame's time, which `vs_entity` evaluates the displacement at for
            // the velocity target -- the lane mesh wind already carries it in (gated there by
            // `windShape.y`, so writing it on a windless draw changes nothing).
            obj.windTune.w = windPrevTime_;
            fxTwoSided = (static_cast<std::uint32_t>(obj.fxA.z + 0.5f) & world::kFxClip) != 0;
        }
        // ADR-1819: a BLEND-exported glass that refracts draws as the opaque glass it is (its alpha was the fallback for
        // a viewer without transmission): full alpha, no blend dither in its depth. Skinned glass is not refracted.
        const bool blendGlassRefracts = glassRefracts && m.alphaMode == scene::AlphaMode::Blend &&
                                        m.refraction.transmission > 0.0f && !skin.valid() &&
                                        entity.surfaceShader == 0; // ADR-3345
        // ADR-1873: the world-space data mosh's targets (and their echo copies). Zero for everything else.
        if (entity.corruptTarget) {
            obj.corrupt = glm::vec4(1.0f, static_cast<float>(entity.corruptEcho), 0.0f, 0.0f);
        }
        if (blendGlassRefracts) {
            obj.flags.x = static_cast<float>(scene::AlphaMode::Opaque);
            obj.baseColor.a = 1.0f;
        }
        const std::uint32_t offset = objectIndex * kObjectStride;
        std::memcpy(objectStaging_.data() + offset, &obj, sizeof(obj));
        const float depth = -(view * glm::vec4(entity.transform.position, 1.0f)).z;
        if (diagnosticRecordsBuilt_) {
            RenderObjectDiagnostic& diagnostic = diagnosticFrame_.objects[thisEntity];
            diagnostic.objectSlot = objectIndex;
            diagnostic.bufferOffset = offset;
            diagnostic.submitted = true;
            diagnostic.cullReason = "submitted";
        }
        ++objectIndex;
        DrawItem out{.offset = offset, .entity = &entity, .viewDepth = depth, .skin = skin};
        out.fxTwoSided = fxTwoSided;
        out.blendGlassRefracts = blendGlassRefracts;
        // A skinned mesh never has a chain (the builder declines them: every level re-orders the
        // vertex buffer and MeshData::skin is parallel to the one it came from), so this asks only
        // for static geometry and the skinned path is untouched.
        // A skinned mesh never has a chain, and an entity the camera cannot see is drawing only
        // into a shadow map: its projected radius is measured against a frustum it is not in, so
        // there is no screen size to choose a rung by and LOD0 is the only honest answer.
        out.geometry = (skin.valid() || shadowOnly) ? &meshes_[entity.mesh]
                                                    : chooseGeometry(entity, thisEntity);
        out.lodLevel = 0;
        if (out.geometry != &meshes_[entity.mesh] && entity.mesh < meshLods_.size()) {
            const GpuMeshLod& chain = meshLods_[entity.mesh];
            for (std::size_t k = 0; k < chain.levels.size(); ++k) {
                if (&chain.levels[k] == out.geometry) {
                    out.lodLevel = static_cast<std::uint8_t>(k + 1);
                    break;
                }
            }
        }
        out.indices = mirrors(obj.model) ? &mirroredIndices(scene, entity.mesh, *out.geometry) : &out.geometry->indices;
        return out;
    };
    std::size_t entityIndex = 0;
    // ADR-1095: the shadow-caster floor. A non-hero caster whose bounding sphere is smaller on the camera's view than
    // `shadowCasterMinPixels` (scaled by its importance) is not offered to the shadow views. Off by default (0).
    // ADR-2201: in Draft with the crowd Reduced, a non-hero skinned entity is not offered to the shadow views either. It
    // still draws, is posed exactly as in Full and receives shadow; only its own shadow goes.
    const bool crowdCastsNoShadow = draftTreatment("crowd") == DraftTreatment::Reduced;
    const float crowdSkipDistance =
        crowdCastsNoShadow && scene.detailLimits.draftCrowd.on ? scene.detailLimits.draftCrowd.cullDistance : 0.0f;
    const auto belowCasterFloor = [&](const scene::Entity& entity) {
        if (crowdCastsNoShadow && entity.rig != scene::kInvalidRig &&
            scene::importanceLeverWeight(entity.importance) > 0.0f) {
            return true;
        }
        const float floorPx = qualitySettings_.shadowCasterMinPixels * scene::importanceLeverWeight(entity.importance);
        if (floorPx <= 0.0f || entity.mesh >= meshes_.size()) {
            return false;
        }
        const auto& [lo, hi] = scene.meshBounds(entity.mesh);
        const glm::mat4 model = entity.transform.matrix();
        const glm::vec3 centre = glm::vec3(model * glm::vec4((lo + hi) * 0.5f, 1.0f));
        const float scale = std::max({std::abs(entity.transform.scale.x), std::abs(entity.transform.scale.y),
                                      std::abs(entity.transform.scale.z)});
        const float radius = glm::length(hi - lo) * 0.5f * scale;
        const float distance = glm::length(centre - lodView.cameraPosition);
        if (distance <= radius) {
            return false; // the camera is inside it
        }
        const bool below = radius * lodView.pixelsPerUnitAt(distance) < floorPx;
        if (below) {
            ++stats_.shadows.castersBelowFloor;
        }
        return below;
    };
    stats_.shadows.castersBelowFloor = 0;
    for (const auto& entity : scene.entities) {
        const std::size_t thisEntity = entityIndex++;
        // A frozen view cannot trust a cull decided against a camera that has since moved: the
        // verdict on the entity is about a frustum this frame is not drawing. So freezing the view
        // ignores it, which is what makes the freeze self-consistent rather than a view held over a
        // set of objects chosen for somewhere else.
        const bool trustCull = toggles_.culling && toggles_.cameraMotion;
        if (!drawable(entity) || (entity.cameraCulled && trustCull)) {
            continue;
        }
        // ADR-2470: in Draft with the crowd Reduced a non-hero skinned entity beyond the crowd's cull distance is not
        // drawn (its rig is held there, and it casts no shadow in Draft). `draftCrowd.on` is set by the live editor
        // only, so a render never takes this.
        if (crowdSkipDistance > 0.0f && entity.rig != scene::kInvalidRig &&
            scene::importanceLeverWeight(entity.importance) > 0.0f &&
            glm::distance(lodView.cameraPosition, entity.transform.position) > crowdSkipDistance) {
            continue;
        }
        const auto item = makeItem(entity, thisEntity);
        if (!item) {
            log::warn("more than {} visible entities; extra entities skipped", objectCapacity_);
            break;
        }
        if (entity.style == scene::MeshStyle::Grid) {
            grid.push_back(*item);
        } else if (entity.style == scene::MeshStyle::Water) {
            if (!toggles_.water || waterHidden) {
                continue;
            }
            DrawItem w = *item;
            w.water = waterSlotFor(entity.material.program);
            // Every water chunk of a terrain shares the node's transform, so `makeItem`'s depth --
            // the origin's -- is the same number for all of them and sorts nothing. The chunk's own
            // centre is the key that means anything here. Chunks tile a plane and rarely overlap on
            // screen, but a river seen across a pond at a grazing angle does, and two blended
            // surfaces composited in the wrong order is a seam that only appears from one place.
            const auto& [lo, hi] = scene.meshBounds(entity.mesh);
            const glm::vec3 centre = glm::vec3(entity.transform.matrix() * glm::vec4((lo + hi) * 0.5f, 1.0f));
            w.viewDepth = -(view * glm::vec4(centre, 1.0f)).z;
            water.push_back(w);
        } else if (entity.material.alphaMode == scene::AlphaMode::Blend && !item->blendGlassRefracts) {
            if (!toggles_.transparency) {
                continue;
            }
            blended.push_back(*item);
            // A blended body still casts, and it casts *less* the more transparent it is.
            //
            // It used to cast nothing: this arm ended at the line above, and only the `else`
            // below ever reached `shadowCasters`. That was survivable while "blended" meant a
            // pane of glass or a leaf card, and stopped being survivable when ADR-385 gave the
            // engine a fade -- a node under 1.0 opacity is *promoted* to Blend for the frames it
            // is fading, so the abducted animal left the caster list on the first frame of its
            // dissolve and its shadow vanished a second before it did. Measured on the shipped
            // film: `shadows.entityDraws` fell 31 -> 30 at t = 13.717 s, at an opacity of 0.998,
            // and the body was not gone until 14.85 s.
            //
            // The depth pass does the proportioning (`fs_depth` in pbr.wgsl discards an ordered
            // fraction of the texels), so what is decided here is only whether the caster is
            // offered at all -- and that question is asked of `casterEligibility`, the same
            // function the Shadow Lab's diagnostic asks, rather than of a second copy of the rule
            // written out here. The header above it says why: two copies of this test in two
            // files is how a diagnostic and the pass it describes come to disagree about one
            // entity. A body at zero opacity comes back excluded, which is right twice over --
            // there is nothing to cast, and the dither would discard every fragment anyway.
            if (casts(casterEligibility(entity)) && !belowCasterFloor(entity)) {
                shadowCasters.push_back(*item);
            }
        } else {
            opaque.push_back(*item);
            if (entity.castsShadow && !belowCasterFloor(entity)) {
                shadowCasters.push_back(*item);
            }
        }
    }
    // Second pass: casters the camera cannot see. Culling them here rather than leaving them out
    // of the scene is the whole point -- the cascade's frustum is the right test, and it is the one
    // being applied.
    entityIndex = 0;
    for (const auto& entity : scene.entities) {
        const std::size_t thisEntity = entityIndex++;
        if (!entity.cameraCulled || !drawable(entity)) {
            continue;
        }
        const CasterState state = casterState(entity, scene.meshBounds(entity.mesh), viewPlanes);
        if (casts(state) && belowCasterFloor(entity)) {
            continue;
        }
        if (!casts(state)) {
            // Only the second cull's own rejections are counted here. An entity the scene already
            // said does not cast was never a candidate, and counting it as "culled by a cascade"
            // would inflate the one number that says whether the second cull is earning its keep.
            if (state == CasterState::OutsideEveryView) {
                ++stats_.shadows.entitiesCulled;
            }
            continue;
        }
        const auto item = makeItem(entity, thisEntity, /*shadowOnly=*/true);
        if (!item) {
            break; // the camera's own entities have the slots; nothing more to say about it
        }
        shadowCasters.push_back(*item);
    }
    // ADR-1096: nothing visible is lit, so nothing reads a shadow map. A scene with no authored light gets the default
    // key light (scene::defaultKeyLight), and it casts: an all-unlit scene paid 1-3 ms for cascades no pixel sampled
    // (the Sonic Abstract art pass's finding). Skipped only when every camera-visible entity, every procedural and
    // every SDF material is unlit AND the volume did not march last frame (the march reads the key light's shadow for
    // its shafts). The light keeps its slot; the next frame with anything lit renders the views again.
    stats_.shadows.skippedNothingLit = false;
    if (shadowViews > 0) {
        const auto litItem = [](const DrawItem& d) { return d.entity != nullptr && !d.entity->material.unlit; };
        bool anyLit = std::any_of(opaque.begin(), opaque.end(), litItem) ||
                      std::any_of(blended.begin(), blended.end(), litItem) ||
                      std::any_of(grid.begin(), grid.end(), litItem) || !water.empty() || stats_.volume.steps > 0 ||
                      VolumeRenderer::enabled(scene);
        for (const auto& p : scene.procedurals) {
            anyLit = anyLit || !p.material.unlit;
        }
        for (const auto& s : scene.sdfs) {
            anyLit = anyLit || !s.material.unlit;
        }
        if (!anyLit) {
            shadowViews = 0;
            shadowCasters.clear();
            stats_.shadows.skippedNothingLit = true;
        }
    }
    stats_.shadowCasters = static_cast<std::uint32_t>(shadowCasters.size());
    stats_.shadows.entityCasters = stats_.shadowCasters;
    hashDiagnosticFrame(diagnosticFrame_);
    if (!diagnosticEntity_.empty()) {
        if (const RenderObjectDiagnostic* current = diagnosticObject(diagnosticEntity_); current != nullptr) {
            const bool cameraChanged = !nearlyEqual(diagnosticFrame_.cameraPosition, previousDiagnosticFrame_.cameraPosition) ||
                                       !nearlyEqual(diagnosticFrame_.view, previousDiagnosticFrame_.view) ||
                                       !nearlyEqual(diagnosticFrame_.projection, previousDiagnosticFrame_.projection);
            const bool objectChanged = !previousDiagnosticObject_.has_value() ||
                                       !nearlyEqual(current->worldPosition, previousDiagnosticObject_->worldPosition) ||
                                       !nearlyEqual(current->worldMatrix, previousDiagnosticObject_->worldMatrix) ||
                                       current->cameraCulled != previousDiagnosticObject_->cameraCulled ||
                                       current->submitted != previousDiagnosticObject_->submitted ||
                                       current->objectSlot != previousDiagnosticObject_->objectSlot ||
                                       current->finite != previousDiagnosticObject_->finite;
            if (cameraChanged || objectChanged || !current->finite) {
                log::debug("renderer diagnostic '{}' frame {} world=({:.5f}, {:.5f}, {:.5f}) camera=({:.5f}, {:.5f}, {:.5f}) slot={} visible={} culled={} submitted={} finite={}",
                           current->name, time.frameIndex, current->worldPosition.x, current->worldPosition.y,
                           current->worldPosition.z, diagnosticFrame_.cameraPosition.x, diagnosticFrame_.cameraPosition.y,
                           diagnosticFrame_.cameraPosition.z, current->objectSlot, current->visible,
                           current->cameraCulled, current->submitted, current->finite);
            }
            previousDiagnosticObject_ = *current;
            previousDiagnosticFrame_ = diagnosticFrame_;
        }
    } else {
        previousDiagnosticObject_.reset();
    }
    if (objectIndex > 0) {
        gpu::writeBuffer(queue, objectUniforms_, 0, objectStaging_.data(),
                          static_cast<std::size_t>(objectIndex) * kObjectStride);
    }
    std::stable_sort(blended.begin(), blended.end(),
                     [](const DrawItem& a, const DrawItem& b) { return a.viewDepth > b.viewDepth; });
    std::stable_sort(water.begin(), water.end(),
                     [](const DrawItem& a, const DrawItem& b) { return a.viewDepth > b.viewDepth; });
    prevModels_.swap(prevModelsNext_);
    prevModelsNext_.clear();

    TonemapUniforms tonemap{};
    tonemap.exposure = scene.environment.brightness;
    tonemap.operatorId = static_cast<float>(postOf(scene).tonemap);
    tonemap.vignette = postOf(scene).vignette;
    tonemap.grain = postOf(scene).grain;
    tonemap.size[0] = static_cast<float>(hdr_.width());
    tonemap.size[1] = static_cast<float>(hdr_.height());
    tonemap.seed = static_cast<float>(time.frameNonce() % 1024);
    tonemap.chromaRetention = postOf(scene).chromaRetention;
    // ADR-1607: the upscaler runs only when the scene target is smaller than the output; at a matched size the fetch
    // is the bilinear one (byte-identical).
    tonemap.upscale[0] = qualitySettings_.spatialUpscaler && (hdr_.width() < target.width || hdr_.height() < target.height) ? 1.0f
                                                                                                             : 0.0f;
    tonemap.upscale[1] = postOf(scene).upscaleSharpness; // ADR-1613: a post parameter
    tonemap.upscale[2] = postOf(scene).dither;           // ADR-1977
    gpu::writeBuffer(queue, tonemapUniforms_, 0, &tonemap, sizeof(tonemap));

    stats_.drawCalls = 0;
    stats_.waterBlendedCopyDraws = 0; // ADR-2022
    stats_.tracedOpaque = traced;     // ADR-2254
    stats_.triangles = 0;
    stats_.entities = objectIndex;
    stats_.lights = lightCount;
    stats_.ibl = ibl;
    stage(cpu.objectsMs);

    // ---- fields (ADR-025): the per-frame field block shared by particles and procedurals ----
    fields_->update(scene.fields, time.renderTime);
    stats_.fieldAudio = fields_->audioStats();
    // ---- material programs (ADR-030): packed after the fields so Field ops resolve to slots ----
    uploadProgramTextures(scene); // ADR-1642: before the packing resolves each texture op's layer
    materialPrograms_->update(scene.materialPrograms, fields_.get(), [this](const scene::MaterialTexture& t) {
        const auto it = programTextureLayers_.find(scene::materialTextureKey(t));
        return it != programTextureLayers_.end() ? it->second : -1;
    });
    if (!scene.programTextures.empty()) {
        warnUntexturedPaths(scene); // ADR-1642
    }
    // The tonemap pipeline is created on the frame's way out, and its creation waits for its compile. Metal compiles
    // pipelines in the order they are asked for, so a first frame that started the compiled-materials variants below
    // and only then asked for it made the frame loop wait for every one of them -- seconds, cold -- though they are
    // meant to compile in the background. Asked for first, it is one short compile and the variants queue behind it.
    if (const auto tonemap = tonemapPipelineFor(target.format); !tonemap) {
        return std::unexpected(tonemap.error());
    }
    // ADR-1493: the procedural lit pass's compiled-materials variant follows the programs' structure; ADR-1812: so do
    // the entity, skinned and SDF paths' variants.
    {
        const std::span<const scene::MaterialProgramGpu> programs(materialPrograms_->block().programs,
                                                                  materialPrograms_->count());
        const bool suppressed = qualitySettings_.materialProgramsInterpreted; // ADR-1812's diagnostic arm
        procedurals_->setCompiledMaterialsSuppressed(suppressed);
        skinning_->setCompiledMaterialsSuppressed(suppressed);
        procedurals_->noteMaterialPrograms(programs);
        // ADR-1815: the lit features the frame's entity draws can reach; the `generallit` arm keeps them all.
        std::vector<std::pair<std::uint32_t, const scene::Entity*>> litItems;
        litItems.reserve(opaque.size() + blended.size());
        for (const auto* list : {&opaque, &blended}) {
            for (const DrawItem& item : *list) {
                litItems.emplace_back(item.offset, item.entity);
            }
        }
        if (scene.identity != litFeaturesScene_) {
            litFeaturesScene_ = scene.identity;
            litFeaturesSeen_ = 0;
        }
        litFeaturesSeen_ |= foreseenLit_;
        litFeaturesSeen_ |= litFeaturesInUse(scene, frame, litItems,
                                             static_cast<std::uint32_t>(frame.lightCounts.y + 0.5f));
        const std::uint32_t litFeatures = qualitySettings_.litGeneral ? kAllLitFeatures : litFeaturesSeen_;
        stats_.litFeatures = litFeatures;
        if (entityMaterials_) {
            entityMaterials_->setSuppressed(suppressed);
            entityMaterials_->note(programs, litFeatures);
        }
        skinning_->noteMaterialPrograms(programs, litFeatures);
        sdfs_->noteMaterialPrograms(programs);
        if (compiledMode_ == CompiledMaterialsMode::Blocking) {
            // ADR-1812: an offline frame is drawn compiled or not at all -- never the interpreter on some frames and
            // the variant on others, which would make a render depend on how fast Dawn's workers were.
            const auto start = std::chrono::steady_clock::now();
            while (procedurals_->pendingCompiles() > 0 &&
                   std::chrono::steady_clock::now() - start < std::chrono::minutes(10)) {
                context_.processEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (entityMaterials_) {
                entityMaterials_->waitUntilReady();
            }
            skinning_->waitForCompiledMaterials();
            sdfs_->waitForCompiledMaterials();
        }
        if (surfaceShaders_) { // ADR-3345
            std::map<std::uint32_t, std::uint32_t> used;
            for (const auto* list : {&opaque, &blended}) {
                for (const DrawItem& item : *list) {
                    if (item.entity->surfaceShader != 0 && !item.skinned()) {
                        used[item.entity->surfaceShader] |= 1u << litVariantOf(item);
                    }
                }
            }
            surfaceShaders_->sync(layerSet, used, compiledMode_ != CompiledMaterialsMode::Async);
            if (compiledMode_ != CompiledMaterialsMode::Async) {
                if (const std::string why = surfaceShaders_->failure(); !why.empty()) {
                    return fail("surface shader {}", why);
                }
            }
        }
        // Mesh-mode SDF objects draw through the entity lit pipelines (ADR-027), so they take the variant too.
        const wgpu::RenderPipeline cull = entityMaterials_ ? entityMaterials_->pipeline(0) : wgpu::RenderPipeline{};
        const wgpu::RenderPipeline noCull = entityMaterials_ ? entityMaterials_->pipeline(1) : wgpu::RenderPipeline{};
        sdfs_->setMeshPipelines(cull ? cull : litOpaqueCull_, noCull ? noCull : litOpaqueNoCull_);
    }
    // ---- splines (ADR-026): the sample tables, re-uploaded only when a spline changed ----
    splines_->update(scene.splines);
    stage(cpu.fieldsMs);
    // ---- simulated grid fields (ADR-032): fixed sub-steps into the shared grid table ----
    simulation_->update(encoder, scene, time, fields_.get());
    stats_.simulation = simulation_->stats();
    stage(cpu.simulationMs);

    // Ambient occlusion and the contact-shadow march both need the depth of the whole opaque
    // scene while it is being shaded (ADR-034/035); the particle fog coupling reads the linear
    // depth the same prepass resolves, so the flag is decided before either uses it.
    // ADR-099: water reads the prepass's linear depth to know how thick it is, which is what its
    // shoreline and its depth colour are made of. A scene with water in it therefore asks for the
    // prepass whatever else is on -- 0.20 ms of depth-only geometry, against a surface that
    // otherwise falls back to the vertex depth and to the mesh's own edge for its waterline.
    // ADR-255: an export-only mask pass needs the prepass exactly as a consumed one does -- it
    // reads the linear depth the prepass resolves -- so the question is whether a pass was
    // ENCODED, not whether the lit pass will read it. `active()` here would have produced a shadow
    // AOV computed against a depth target nobody filled.
    // ADR-1147: a shard rests on the opaque surface, which it finds in the linear depth.
    const bool shardsWantDepth = std::any_of(scene.particles.begin(), scene.particles.end(), [](const scene::ParticleSystem& p) {
        return p.enabled && p.shards.enabled && p.shape2d == scene::ParticleShape::Flake;
    });
    // ADR-1603: a refractive procedural surface reads the linear depth behind it (its absorption path).
    // ADR-1819: refractive entities (imported glass): static meshes in the opaque list (a BLEND-exported glass is there
    // when it refracts this frame); a skinned one, or a blended one, draws as it did.
    const auto refractiveEntity = [](const DrawItem& item) {
        return !item.skinned() && item.entity->material.refraction.enabled() && item.entity->surfaceShader == 0; // ADR-3345
    };
    const bool entityRefractive =
        qualitySettings_.refraction && std::any_of(opaque.begin(), opaque.end(), refractiveEntity);
    const bool refractionWanted =
        entityRefractive ||
        (qualitySettings_.refraction &&
         std::any_of(scene.procedurals.begin(), scene.procedurals.end(),
                     [](const scene::ProceduralGeometry& p) { return p.material.refraction.enabled(); }));
    // ADR-1819: with the pipelines ready, the refractive entities leave the opaque list (and so the depth prepass and the
    // opaque draw) and are drawn after the refraction copy; until then they draw opaque, as at the ladder's Low.
    std::vector<DrawItem> refractive;
    const std::uint32_t refractFeatures = (compiledMode_ != CompiledMaterialsMode::Off && !qualitySettings_.litGeneral)
                                              ? litFeaturesSeen_
                                              : kAllLitFeatures;
    if (entityRefractive && ensureEntityRefractPipelines(refractFeatures)) {
        auto split = std::stable_partition(opaque.begin(), opaque.end(),
                                           [&](const DrawItem& item) { return !refractiveEntity(item); });
        refractive.assign(split, opaque.end());
        opaque.erase(split, opaque.end());
    }
    // ADR-1820: glossy SSR -- the scene opted in and the ladder allows it. The entities it reflects on: static opaque
    // meshes without a material program, lit (not unlit, not toon), glossy enough to be trusted at all. They stay in
    // the opaque list and are drawn again after the refraction copy, adding the reflection's difference.
    std::vector<DrawItem> glossy;
    // ADR-2254: in traced-opaque mode the traced frame's reflections are the reflections; the raster's opaque surfaces
    // are not drawn, so there is nothing for the glossy SSR to re-draw.
    if (!traced && qualitySettings_.glossySsr && scene.environment.glossyReflections && glossySsr_) {
        const float roughnessCap = glossySsr_->settings().roughnessFadeEnd;
        for (const DrawItem& item : opaque) {
            const scene::Material& m = item.entity->material;
            if (!item.skinned() && m.program.empty() && !m.unlit && !m.toon.enabled() && m.roughness < roughnessCap &&
                item.entity->surfaceShader == 0) { // ADR-3345: its roughness is the shader's
                glossy.push_back(item);
            }
        }
        if (!glossy.empty() && !ensureEntitySsrPipelines(refractFeatures)) {
            glossy.clear();
        }
        if (!glossySsrLogged_) {
            log::info("glossy SSR on: {} surface(s) eligible (ADR-1820)", glossy.size());
            glossySsrLogged_ = true;
        }
    }
    const bool glossySsrActive = !glossy.empty();
    glossySsrDrawn_ = glossySsrActive;
    const bool needsDepthPrepass = traced || refractionWanted || glossySsrActive || ao_->active() ||
                                   (qualitySettings_.contactShadows && scene.environment.contactShadows) ||
                                   scene.environment.depthPrepass || // ADR-1406
                                   shadowMask_->encoded() || closeCasters_->encoded() || !scene.waters.empty() || shardsWantDepth ||
                                   std::any_of(environments_.begin(), environments_.end(), // ADR-1200: the seam
                                               [&](const EnvironmentRenderer* e) { return e->wants(scene); });
    const bool lightOverClouds =
        needsDepthPrepass && clouds_->wants(scene) && RibbonRenderer::hasLight(scene.ribbons); // ADR-3462
    bool seeThroughDrawn = false; // ADR-3446: this frame's see-through layer was made, for the environments
    // ---- water surfaces (ADR-099) ----
    // One uniform slot per authored surface, uploaded once a frame. `flowTime` is the timeline
    // second, never a wall clock and never an accumulated delta: a river at t = 12.0 has to be in
    // the same place in an offline render as it is live, and the project verifies that by hashing
    // captured frames.
    {
        // ADR-2020: said once, on the first frame that has any water, so a scene's water can be checked from the log
        // (which of its surfaces take the cinematic path) the way its glossy SSR can.
        if (!waterLogged_ && !scene.waters.empty()) {
            const auto cinematic = std::ranges::count_if(
                scene.waters, [](const scene::WaterSurface& w) { return w.settings.cinematic(); });
            log::info("water: {} surface(s), {} cinematic", scene.waters.size(), cinematic);
            waterLogged_ = true;
        }
        waterUniforms_.clear();
        std::array<bool, kMaxWaterMaterials> writesIds{}; // ADR-2021
        const float flowTime = static_cast<float>(time.renderTime);
        for (const scene::WaterSurface& surface : scene.waters) {
            if (waterUniforms_.size() >= kMaxWaterMaterials) {
                break;
            }
            writesIds[waterUniforms_.size()] = surface.writesIds;
            waterUniforms_.push_back(
                waterUniformsFrom(surface.settings, flowTime, surface.fastestFlow, needsDepthPrepass));
            // ADR-1603: the ladder's lever on the cinematic water's SSR -- fewer steps and rays, none at 0.
            applyWaterSsrScale(waterUniforms_.back(), qualitySettings_.waterSsrScale);
            if (!qualitySettings_.waterWhitewater) {
                waterUniforms_.back().emissive.w = 0.0f; // ADR-3183: the whitewater's amount
            }
        }
        water_->upload(queue, waterUniforms_, writesIds);
        water_->uploadPlunges(queue, waterPlunges_.update(scene), flowTime, needsDepthPrepass); // ADR-3199
    }


    // ---- particle simulation (compute) ----
    // ADR-040 frame context: the previous view-projection for the velocity target (ADR-035), the
    // eye (ribbons face it, the fog coupling marches from it), the shutter open time that sets the
    // stretch length (ADR-037), and the volumetric atmosphere the particles sit in. The linear
    // depth is only resolved when a depth prepass ran; without it the fog coupling switches off
    // rather than guessing what the volume composite will have marched to.
    {
        ParticleFrameContext particleFrame;
        particleFrame.prevViewProj = frame.prevViewProj;
        particleFrame.cameraPosition = scene.camera.position;
        // ADR-370: the same packed field the mesh vertex stage bends the tree with, so a leaf and
        // the branch it fell from are reading one description of the air.
        particleFrame.wind = wind::packWind(scene.environment.wind);
        particleFrame.spawnScale = std::max(qualitySettings_.particleSpawnScale, 0.0f); // ADR-382
        particleFrame.cullDistance = std::max(qualitySettings_.particleCullDistance, 0.0f); // ADR-1098
        particleFrame.warmUpFrames = particleWarmUpFrames_; // ADR-360, 0 unless asked
        particleFrame.bands = scene::packReflectionBands(scene.environment.bands); // ADR-1151, for flakes
        particleFrame.shutterSeconds = static_cast<float>(std::clamp(time.deltaTime, 0.0, 0.1)) *
                                       std::clamp(scene.camera.lens.shutterAngle, 0.0f, 360.0f) / 360.0f;
        // ADR-387: `enabled(scene)`, not `enabled(environment)`. The vortex used to live on the
        // environment and could therefore switch this march on by itself; moving it to the
        // atmospherics put it out of that overload's sight, and this call silently stopped filling
        // the particle fog coupling in the one scene whose `volumeDensity` is zero and whose
        // volume pass exists only because of the vortex. Worth 95% of the frame's pixels -- small
        // per-pixel deltas over every mote and leaf, which is what an unfilled coupling looks like.
        if (VolumeRenderer::enabled(scene)) {
            particleFrame.fogDensity = scene.environment.volumeDensity;
            particleFrame.fogHeight = scene.environment.fogHeight;
            particleFrame.fogHeightFalloff = scene.environment.fogHeightFalloff;
            particleFrame.fogUpperDensity = scene.environment.fogUpperDensity;
            particleFrame.fogHeightCurve = scene.environment.fogHeightCurve;
            particleFrame.fogGroundFollow = scene.terrainGround.valid() ? scene.environment.fogGroundFollow : 0.0f;
            particleFrame.fogPooling = scene.terrainGround.poolingLane(scene.environment.fogPooling); // ADR-717
            particleFrame.terrainMap0 = scene.terrainGround.map0();
            particleFrame.terrainMap1 = scene.terrainGround.map1();
            particleFrame.terrainHeight = terrainHeight_.valid() ? terrainHeight_.view : nullptr;
            particleFrame.horizonDensity = scene.environment.horizonDensity;
            particleFrame.fogAbsorption = VolumetricLightRenderer::active(scene) &&
                                                  scene.environment.volumetricLight.region.shape !=
                                                      scene::VolumetricRegionShape::None
                                              ? 0.0f // ADR-2580: no unbounded air for the particles' estimate
                                              : scene.environment.volumeAbsorption;
            // ADR-2210: the near air is the froxel grid's out to its distance when volumetric lighting is on.
            particleFrame.fogMaxDistance = VolumetricLightRenderer::active(scene)
                                               ? VolumeRenderer::surfaceFogStart(scene)
                                               : scene.environment.volumeMaxDistance;
        }
        particleFrame.linearDepth = needsDepthPrepass ? linearDepth_.view : nullptr;
        // ADR-1147: the angle one pixel subtends (vertical), for a shard's footprint.
        particleFrame.pixelAngle = 2.0f / (std::max(std::abs(proj[1][1]), 1e-6f) * std::max(static_cast<float>(hdr_.height()), 1.0f));
        // ADR-520: the key light, for the scattering phase function. `resolveSky` again, for the
        // reason the sky block above gives: it is pure and cheap, and one rule about which light
        // the sun is beats a second rule that can disagree with the first. A dust mote and the disc
        // it blazes at are then reading the same answer.
        {
            const scene::SkyRuntime sun = scene::resolveSky(scene.environment.sky, scene.lights);
            particleFrame.sunDirection = sun.sunDirection;
            particleFrame.sunColor = sun.sunColor;
        }
        particles_->setFrameContext(particleFrame);
    }
    // Off means no simulation either, not merely no draw: a particle system stepped but not drawn
    // would still advance its state, so switching it back on would show a system that had been
    // running invisibly rather than one that had been off.
    if (toggles_.particles) {
        particles_->update(encoder, scene, time, view, proj, fields_.get(), splines_.get());
        stats_.particles = particles_->stats();
    } else {
        // Nothing simulated and nothing drawn, so the frame reports none. Leaving the renderer's
        // own counters in place would report last frame's systems as this frame's, which is a
        // diagnostic saying the opposite of what happened.
        stats_.particles = {};
    }
    stage(cpu.particlesMs);
    // ADR-2235: a simulate-only frame (a render job's particle-only pre-roll) stops here. Everything the particle compute
    // reads has been written for this frame above -- the field block, the spline table, the grid simulation's step,
    // the frame context -- and nothing below writes what it reads next frame (prevViewProj feeds only the draw stage).
    if (simulateOnly_) {
        timeline_->resolve(encoder);
        pool_->endFrame();
        return {};
    }

    contactMap_->encode(encoder, *timeline_); // ADR-3235
    contactAnswers_->encode(encoder, *timeline_); // ADR-3238
    contactMarks_->encode(encoder, *timeline_);   // ADR-3247

    // ---- procedural geometry (ADR-023): mesh/instance uploads, per-frame uniforms, effector pass ----
    // The scene places its procedurals itself in this phase: identity object matrices.
    {
        const std::vector<glm::mat4> identity(scene.procedurals.size(), glm::mat4(1.0f));
        // Culling and screen-size LOD need this frame's viewport (ADR-029).
        procedurals_->setViewport(hdr_.width(), hdr_.height());
        // ADR-146 / §5.9: the ladder's dead zone is a temporal shortcut, so the offline tier does
        // not get one. Applied per frame rather than at setQualitySettings, because the tier can
        // change between frames and the cull pass reads this on every one.
        procedurals_->setLodHysteresisAllowed(qualitySettings_.lodHysteresisAllowed);
        procedurals_->setLiveLevers(qualitySettings_.lodBias, qualitySettings_.drawDistanceScale); // ADR-1094
        procedurals_->setPlantsLean(qualitySettings_.plantsLean);                                  // ADR-3235
        procedurals_->setDraftCity(qualitySettings_.cityDraft);                                    // ADR-2421
        procedurals_->setDraftCityLights(draftCityLightsOn());                                     // ADR-2515
        // ADR-155: per-rung material tier for the scatter. Distant rungs shade flat; the foreground
        // is rung 0 and is untouched.
        procedurals_->setFlatTierFromRung(qualitySettings_.materialTiers ? qualitySettings_.flatTierFromRung
                                                                        : -1);
        // ADR-287: the frame's shadow views, for the ecology's own caster list. The same plane sets
        // the entity second cull above is built from -- handed over rather than fitted again, so
        // the two caster rules cannot disagree about a volume (§37). An empty span (shadows off, or
        // no light that casts) is how the renderer says there is nothing to cast into, and the
        // ecology's shadow indirect draws are then not recorded at all.
        procedurals_->setShadowViews(viewPlanes);
        procedurals_->setRefractionDispersion(qualitySettings_.refractionDispersion); // ADR-1640: before the packing
        procedurals_->update(encoder, scene, identity, time, fields_.get(), splines_.get());
        stats_.procedural = procedurals_->stats();
        // ADR-1603: the refraction phase runs when the ladder allows it and a refractive surface is in view. Set before
        // the prepass, which leaves those surfaces out (the depth behind them is what their absorption reads).
        procedurals_->setRefractionPhase(refractionWanted && procedurals_->hasRefractive() &&
                                         procedurals_->refractionReady()); // ADR-1805: deferred in the live editor
        if (procedurals_->refractionPhase() != refractionLogged_) {
            refractionLogged_ = procedurals_->refractionPhase();
            log::info("refraction phase {} ({} refractive surface(s) in view; ADR-1603)", refractionLogged_ ? "on" : "off",
                      procedurals_->stats().refractiveObjects);
        }
    }
    stage(cpu.proceduralMs);

    // ---- SDF objects (ADR-027): node packing, mesh uploads, per-object uniforms ----
    // §16 / ADR-034: the shadow march's step budget, which the tier table has always set and
    // nothing has ever read. Per frame, for the same reason the cull ladder's hysteresis is.
    sdfs_->setSdfShadowSteps(qualitySettings_.sdfShadowSteps);
    sdfs_->setSdfShadowScale(qualitySettings_.sdfShadowScale); // ADR-1165
    sdfs_->update(scene, time, frame.viewProj, fields_.get(), particles_.get()); // ADR-1142: density sources
    stats_.sdf = sdfs_->stats();
    stage(cpu.sdfMs);

    // ---- ADR-1165: the raymarched casters, marched at a fraction of the shadow map's resolution ----
    // One depth-only pass per view into a low-resolution layer, with that view's own frame block: the same pipelines
    // and the same view-projection as the full-resolution march, so each low texel holds the depth a full texel at its
    // centre would. The view's pass below then composites it in instead of marching. Off (the march at full
    // resolution, as before) when the tier's `sdfShadowScale` is 1 or there is no raymarched caster.
    const bool sdfShadowLow = shadowViews > 0 && sdfs_->prepareLowResShadows(scene, shadowViews, shadows_->resolution());
    if (sdfShadowLow) {
        for (std::uint32_t v = 0; v < shadowViews; ++v) {
            wgpu::RenderPassDepthStencilAttachment depth{};
            depth.view = sdfs_->lowResShadowLayer(v);
            depth.depthLoadOp = wgpu::LoadOp::Clear;
            depth.depthStoreOp = wgpu::StoreOp::Store;
            depth.depthClearValue = 1.0f;
            wgpu::RenderPassDescriptor pass{};
            pass.label = "sdf-shadow-low";
            pass.colorAttachmentCount = 0;
            pass.depthStencilAttachment = &depth;
            pass.timestampWrites = timeline_->mark("shadow", gpu::FrameTimeline::PassKind::Render);
            wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass);
            rp.SetBindGroup(0, shadowFrameGroups_[v]);
            rp.SetBindGroup(3, iblBindGroup_);
            sdfs_->drawRaymarchDepth(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); },
                                     true);
            rp.End();
        }
    }

    // ---- shadow depth passes (ADR-034): one per cascade / spot map, depth only ----
    // Every caster is drawn with its ordinary vertex shader against a frame block whose
    // view-projection is the light's, so entities, procedural instances and SDFs need no second
    // data path. The raymarched SDFs march their bounding box at a quarter of the steps.
    for (std::uint32_t v = 0; v < shadowViews; ++v) {
        wgpu::RenderPassDepthStencilAttachment depth{};
        depth.view = shadows_->layerView(v);
        depth.depthLoadOp = wgpu::LoadOp::Clear;
        depth.depthStoreOp = wgpu::StoreOp::Store;
        depth.depthClearValue = 1.0f;
        wgpu::RenderPassDescriptor pass{};
        pass.label = "shadow-pass";
        pass.colorAttachmentCount = 0;
        pass.depthStencilAttachment = &depth;
        // Every view marks the timeline under "shadow"; their intervals sum to the whole depth
        // phase, so a cascade that costs nothing cannot hide behind one that does.
        pass.timestampWrites = timeline_->mark("shadow", gpu::FrameTimeline::PassKind::Render);
        // Cull each caster against this cascade (P4). Without it every shadow-casting entity is
        // drawn into every view: a world of 256 terrain chunks submits them all, twice, whatever
        // the light can actually see, and the cost stays whether or not the camera is looking at
        // any of it. The cascade's own frustum is the right test -- not the camera's, because a
        // caster behind the camera still throws a shadow into shot.
        const bool cullCascade = v < shadowViewList.size() && v < cascadePlanes.size();
        gpu::encodePass(timeline_.get(), encoder, pass, shadows_->resolution(), shadows_->resolution(),
                        [&](wgpu::RenderPassEncoder& rp, bool first) {
        const DrawCounters counters = holdCounters(first);
        rp.SetBindGroup(0, shadowFrameGroups_[v]);
        rp.SetBindGroup(3, iblBindGroup_);
        rp.SetPipeline(depthOnlyPipeline_);
        stats_.state.bindGroupBinds += 2;
        ++stats_.state.pipelineBinds;
        bool skinnedBound = false;
        for (const auto& item : shadowCasters) {
            if (cullCascade) {
                const auto [wlo, whi] = entityWorldBounds(*item.entity);
                if (!aabbInsideFrustum(cascadePlanes[v], wlo, whi)) {
                    ++stats_.shadows.entitiesCulled;
                    ++stats_.shadows.view[v].entitiesCulled;
                    continue;
                }
            }
            const GpuMesh& mesh = *item.geometry;
            if (item.skinned()) {
                bindSkinned(rp, item, mesh, skinning_->depthPipeline(false), skinnedBound);
                ++stats_.state.pipelineBinds;
            } else {
                if (skinnedBound) {
                    rp.SetPipeline(depthOnlyPipeline_);
                    ++stats_.state.pipelineBinds;
                    skinnedBound = false;
                }
                rp.SetBindGroup(1, objectBindGroup_, 1, &item.offset);
            }
            rp.SetBindGroup(2, materialBindGroup(item.entity->material));
            rp.SetVertexBuffer(0, mesh.vertices);
            rp.SetIndexBuffer(*item.indices, wgpu::IndexFormat::Uint32);
            rp.DrawIndexed(mesh.indexCount);
            stats_.geometry.shadow.record(mesh.indexCount, 1, false);
            stats_.state.bindGroupBinds += 2;
            ++stats_.state.vertexBufferBinds;
            ++stats_.state.indexBufferBinds;
            ++stats_.shadows.entityDraws;
            ++stats_.shadows.view[v].entityDraws;
        }
        sdfs_->drawMeshes(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); },
                          &depthOnlyPipeline_);
        procedurals_->drawShadow(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); });
        if (sdfShadowLow) {
            sdfs_->drawShadowComposite(rp, v); // ADR-1165
        } else {
            sdfs_->drawRaymarchDepth(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); },
                                     true);
        }
        });
    }
    stage(cpu.shadowEncodeMs);

    splitSubmission(encoder, "shadows"); // ADR-2445
    // ---- background pass: the HDR clear and the background user-shader layers ----
    // These are fullscreen quads with a single colour output, so they get their own pass; the
    // geometry pass that follows loads the colour and clears the auxiliary targets.
    //
    // ADR-119: the pass is encoded unconditionally, and the alternative was measured rather than
    // assumed. Eliding it when no layer is staged as Background -- and letting the scene pass clear
    // target 0 itself -- removes a store and a load of 8 bytes a pixel, which sounds like free
    // bandwidth and is not: the `auxstore` probe showed that not writing *three times that much*
    // (the four auxiliary targets, 24 B/px) moves the frame by nothing measurable. See ADR-119.
    {
        wgpu::RenderPassColorAttachment color{};
        color.view = hdr_.colorView();
        color.loadOp = wgpu::LoadOp::Clear;
        color.storeOp = wgpu::StoreOp::Store;
        const auto& bg = scene.environment.backgroundColor;
        // ADR-3461: a flat background flashes too (a drawn sky covers this and adds its own, by direction).
        const glm::vec3 clear = glm::vec3(bg) + scene.entityFx.lights.skyFlash * 0.05f;
        color.clearValue = {static_cast<double>(clear.r), static_cast<double>(clear.g), static_cast<double>(clear.b), 1.0};
        wgpu::RenderPassDescriptor pass{};
        pass.label = "background-pass";
        pass.colorAttachmentCount = 1;
        pass.colorAttachments = &color;
        pass.timestampWrites = timeline_->mark("background", gpu::FrameTimeline::PassKind::Render);
        gpu::encodePass(timeline_.get(), encoder, pass, hdr_.width(), hdr_.height(), [&](wgpu::RenderPassEncoder& rp, bool first) {
            if (layerSet == nullptr) {
                return;
            }
            for (const auto& layer : layerSet->layers()) {
                if (layer->shown() && layer->stage == shaders::LayerStage::Background) {
                    if (auto* gpuLayer = shaderStack_->find(layer->id)) {
                        gpuLayer->drawOutput(rp, kHdrFormat, false, *layer, shaderCtx);
                        stats_.drawCalls += first ? 1u : 0u;
                    }
                }
            }
        });
    }
    stage(cpu.backgroundEncodeMs);

    // ---- depth prepass: the scene depth, before anything reads it ----
    // The prepass is cheap - no fragment work - and the shading pass then tests LessEqual
    // against it. `needsDepthPrepass` was decided above, before the particle frame context.
    if (needsDepthPrepass) {
        wgpu::RenderPassDepthStencilAttachment depth{};
        depth.view = hdr_.depthView();
        depth.depthLoadOp = wgpu::LoadOp::Clear;
        depth.depthStoreOp = wgpu::StoreOp::Store;
        depth.depthClearValue = 1.0f;
        // ADR-1813: with GTAO on, the prepass is two passes. The first draws the entities, the skinned meshes and the
        // meshed SDFs -- every surface with interpolated vertex normals -- writing those normals beside the depth for
        // GTAO, which otherwise rebuilds them from depth differences and draws fins along long, thin triangles. The
        // second draws the procedurals and the raymarched SDFs depth-only, as before, so none of their (heavy)
        // pipelines needs a normal-writing variant; GTAO tells their pixels apart by the depth each normal was
        // written at, and falls back to the depth-derived normal there.
        // ADR-2254: a traced frame writes depth only; GTAO takes its normals from that depth (the ADR-1813 fallback).
        const bool prepassNormals = !traced && ao_->active() && !qualitySettings_.aoDepthNormals && depthNormalPipeline_ &&
                                    prepassNormal_.valid() &&
                                    skinning_->depthNormalPipeline(false);
        // ADR-3365: two each, so the prepass lays down exactly the faces the colour pass will draw.
        const wgpu::RenderPipeline& entityDepth = prepassNormals ? depthNormalPipeline_ : depthOnlyPipeline_;
        const wgpu::RenderPipeline& entityDepthCull = prepassNormals ? depthNormalCullPipeline_ : depthCullPipeline_;
        wgpu::RenderPassColorAttachment normalAttachment{};
        normalAttachment.view = prepassNormal_.view;
        normalAttachment.loadOp = wgpu::LoadOp::Clear;
        normalAttachment.storeOp = wgpu::StoreOp::Store;
        normalAttachment.clearValue = {0.0, 0.0, 0.0, 0.0};
        wgpu::RenderPassDescriptor pass{};
        pass.label = prepassNormals ? "depth-prepass-normals" : "depth-prepass";
        pass.colorAttachmentCount = prepassNormals ? 1 : 0;
        pass.colorAttachments = prepassNormals ? &normalAttachment : nullptr;
        pass.depthStencilAttachment = &depth;
        pass.timestampWrites = timeline_->mark("depth", gpu::FrameTimeline::PassKind::Render);
        // ADR-3274: what the prepass draws with interpolated normals (or all of it, without them) and what it does not.
        const auto drawMeshes = [&](wgpu::RenderPassEncoder& rp) {
        rp.SetBindGroup(0, frameBindGroupAux_);
        rp.SetBindGroup(3, iblBindGroup_);
        if (traced) {
            // ADR-2254: the traced surfaces' depth, in place of the opaque, procedural and SDF draws below.
            rp.SetPipeline(tracedDepthPipeline_);
            rp.SetBindGroup(1, tracedGroup_);
            rp.Draw(3);
            ++stats_.drawCalls;
        } else {
        stats_.state.bindGroupBinds += 2;
        const wgpu::RenderPipeline* bound = nullptr;
        bool skinnedBound = false;
        for (const auto& item : opaque) {
            const GpuMesh& mesh = *item.geometry;
            if (item.skinned()) {
                bindSkinned(rp, item, mesh,
                            prepassNormals ? skinning_->depthNormalPipeline(item.cullsBack())
                                           : skinning_->depthPipeline(item.cullsBack()),
                            skinnedBound);
                ++stats_.state.pipelineBinds;
                bound = nullptr;
            } else {
                const wgpu::RenderPipeline& pipeline = item.cullsBack() ? entityDepthCull : entityDepth;
                if (&pipeline != bound) {
                    rp.SetPipeline(pipeline);
                    ++stats_.state.pipelineBinds;
                    bound = &pipeline;
                }
                rp.SetBindGroup(1, objectBindGroup_, 1, &item.offset);
            }
            rp.SetBindGroup(2, materialBindGroup(item.entity->material));
            rp.SetVertexBuffer(0, mesh.vertices);
            rp.SetIndexBuffer(*item.indices, wgpu::IndexFormat::Uint32);
            rp.DrawIndexed(mesh.indexCount);
            stats_.geometry.depth.record(mesh.indexCount, 1, false);
            stats_.state.bindGroupBinds += 2;
            ++stats_.state.vertexBufferBinds;
            ++stats_.state.indexBufferBinds;
        }
        sdfs_->drawMeshes(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); },
                          &entityDepth, &entityDepthCull);
        } // ADR-2254: not traced
        };
        const auto drawRest = [&](wgpu::RenderPassEncoder& rp) {
            procedurals_->drawDepthOnly(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); });
            sdfs_->drawRaymarchDepth(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); });
        };
        const bool secondPass = prepassNormals && !traced;
        gpu::encodePass(timeline_.get(), encoder, pass, hdr_.width(), hdr_.height(), [&](wgpu::RenderPassEncoder& rp, bool first) {
            const DrawCounters counters = holdCounters(first);
            drawMeshes(rp);
            if (!secondPass && !traced) {
                drawRest(rp);
            }
        });
        if (secondPass) {
            wgpu::RenderPassDepthStencilAttachment depthLoad = depth;
            depthLoad.depthLoadOp = wgpu::LoadOp::Load;
            wgpu::RenderPassDescriptor rest{};
            rest.label = "depth-prepass-rest";
            rest.colorAttachmentCount = 0;
            rest.depthStencilAttachment = &depthLoad;
            rest.timestampWrites = timeline_->mark("depth", gpu::FrameTimeline::PassKind::Render);
            gpu::encodePass(timeline_.get(), encoder, rest, hdr_.width(), hdr_.height(), [&](wgpu::RenderPassEncoder& rp, bool first) {
                const DrawCounters counters = holdCounters(first);
                rp.SetBindGroup(0, frameBindGroupAux_);
                rp.SetBindGroup(3, iblBindGroup_);
                stats_.state.bindGroupBinds += 2;
                drawRest(rp);
            });
        }

        // ---- linear depth: the R32F view distance AO and the contact march read ----
        if (!linearDepthGroup_ || linearDepthBoundView_.Get() != hdr_.depthView().Get()) {
            wgpu::BindGroupEntry entry{};
            entry.binding = 0;
            entry.textureView = hdr_.depthView();
            wgpu::BindGroupDescriptor desc{};
            desc.label = "linear-depth-group";
            desc.layout = linearDepthLayout_;
            desc.entryCount = 1;
            desc.entries = &entry;
            linearDepthGroup_ = context_.device().CreateBindGroup(&desc);
            linearDepthBoundView_ = hdr_.depthView();
        }
        wgpu::RenderPassColorAttachment colour{};
        colour.view = linearDepth_.view;
        colour.loadOp = wgpu::LoadOp::Clear;
        colour.storeOp = wgpu::StoreOp::Store;
        colour.clearValue = {1.0e7, 0.0, 0.0, 0.0};
        wgpu::RenderPassDescriptor linearPass{};
        linearPass.label = "linear-depth-pass";
        linearPass.colorAttachmentCount = 1;
        linearPass.colorAttachments = &colour;
        linearPass.timestampWrites = timeline_->mark("depth", gpu::FrameTimeline::PassKind::Render);
        gpu::encodePass(timeline_.get(), encoder, linearPass, linearDepth_.texture.GetWidth(), linearDepth_.texture.GetHeight(),
                        [&](wgpu::RenderPassEncoder& lrp, bool) {
                            lrp.SetPipeline(linearDepthPipeline_);
                            lrp.SetBindGroup(0, frameBindGroupAux_);
                            lrp.SetBindGroup(1, linearDepthGroup_);
                            lrp.Draw(3);
                        }, gpu::RowCost::Even);
        ++stats_.state.pipelineBinds;
        stats_.state.bindGroupBinds += 2;
        // ADR-1820: the glossy SSR's min-depth pyramid, from the linear depth just resolved.
        if (glossySsrActive) {
            glossySsr_->encodePyramid(encoder, linearDepth_.view, linearDepth_.texture.GetWidth(),
                                      linearDepth_.texture.GetHeight(), [this] {
                                          return timeline_->mark("depth", gpu::FrameTimeline::PassKind::Render);
                                      });
        }

        // ---- ground-truth ambient occlusion (ADR-034) ----
        ao_->encode(encoder, frameBindGroupAux_);

        // ---- the directional shadow mask (ADR-087) ----
        // Last of the prepass group: it wants the shadow atlas (drawn above) and the linear depth
        // (resolved just now), and the lit pass that follows wants it.
        shadowMask_->encode(encoder, frameBindGroupMask_);
        closeCasters_->encode(encoder, frameBindGroupMask_);
    }
    stage(cpu.depthEncodeMs);

    // ---- the fog's view of the sky (ADR-918) ----
    //
    // Before the scene pass, which is where every surface is fogged, and after the frame block is
    // uploaded, which is what it reads: the sky's radiance by direction -- the background and the
    // aurora and comets drawn over it -- low-passed into a small map the surface fog samples along
    // each ray. A pure function of this frame's uniforms, so a seek lands on the frame play did.
    // Drawn with the aux frame group, whose binding 16 is the placeholder: a pass may not sample the
    // texture it renders.
    if (drawFogSky_) {
        wgpu::RenderPassColorAttachment color{};
        color.view = fogSkyMap_.view;
        color.loadOp = wgpu::LoadOp::Clear;
        color.storeOp = wgpu::StoreOp::Store;
        color.clearValue = {0.0, 0.0, 0.0, 1.0};
        wgpu::RenderPassDescriptor pass{};
        pass.label = "fog-sky-pass";
        pass.colorAttachmentCount = 1;
        pass.colorAttachments = &color;
        pass.timestampWrites = timeline_->mark("fogsky", gpu::FrameTimeline::PassKind::Render);
        wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass);
        rp.SetPipeline(fogSkyPipeline_);
        rp.SetBindGroup(0, frameBindGroupAux_);
        const std::uint32_t zeroOffset = 0; // the layout requires group 1; the pass ignores it
        rp.SetBindGroup(1, objectBindGroup_, 1, &zeroOffset);
        rp.SetBindGroup(2, materialBindGroup(scene::Material{}));
        rp.SetBindGroup(3, iblBindGroup_);
        rp.Draw(3);
        rp.End();
        ++stats_.drawCalls;
        ++stats_.state.pipelineBinds;
        stats_.state.bindGroupBinds += 4;
    }

    splitSubmission(encoder, "background"); // ADR-2445
    // ---- pass 1: scene -> HDR + the auxiliary targets (ADR-035) ----
    {
        std::array<wgpu::RenderPassColorAttachment, kSceneTargetCount> attachments{};
        attachments[0].view = hdr_.colorView();
        attachments[0].loadOp = wgpu::LoadOp::Load; // the background pass already cleared it
        attachments[0].storeOp = wgpu::StoreOp::Store;
        const std::array<wgpu::TextureView, kAuxTargetCount> auxViews = {normalRough_.view, velocity_.view,
                                                                         emission_.view, ids_.view};
        for (std::uint32_t i = 0; i < kAuxTargetCount; ++i) {
            attachments[i + 1].view = auxViews[i];
            attachments[i + 1].loadOp = wgpu::LoadOp::Clear;
            attachments[i + 1].storeOp =
                toggles_.auxTargetStores ? wgpu::StoreOp::Store : wgpu::StoreOp::Discard;
            attachments[i + 1].clearValue = {0.0, 0.0, 0.0, 0.0};
        }
        wgpu::RenderPassDepthStencilAttachment depth{};
        depth.view = hdr_.depthView();
        depth.depthLoadOp = needsDepthPrepass ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear;
        depth.depthStoreOp = wgpu::StoreOp::Store;
        depth.depthClearValue = 1.0f;
        // ADR-450: the Cosmic Ocean's reduced-resolution nebula pair, recorded BEFORE the scene
        // pass opens, because a render pass cannot be nested inside another. A no-op unless an
        // ocean is live and the resolution lever is on, and it is its own pass on purpose -- it
        // writes two small attachments the scene pass then samples, which is a dependency a single
        // pass cannot express.

        wgpu::RenderPassDescriptor pass{};
        pass.label = "scene-pass";
        pass.colorAttachmentCount = kSceneTargetCount;
        pass.colorAttachments = attachments.data();
        pass.depthStencilAttachment = &depth;
        pass.timestampWrites = timeline_->mark("scene", gpu::FrameTimeline::PassKind::Render);

        stats_.state.bindGroupBinds += 2;
        // ADR-3274: the scene pass's draws are gathered and encoded where the pass ends, so a pass that has to be cut
        // into bands can encode them once per band. `draws.push_back` is where the pass is, `endScenePass` where it
        // ended and began again; the commands and their order are what they were.
        std::vector<std::function<void(wgpu::RenderPassEncoder&)>> draws;
        const auto endScenePass = [&] {
            gpu::encodePass(timeline_.get(), encoder, pass, hdr_.width(), hdr_.height(),
                            [&](wgpu::RenderPassEncoder& rp, bool first) {
                                const DrawCounters counters = holdCounters(first);
                                rp.SetBindGroup(0, frameBindGroup_);
                                rp.SetBindGroup(3, iblBindGroup_);
                                for (const auto& draw : draws) {
                                    draw(rp);
                                }
                            });
            draws.clear();
        };
        // ADR-3446: with clouds in view the blended meshes get a layer of their own (below)
        const bool seeThrough = !blended.empty() && needsDepthPrepass && clouds_->ready() && clouds_->wants(scene) &&
                                clouds_->draftTreatment() != DraftTreatment::Hidden &&
                                std::getenv("AVGEN_NO_CLOUD_SEETHROUGH") == nullptr;
        auto drawItems = [&](wgpu::RenderPassEncoder& rp, const std::vector<DrawItem>& items, bool lit) {
            bool skinnedBound = false;
            for (const auto& item : items) {
                const GpuMesh& mesh = *item.geometry;
                const auto& m = item.entity->material;
                const bool skinned = lit && item.skinned();
                if (skinned) {
                    // ADR-086: the same shading, reached through a vertex stage that poses the
                    // mesh first. pbr_skinned.wgsl includes pbr.wgsl, so `fs_main` is the same
                    // function, not a copy of it.
                    bindSkinned(rp, item, mesh,
                                skinning_->litPipeline(m.alphaMode == scene::AlphaMode::Blend, m.doubleSided),
                                skinnedBound);
                    rp.SetBindGroup(2, materialBindGroup(m));
                } else if (const SurfaceShaders::Version* surface =
                               lit && item.entity->surfaceShader != 0 && surfaceShaders_
                                   ? surfaceShaders_->ready(item.entity->surfaceShader, litVariantOf(item))
                                   : nullptr;
                           surface != nullptr) {
                    // ADR-3345: the model's surface as its shader draws it; its own material until that is ready.
                    rp.SetPipeline(surface->pipelines[litVariantOf(item)]);
                    rp.SetBindGroup(2, materialBindGroup(m, surface));
                    rp.SetBindGroup(1, objectBindGroup_, 1, &item.offset);
                } else if (lit) {
                    // ADR-1642: a program that samples a texture draws through the textured variant.
                    const bool textured = programSamplesTexture(m) && ensureTexturedLitPipelines();
                    const std::size_t which = (m.alphaMode == scene::AlphaMode::Blend ? 2u
                                               : item.cullsBack()                     ? 0u
                                                                                      : 1u) +
                                              (textured ? 3u : 0u);
                    // ADR-1812: the compiled-materials variant when one is ready for this frame's programs.
                    const wgpu::RenderPipeline compiled =
                        entityMaterials_ ? entityMaterials_->pipeline(which) : wgpu::RenderPipeline{};
                    rp.SetPipeline(compiled ? compiled
                                   : m.alphaMode == scene::AlphaMode::Blend
                                       ? (textured ? litTexturedBlend_ : litBlend_)
                                   : item.cullsBack()
                                       ? (textured ? litTexturedOpaqueCull_ : litOpaqueCull_)
                                       : (textured ? litTexturedOpaqueNoCull_ : litOpaqueNoCull_));
                    rp.SetBindGroup(2, materialBindGroup(m));
                    rp.SetBindGroup(1, objectBindGroup_, 1, &item.offset);
                } else {
                    rp.SetPipeline(gridPipeline_);
                    rp.SetBindGroup(2, materialBindGroup(m));
                    rp.SetBindGroup(1, objectBindGroup_, 1, &item.offset);
                }
                rp.SetVertexBuffer(0, mesh.vertices);
                rp.SetIndexBuffer(*item.indices, wgpu::IndexFormat::Uint32);
                rp.DrawIndexed(mesh.indexCount);
                // One draw, one instance, and the CPU knows both: no estimate here.
                stats_.geometry.camera.record(mesh.indexCount, 1, false);
                // Counted as recorded, not as changed. This loop sets the pipeline and both groups
                // for every item whether or not they differ from the last, which is precisely the
                // redundancy a later phase is meant to remove -- so the number that would hide it
                // is not the one kept.
                ++stats_.state.pipelineBinds;
                stats_.state.bindGroupBinds += 2;
                ++stats_.state.vertexBufferBinds;
                ++stats_.state.indexBufferBinds;
                ++stats_.drawCalls;
            }
        };
        if (traced) {
            // ADR-2254: the traced surfaces' radiance (through the raster's surface fog), normal, velocity, emission
            // and ids, in place of the opaque, procedural and SDF draws and the SDF raymarch below.
            draws.push_back([&](wgpu::RenderPassEncoder& rp) {
            rp.SetPipeline(tracedColorPipeline_);
            rp.SetBindGroup(1, tracedGroup_);
            rp.Draw(3);
            ++stats_.drawCalls;
            ++stats_.state.pipelineBinds;
            ++stats_.state.bindGroupBinds;
            });
        } else {
        draws.push_back([&](wgpu::RenderPassEncoder& rp) {
        drawItems(rp, opaque, true);
        procedurals_->draw(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); });
        // The procedural draws and triangles are folded in at the end of the frame instead of
        // here. The copy of ProceduralStats taken during update() is made before a single draw
        // exists, so reading its counters at this point read `objects` -- one draw per object --
        // for a renderer that issues up to four indirect draws per object, which is how `draws=112`
        // came to be reported alongside `indirect 154` in the same line.
        // SDF objects (ADR-027): meshed ones draw here like entities; raymarched ones need their own
        // pass (own timestamps, frag_depth writes), so the lit pass is split around it only when
        // there is raymarch work, keeping the no-SDF frame identical.
        sdfs_->drawMeshes(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); });
        stats_.drawCalls += stats_.sdf.meshObjects;
        // ADR-027 reports the meshed SDFs for the frame, not per pass, so their contribution is
        // charged to the camera. drawMeshes() also runs in the depth prepass and in every shadow
        // view; those are not counted, so `geometry.depth` and `geometry.shadow` are floors in a
        // scene that has meshed SDFs in it. The SDF renderer is not instrumented here (it is not
        // this phase's file to change).
        stats_.geometry.camera.triangles += stats_.sdf.meshTriangles;
        stats_.geometry.camera.instances += stats_.sdf.meshObjects;
        stats_.geometry.camera.draws += stats_.sdf.meshObjects;
        });
        if (sdfs_->hasRaymarchWork()) {
            endScenePass();
            const std::array<wgpu::TextureView, kAuxTargetCount> raymarchAux = {normalRough_.view, velocity_.view,
                                                                                emission_.view, ids_.view};
            sdfs_->encodeRaymarchPass(encoder, hdr_.colorView(), hdr_.depthView(), frameBindGroup_, iblBindGroup_,
                                      scene, [this](const scene::Material& m) { return materialBindGroup(m); },
                                      raymarchAux.data(), kAuxTargetCount, hdr_.width(), hdr_.height());
            stats_.drawCalls += stats_.sdf.raymarchObjects;
            for (auto& attachment : attachments) {
                attachment.loadOp = wgpu::LoadOp::Load;
            }
            depth.depthLoadOp = wgpu::LoadOp::Load;
            pass.label = "scene-pass-after-sdf";
            pass.timestampWrites = timeline_->mark("scene", gpu::FrameTimeline::PassKind::Render);
        }
        } // ADR-2254: not traced
        // A procedural sky lights the scene without necessarily standing behind it: existing
        // scenes keep their flat background unless `env/sky/background` asks for the sky (ADR-036).
        // ADR-345: one predicate, in scene_types.hpp beside the struct it reads, so which
        // background gets drawn is a thing a test can ask rather than a thing a render reveals.
        const scene::SkyBackground background =
            scene::skyBackgroundFor(scene.environment, ibl, ibl_.fromSky);
        if (background != scene::SkyBackground::FlatColour) {
            draws.push_back([&](wgpu::RenderPassEncoder& rp) {
            rp.SetPipeline(skyboxPipeline_);
            const std::uint32_t zeroOffset = 0; // layout requires group 1; the skybox ignores it
            rp.SetBindGroup(1, objectBindGroup_, 1, &zeroOffset);
            rp.SetBindGroup(2, materialBindGroup(scene::Material{}));
            rp.Draw(3);
            ++stats_.drawCalls;
            // Counted in the legacy total but not in `geometry`: it is one triangle of sky-sized
            // fragment work, and a geometry budget that a resolution change moves is not one.
            ++stats_.triangles;
            ++stats_.state.pipelineBinds;
            stats_.state.bindGroupBinds += 2;
            });
        }
        // ---- the atmospheric sky layer (ADR-230) ----
        //
        // After the sky and before the water, for the same reason the sky is where it is: it is
        // behind everything that is not sky, and the things composited over it -- water, motes,
        // spores -- have to be able to composite over it. Skipped outright when nothing is live,
        // which is what makes "effects disabled" a real arm rather than a frame that renders the
        // same pixels through one more branch.
        //
        // Note it draws whether or not the skybox above did: a comet does not require a procedural
        // sky to exist, and making it depend on one is how the effect ends up invisible in exactly
        // the scene somebody built to show it off.
        if (drawAtmosphere_ && atmospherePipeline_ != nullptr) {
            draws.push_back([&](wgpu::RenderPassEncoder& rp) {
            rp.SetPipeline(atmospherePipeline_);
            const std::uint32_t zeroOffset = 0; // layout requires group 1; this draw ignores it
            rp.SetBindGroup(1, objectBindGroup_, 1, &zeroOffset);
            rp.SetBindGroup(2, materialBindGroup(scene::Material{}));
            rp.Draw(3);
            ++stats_.drawCalls;
            // Counted with the sky and not with the geometry: it is one triangle of sky-sized
            // fragment work, and a geometry budget a resolution change moves is not one.
            ++stats_.triangles;
            ++stats_.state.pipelineBinds;
            stats_.state.bindGroupBinds += 2;
            });
        }
        // ---- ADR-1879: the portal view, over the opaque world and under the water (which reflects it) ----
        if (portalOn && portalSource_ != nullptr && portalPipeline_) {
            endScenePass();
            wgpu::RenderPassDescriptor portalPass = pass;
            for (auto& attachment : attachments) {
                attachment.loadOp = wgpu::LoadOp::Load;
            }
            depth.depthLoadOp = wgpu::LoadOp::Load;
            portalPass.label = "portal-view";
            portalPass.timestampWrites = timeline_->mark("portal", gpu::FrameTimeline::PassKind::Render);
            // ADR-1901: the plane is pulled toward the eye by a share of the opening's width (Gate B's fixed 25 m covered
            // Gate A's shard storm round the opening, and at a world scale of 0.4 it reached far out of the wall)
            const float margin = std::max(1.0f, 0.3f * scene.corruption.width);
            const float params[4] = {scene.portal.crossed ? 1.0f : 0.0f, 1.0f, margin, 0.0f};
            gpu::writeBuffer(context_.queue(), portalParams_, 0, params, sizeof(params));
            std::array<wgpu::BindGroupEntry, 3> be{};
            be[0].binding = 0;
            be[0].textureView = (portalSource_ != nullptr ? portalSource_ : portalRenderer_.get())->sceneHdrTexture().CreateView();
            be[1].binding = 1;
            be[1].sampler = portalSampler_;
            be[2].binding = 2;
            be[2].buffer = portalParams_;
            be[2].size = 16;
            wgpu::BindGroupDescriptor gd{};
            gd.label = "portal-view";
            gd.layout = portalLayout_;
            gd.entryCount = be.size();
            gd.entries = be.data();
            const wgpu::BindGroup group = context_.device().CreateBindGroup(&gd);
            gpu::encodePass(timeline_.get(), encoder, portalPass, hdr_.width(), hdr_.height(),
                            [&](wgpu::RenderPassEncoder& pp, bool) {
                                pp.SetPipeline(portalPipeline_);
                                pp.SetBindGroup(0, frameBindGroup_);
                                pp.SetBindGroup(1, group);
                                pp.Draw(3);
                            });
            ++stats_.drawCalls;
            pass.label = "scene-pass-after-portal";
            pass.timestampWrites = timeline_->mark("scene", gpu::FrameTimeline::PassKind::Render);
        }
        // ---- water (ADR-099) ----
        // After the sky and before the particles: the surface has to composite over the bed and
        // the bank, which are opaque and already drawn, and the motes and spores above it have to
        // composite over the surface. Its own pipeline, so the branch it needs is not in the
        // shader every other entity in the world runs.
        // ---- ADR-1286: the cinematic water path reads the lit opaque frame ----
        // When a water material this frame is cinematic, the pass is split here (as it is around the SDF
        // raymarch): the frame so far -- opaque world, sky, atmosphere -- is copied, and the water reflects
        // and refracts the copy. No cinematic water, no split: the frame is the one it always was.
        // ADR-1603: one refraction phase for the cinematic water and the refractive procedural surfaces: one split,
        // one copy, then the water, then the refractive surfaces (each reads the frame as it stood before either).
        const bool cinematicWater = !water.empty() && water_->ready() && water_->anyCinematic();
        const bool refractiveSurfaces = procedurals_->refractionPhase();
        // ADR-1819: the entities' glass too; ADR-1820: and the glossy SSR, which reads the copy (and only reads it)
        // ADR-2022: a cinematic surface that asks for the frame's blended meshes in its reflection. Gated on there being
        // a blended draw this frame, so a scene with the key on and nothing blended in view pays nothing either.
        const bool blendedIntoCopy = cinematicWater && !blended.empty() && qualitySettings_.waterBlendedReflection &&
                                     std::any_of(scene.waters.begin(),
                                                 scene.waters.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(
                                                                            scene.waters.size(), kMaxWaterMaterials)),
                                                 [](const scene::WaterSurface& w) {
                                                     return w.settings.reflectBlended && w.settings.cinematic();
                                                 });
        if (cinematicWater || refractiveSurfaces || !refractive.empty() || glossySsrActive) {
            endScenePass();
            const wgpu::Texture& src = hdr_.colorTexture();
            if (!refractionCopy_ || refractionCopy_.GetWidth() != hdr_.width() ||
                refractionCopy_.GetHeight() != hdr_.height() || (blendedIntoCopy && !refractionCopyRenderable_)) {
                wgpu::TextureDescriptor td{};
                td.label = "refraction-copy";
                td.size = {hdr_.width(), hdr_.height(), 1};
                td.format = kHdrFormat;
                td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
                // ADR-2022: renderable only when blended meshes are to be drawn into it. Once made renderable it stays
                // so until the next resize: the usage changes no pixel, only what the copy may be bound as.
                refractionCopyRenderable_ = blendedIntoCopy;
                if (blendedIntoCopy) {
                    td.usage |= wgpu::TextureUsage::RenderAttachment;
                }
                refractionCopy_ = context_.device().CreateTexture(&td);
                refractionCopyView_ = refractionCopy_.CreateView();
                water_->setSceneColor(refractionCopyView_);
                rebuildFrameBindGroups(); // frameBindGroupRefract_ binds the new copy
            }
            wgpu::TexelCopyTextureInfo from{};
            from.texture = src;
            wgpu::TexelCopyTextureInfo to{};
            to.texture = refractionCopy_;
            const wgpu::Extent3D extent{hdr_.width(), hdr_.height(), 1};
            encoder.CopyTextureToTexture(&from, &to, &extent);
            for (auto& attachment : attachments) {
                attachment.loadOp = wgpu::LoadOp::Load;
            }
            depth.depthLoadOp = wgpu::LoadOp::Load;
            // ---- ADR-2022: the frame's blended meshes, drawn a second time, into the copy ----
            // The same draws the end of this pass makes (same pipelines, same order, same depth test against the opaque
            // depth), aimed at the copy instead of the frame. Their pipelines write the colour target only -- the four
            // auxiliary targets are masked (ADR-035) -- so the pass binds the frame's own auxiliary targets and they come
            // out untouched: no scratch target is allocated. Its own timestamp label, so a profile shows what it costs.
            if (blendedIntoCopy) {
                std::array<wgpu::RenderPassColorAttachment, kSceneTargetCount> intoCopy = attachments;
                intoCopy[0].view = refractionCopyView_;
                wgpu::RenderPassDescriptor copyPass = pass;
                copyPass.label = "water-blended-into-copy";
                copyPass.colorAttachments = intoCopy.data();
                copyPass.timestampWrites = timeline_->mark("waterblend", gpu::FrameTimeline::PassKind::Render);
                gpu::encodePass(timeline_.get(), encoder, copyPass, hdr_.width(), hdr_.height(),
                                [&](wgpu::RenderPassEncoder& rp, bool first) {
                                    const DrawCounters counters = holdCounters(first);
                                    rp.SetBindGroup(0, frameBindGroup_);
                                    rp.SetBindGroup(3, iblBindGroup_);
                                    drawItems(rp, blended, true);
                                });
                stats_.waterBlendedCopyDraws += static_cast<std::uint32_t>(blended.size());
            }
            pass.label = "scene-pass-after-refraction-copy";
            pass.timestampWrites = timeline_->mark("scene", gpu::FrameTimeline::PassKind::Render);
        }
        // ADR-1820: the glossy surfaces again, adding their screen-space reflection's difference from the environment's,
        // before anything is drawn over them (the water, the glass): the frame they reflect is the copy just taken.
        if (glossySsrActive) {
            draws.push_back([&](wgpu::RenderPassEncoder& rp) {
            rp.SetBindGroup(0, frameBindGroupRefract_);
            rp.SetBindGroup(3, glossySsr_->bindGroup(iblEntries_));
            for (const DrawItem& item : glossy) {
                const GpuMesh& mesh = *item.geometry;
                const auto& m = item.entity->material;
                rp.SetPipeline(item.cullsBack() ? entitySsrCull_ : entitySsrNoCull_);
                rp.SetBindGroup(1, objectBindGroup_, 1, &item.offset);
                rp.SetBindGroup(2, materialBindGroup(m));
                rp.SetVertexBuffer(0, mesh.vertices);
                rp.SetIndexBuffer(*item.indices, wgpu::IndexFormat::Uint32);
                rp.DrawIndexed(mesh.indexCount);
                ++stats_.state.pipelineBinds;
                stats_.state.bindGroupBinds += 2;
                ++stats_.state.vertexBufferBinds;
                ++stats_.state.indexBufferBinds;
                stats_.geometry.camera.record(mesh.indexCount, 1, false);
                ++stats_.drawCalls;
            }
            rp.SetBindGroup(0, frameBindGroup_);
            rp.SetBindGroup(3, iblBindGroup_);
            });
        }
        if (!water.empty() && water_->ready()) {
            draws.push_back([&](wgpu::RenderPassEncoder& rp) {
            // ADR-916: a material with tears and one without are drawn by two pipelines, so the bind
            // follows the item -- once per frame for a scene whose waters agree.
            const wgpu::RenderPipeline* bound = nullptr;
            for (const auto& item : water) {
                const wgpu::RenderPipeline& pipeline = water_->pipeline(item.water);
                if (&pipeline != bound) {
                    rp.SetPipeline(pipeline);
                    bound = &pipeline;
                    ++stats_.state.pipelineBinds;
                }
                const GpuMesh& mesh = *item.geometry;
                const std::uint32_t waterOffset = water_->offset(item.water);
                rp.SetBindGroup(1, objectBindGroup_, 1, &item.offset);
                rp.SetBindGroup(2, water_->bindGroup(item.water), 1, &waterOffset);
                rp.SetVertexBuffer(0, mesh.vertices);
                rp.SetIndexBuffer(*item.indices, wgpu::IndexFormat::Uint32);
                rp.DrawIndexed(mesh.indexCount);
                stats_.geometry.camera.record(mesh.indexCount, 1, false);
                stats_.state.bindGroupBinds += 2;
                ++stats_.state.vertexBufferBinds;
                ++stats_.state.indexBufferBinds;
                ++stats_.drawCalls;
            }
            if (water_->drawSpray(rp) > 0) { // ADR-3199
                ++stats_.state.pipelineBinds;
                ++stats_.state.bindGroupBinds;
                ++stats_.drawCalls;
            }
            });
        }
        // ADR-1820: a glass in a frame with glossy reflections sees the reflections behind it (a glass sphere on a
        // reflecting floor otherwise shows the floor unreflected through it): the frame is copied again for it, after
        // the reflections and the water. Only then -- a frame without glossy SSR, or without glass, is as it was, and the
        // water read the first copy.
        if (glossySsrActive && !refractive.empty()) {
            endScenePass();
            wgpu::TexelCopyTextureInfo from{};
            from.texture = hdr_.colorTexture();
            wgpu::TexelCopyTextureInfo to{};
            to.texture = refractionCopy_;
            const wgpu::Extent3D extent{hdr_.width(), hdr_.height(), 1};
            encoder.CopyTextureToTexture(&from, &to, &extent);
            pass.label = "scene-pass-after-glossy-ssr-copy";
            pass.timestampWrites = timeline_->mark("scene", gpu::FrameTimeline::PassKind::Render);
        }
        draws.push_back([&](wgpu::RenderPassEncoder& rp) {
        // ADR-1603: the refractive procedural surfaces, through the frame group that binds the copy.
        if (!refractive.empty()) {
            // ADR-1819: the refractive entities, as ADR-1603's procedurals are drawn: their depth first (one shade a
            // pixel however many overlap), then their colour, through the frame group that binds the copy.
            rp.SetBindGroup(0, frameBindGroupRefract_);
            for (const bool layDown : {true, false}) {
                for (const DrawItem& item : refractive) {
                    const GpuMesh& mesh = *item.geometry;
                    const auto& m = item.entity->material;
                    const bool culls = item.cullsBack();
                    rp.SetPipeline(layDown ? (culls ? entityRefractDepthCull_ : entityRefractDepth_)
                                           : (culls ? entityRefractCull_ : entityRefractNoCull_));
                    rp.SetBindGroup(1, objectBindGroup_, 1, &item.offset);
                    rp.SetBindGroup(2, materialBindGroup(m));
                    rp.SetVertexBuffer(0, mesh.vertices);
                    rp.SetIndexBuffer(*item.indices, wgpu::IndexFormat::Uint32);
                    rp.DrawIndexed(mesh.indexCount);
                    ++stats_.state.pipelineBinds;
                    stats_.state.bindGroupBinds += 2;
                    ++stats_.state.vertexBufferBinds;
                    ++stats_.state.indexBufferBinds;
                    if (!layDown) {
                        stats_.geometry.camera.record(mesh.indexCount, 1, false);
                        ++stats_.drawCalls;
                    }
                }
            }
            rp.SetBindGroup(0, frameBindGroup_);
            rp.SetBindGroup(3, iblBindGroup_);
        }
        if (refractiveSurfaces) {
            rp.SetBindGroup(0, frameBindGroupRefract_);
            procedurals_->drawRefractive(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); });
            rp.SetBindGroup(0, frameBindGroup_);
            rp.SetBindGroup(3, iblBindGroup_);
        }
        // ADR-1073: wire lines, over every opaque surface and the sky, before the grid and the particles.
        procedurals_->drawWire(rp, scene, [this](const scene::Material& m) { return materialBindGroup(m); });
        drawItems(rp, grid, false);
        bool particlesBoundGroup0 = false;
        if (toggles_.particles && !particlesHidden) { // Hidden: not drawn, still simulated (a Layers switch)
            particlesBoundGroup0 = particles_->draw(rp, scene);
            stats_.drawCalls += particles_->stats().systems;
        }
        // ADR-703: the camera-facing strips, beside the particles and before the blended meshes.
        // Nothing at all -- no bind, no upload -- when the frame has no strip (the gate).
        // ADR-3462: under clouds, its lines of light (lightning) wait for the cloud composite, which would paint
        // over them whatever the cloud's distance.
        ribbons_->draw(rp, frameBindGroup_, scene.ribbons, lightOverClouds);
        stats_.drawCalls += ribbons_->stats().draws;
        // ADR-3238: the specks contacts throw. It binds a group 1 of its own.
        if (contactAnswers_->draw(rp, frameBindGroup_, scene.answers.bursts, scene.camera.position, static_cast<float>(time.deltaTime))) {
            stats_.drawCalls += contactAnswers_->stats().bursts;
        }
        stats_.contactBursts = contactAnswers_->stats().bursts;
        stats_.contactSpecks = contactAnswers_->stats().specks;
        // ADR-1862: a mesh's own triangle edges, read from the buffers the lit pass just drew. Nothing at all -- no
        // bind, no upload -- unless the scene's mesh wire is active (the gate).
        meshWire_->draw(rp, frameBindGroup_, scene, [this](scene::MeshId id) {
            MeshWireGeometry g;
            if (id < meshes_.size() && meshes_[id].indexCount != 0) {
                g.vertices = meshes_[id].vertices;
                g.indices = meshes_[id].indices;
                g.vertexBytes = meshes_[id].vertices.GetSize();
                g.indexCount = meshes_[id].indexCount;
            }
            return g;
        });
        stats_.drawCalls += meshWire_->stats().draws;
        // Wave 3: the analytic proxy shells, beside the ribbons. They read the linear depth through
        // the frame group only when the prepass resolved it this frame. Nothing at all -- no bind, no
        // upload -- when the frame has no shell (the gate); group 2 is rebound by every lit draw after.
        shells_->draw(rp, frameBindGroup_, iblBindGroup_, scene.shells, needsDepthPrepass);
        stats_.drawCalls += shells_->stats().draws;
        // The particle draw rebinds group 0 with its own layout. Asked of the draw itself, not of `stats().systems`:
        // update() does not count a system the live distance cull skipped, and draw() still binds for it.
        if (particlesBoundGroup0 && !blended.empty()) {
            rp.SetBindGroup(0, frameBindGroup_);
        }
        if (!seeThrough) {
            drawItems(rp, blended, true);
        }
        });
        endScenePass();
        // ---- ADR-3446: the see-through meshes on their own, for the clouds ----
        // They write no depth, so the clouds are marched and composited as if they were not there. With clouds in view
        // they are therefore not drawn into the frame above: they are shaded once, over nothing, against the opaque
        // depth, and the cloud composite lays them over the frame on the right side of the cloud at each pixel. Their
        // nearest distance is a depth-only draw into a buffer of its own. Nothing at all without clouds or without a
        // blended mesh in view. AVGEN_NO_CLOUD_SEETHROUGH=1: the arm.
        if (seeThrough) {
            const std::uint32_t w = hdr_.width();
            const std::uint32_t h = hdr_.height();
            const auto make = [&](AuxTarget& target, wgpu::TextureFormat format, const char* label) {
                if (target.valid() && target.texture.GetWidth() == w && target.texture.GetHeight() == h) {
                    return false;
                }
                wgpu::TextureDescriptor td{};
                td.label = label;
                td.size = {w, h, 1};
                td.format = format;
                td.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
                target.texture = context_.device().CreateTexture(&td);
                target.view = target.texture.CreateView();
                return true;
            };
            make(seeColour_, kHdrFormat, "see-through-colour");
            make(seeLinear_, kLinearDepthFormat, "see-through-linear-depth");
            // the lit pipelines write five targets; for a blended one the four auxiliary writes are masked (ADR-035).
            // These stand in, cleared and thrown away, so the pass neither loads nor stores the frame's own.
            const std::array<wgpu::TextureFormat, kAuxTargetCount> auxFormats = {kNormalFormat, kVelocityFormat,
                                                                                kEmissionFormat, kIdFormat};
            for (std::uint32_t i = 0; i < kAuxTargetCount; ++i) {
                make(seeAux_[i], auxFormats[i], "see-through-unused");
            }
            if (make(seeRawDepth_, kDepthFormat, "see-through-depth")) {
                wgpu::BindGroupEntry entry{};
                entry.binding = 0;
                entry.textureView = seeRawDepth_.view;
                wgpu::BindGroupDescriptor desc{};
                desc.label = "see-through-linear-group";
                desc.layout = linearDepthLayout_;
                desc.entryCount = 1;
                desc.entries = &entry;
                seeLinearGroup_ = context_.device().CreateBindGroup(&desc);
            }
            wgpu::RenderPassDepthStencilAttachment nearest = depth;
            nearest.view = seeRawDepth_.view;
            nearest.depthLoadOp = wgpu::LoadOp::Clear;
            nearest.depthClearValue = 1.0f;
            nearest.depthStoreOp = wgpu::StoreOp::Store;
            wgpu::RenderPassDescriptor only{};
            only.label = "see-through-depth";
            only.depthStencilAttachment = &nearest;
            only.timestampWrites = timeline_->mark("clouds", gpu::FrameTimeline::PassKind::Render);
            gpu::encodePass(timeline_.get(), encoder, only, w, h, [&](wgpu::RenderPassEncoder& rp, bool first) {
                const DrawCounters counters = holdCounters(first);
                rp.SetBindGroup(0, frameBindGroupAux_);
                rp.SetBindGroup(3, iblBindGroup_);
                bool skinnedBound = false;
                for (const DrawItem& item : blended) {
                    const GpuMesh& mesh = *item.geometry;
                    if (item.skinned()) {
                        bindSkinned(rp, item, mesh, skinning_->seeDepthPipeline(), skinnedBound);
                    } else {
                        rp.SetPipeline(seeDepthPipeline_);
                        rp.SetBindGroup(1, objectBindGroup_, 1, &item.offset);
                    }
                    rp.SetBindGroup(2, materialBindGroup(item.entity->material));
                    rp.SetVertexBuffer(0, mesh.vertices);
                    rp.SetIndexBuffer(*item.indices, wgpu::IndexFormat::Uint32);
                    rp.DrawIndexed(mesh.indexCount);
                    ++stats_.drawCalls;
                }
            });
            wgpu::RenderPassColorAttachment toLinear{};
            toLinear.view = seeLinear_.view;
            toLinear.loadOp = wgpu::LoadOp::Clear;
            toLinear.storeOp = wgpu::StoreOp::Store;
            toLinear.clearValue = {1.0e7, 0.0, 0.0, 0.0};
            wgpu::RenderPassDescriptor linear{};
            linear.label = "see-through-linear";
            linear.colorAttachmentCount = 1;
            linear.colorAttachments = &toLinear;
            linear.timestampWrites = timeline_->mark("clouds", gpu::FrameTimeline::PassKind::Render);
            gpu::encodePass(timeline_.get(), encoder, linear, w, h, [&](wgpu::RenderPassEncoder& rp, bool) {
                rp.SetPipeline(linearDepthPipeline_);
                rp.SetBindGroup(0, frameBindGroupAux_);
                rp.SetBindGroup(1, seeLinearGroup_);
                rp.Draw(3);
            });
            std::array<wgpu::RenderPassColorAttachment, kSceneTargetCount> alone = attachments;
            for (std::uint32_t i = 0; i < kSceneTargetCount; ++i) {
                alone[i].view = i == 0 ? seeColour_.view : seeAux_[i - 1].view;
                alone[i].loadOp = wgpu::LoadOp::Clear;
                alone[i].clearValue = {0.0, 0.0, 0.0, 0.0};
                alone[i].storeOp = i == 0 ? wgpu::StoreOp::Store : wgpu::StoreOp::Discard;
            }
            wgpu::RenderPassDepthStencilAttachment against = depth;
            against.depthReadOnly = true;
            against.depthLoadOp = wgpu::LoadOp::Undefined;
            against.depthStoreOp = wgpu::StoreOp::Undefined;
            wgpu::RenderPassDescriptor colour = pass;
            colour.label = "see-through-colour";
            colour.colorAttachments = alone.data();
            colour.depthStencilAttachment = &against;
            colour.timestampWrites = timeline_->mark("clouds", gpu::FrameTimeline::PassKind::Render);
            gpu::encodePass(timeline_.get(), encoder, colour, w, h, [&](wgpu::RenderPassEncoder& rp, bool first) {
                const DrawCounters counters = holdCounters(first);
                rp.SetBindGroup(0, frameBindGroup_);
                rp.SetBindGroup(3, iblBindGroup_);
                drawItems(rp, blended, true);
            });
            seeThroughDrawn = true;
        }
    }
    stage(cpu.sceneEncodeMs);

    splitSubmission(encoder, "scene"); // ADR-2445
    // ---- ADR-1200: the Environment seam -- specialised renderers, over the lit scene and under the medium ----
    clouds_->clearDrawn(); // ADR-2581
    if (needsDepthPrepass) {
        EnvironmentFrame envFrame;
        envFrame.encoder = &encoder;
        envFrame.scene = &scene;
        envFrame.time = time;
        envFrame.frameUniforms = &frameUniforms_;
        envFrame.fields = fields_.get();
        envFrame.linearDepth = linearDepth_.view;
        if (seeThroughDrawn) { // ADR-3446
            envFrame.seeThrough = seeColour_.view;
            envFrame.seeThroughDepth = seeLinear_.view;
        }
        envFrame.hdr = hdr_.colorView();
        envFrame.emission = emission_.view;
        envFrame.depth = hdr_.depthView();
        envFrame.width = hdr_.width();
        envFrame.height = hdr_.height();
        envFrame.quality = &qualitySettings_;
        envFrame.timeline = timeline_.get();
        envFrame.haveCamera = true; // ADR-1344
        ecosystem_->setHostCulling(toggles_.ecosystemHostCull);
        envFrame.viewProj = frame.viewProj;
        envFrame.cameraPos = glm::vec3(frame.cameraPos);
        envFrame.cameraForward = glm::vec3(frame.cameraForward);
        envFrame.historyValid = havePrevViewProj_; // ADR-2100
        envFrame.convergeHistory = historyConvergence_; // ADR-3441
        envFrame.live = liveWindow_;
        envFrame.show = workContext_.show;
        for (EnvironmentRenderer* env : environments_) {
            if (env->wants(scene)) {
                env->encode(envFrame);
            }
        }
    }

    // ---- ADR-2127: the particle systems drawn over the clouds ----
    // The scene pass's targets, loaded, and its depth (read only: the particles write none). Nothing at all unless a
    // system asks for it, so every other frame is as it was.
    if (toggles_.particles && !particlesHidden && particles_->anyOverClouds(scene)) {
        std::array<wgpu::RenderPassColorAttachment, kSceneTargetCount> attachments{};
        attachments[0].view = hdr_.colorView();
        const std::array<wgpu::TextureView, kAuxTargetCount> auxViews = {normalRough_.view, velocity_.view,
                                                                         emission_.view, ids_.view};
        for (std::uint32_t i = 0; i < kAuxTargetCount; ++i) {
            attachments[i + 1].view = auxViews[i];
        }
        for (auto& a : attachments) {
            a.loadOp = wgpu::LoadOp::Load;
            a.storeOp = wgpu::StoreOp::Store;
        }
        wgpu::RenderPassDepthStencilAttachment depth{};
        depth.view = hdr_.depthView();
        depth.depthLoadOp = wgpu::LoadOp::Load;
        depth.depthStoreOp = wgpu::StoreOp::Store;
        wgpu::RenderPassDescriptor pass{};
        pass.label = "particles-over-clouds";
        pass.timestampWrites = timeline_->mark("particles.overclouds", gpu::FrameTimeline::PassKind::Render);
        pass.colorAttachmentCount = kSceneTargetCount;
        pass.colorAttachments = attachments.data();
        pass.depthStencilAttachment = &depth;
        gpu::encodePass(timeline_.get(), encoder, pass, hdr_.width(), hdr_.height(), [&](wgpu::RenderPassEncoder& rp, bool) {
            (void)particles_->draw(rp, scene, true); // nothing is drawn after it in this pass
        });
    }

    // ---- ADR-3462: lightning, over the clouds behind it and under the clouds in front ----
    if (lightOverClouds) {
        std::array<wgpu::RenderPassColorAttachment, kSceneTargetCount> attachments{};
        attachments[0].view = hdr_.colorView();
        const std::array<wgpu::TextureView, kAuxTargetCount> auxViews = {normalRough_.view, velocity_.view,
                                                                         emission_.view, ids_.view};
        for (std::uint32_t i = 0; i < kAuxTargetCount; ++i) {
            attachments[i + 1].view = auxViews[i];
        }
        for (auto& a : attachments) {
            a.loadOp = wgpu::LoadOp::Load;
            a.storeOp = wgpu::StoreOp::Store;
        }
        wgpu::RenderPassDepthStencilAttachment depth{};
        depth.view = hdr_.depthView();
        depth.depthLoadOp = wgpu::LoadOp::Load;
        depth.depthStoreOp = wgpu::StoreOp::Store;
        wgpu::RenderPassDescriptor pass{};
        pass.label = "light-over-clouds";
        pass.timestampWrites = timeline_->mark("light.overclouds", gpu::FrameTimeline::PassKind::Render);
        pass.colorAttachmentCount = kSceneTargetCount;
        pass.colorAttachments = attachments.data();
        pass.depthStencilAttachment = &depth;
        const bool drawn = clouds_->drawn();
        const std::uint32_t before = ribbons_->stats().draws;
        gpu::encodePass(timeline_.get(), encoder, pass, hdr_.width(), hdr_.height(), [&](wgpu::RenderPassEncoder& rp, bool) {
            ribbons_->drawLightOverClouds(rp, frameBindGroup_, scene.ribbons,
                                          drawn ? clouds_->airColourView() : wgpu::TextureView{},
                                          drawn ? clouds_->airDepthView() : wgpu::TextureView{});
        });
        stats_.drawCalls += ribbons_->stats().draws - before;
    }

    splitSubmission(encoder, "environment"); // ADR-2445
    // ---- volumetric atmosphere (ADR-032): raymarch + depth-aware composite ----
    // ADR-139: at `QualitySettings::volumeResolutionScale` of the scene's resolution, not a
    // hard-coded half. ADR-140: the two passes are timed separately as `volume.march` and
    // `volume.composite`.
    // Skipped entirely when Environment::volumeDensity is 0, so scenes without fog are unchanged.
    // ADR-2200: the volume's StandIn skips the march and leaves the analytic height fog. With volumetric lighting on,
    // the composite still runs, for the froxel grid alone (its own Draft treatment, volumetricLight).
    const DraftTreatment volumeTreatment = draftTreatment("volume");
    const bool volumeStandIn = volumeTreatment == DraftTreatment::StandIn;
    if (toggles_.volume && volumeTreatment != DraftTreatment::Hidden && !(portalOn && scene.portal.crossed)) { // ADR-1879: crossed, the frame is the other world's
        // ADR-2210: volumetric lighting's froxel grid first; the volume composite applies it (ADR-2217).
        {
            // Each frame light's place in the packed light buffer (its shadow view and flags live there), in the
            // order the frame uniforms hold them: `scene.lights`, enabled, at most eight -- the loop that fills
            // `frame.lights`.
            std::array<int, 8> packed{};
            std::array<bool, 8> shadowsAir{};
            packed.fill(-1);
            std::size_t n = 0;
            for (const auto& light : scene.lights) {
                if (!light.enabled || n >= kMaxLights) {
                    continue;
                }
                for (std::size_t j = 0; j < lightOrder_.size(); ++j) {
                    if (lightOrder_[j] == &light) {
                        packed[n] = static_cast<int>(j);
                        break;
                    }
                }
                shadowsAir[n] = light.castsShadow && light.volumetricShadow; // ADR-2214
                ++n;
            }
            volumetricLight_->update(scene, time, hdr_.width(), hdr_.height(), packed, shadowsAir, qualitySettings_,
                                     particles_->glowSystems());
            VolumetricLightInputs in;
            in.frameUniforms = frameUniforms_;
            in.lights = lightBuffer_;
            in.clusters = clusterBuffer_;
            in.shadowUniforms = shadows_->uniforms();
            in.shadowAtlas = shadows_->atlasView();
            in.shadowSampler = shadows_->comparisonSampler();
            in.terrainHeight = terrainHeightView();
            in.particleGlow = particles_->glowBuffer();
            volumetricLight_->encode(encoder, in, tier_ != QualityTier::Offline);
        }
        if (!volumeStandIn || volumetricLight_->apply().active) {
            volumes_->setMarchSkipped(volumeStandIn); // ADR-2200
            VolumetricLightApply apply = volumetricLight_->apply();
            if (apply.active && scene.environment.volumetricLight.cloudDepth && clouds_->drawn()) { // ADR-2581
                apply.cloudColour = clouds_->airColourView();
                apply.cloudDepth = clouds_->airDepthView();
            }
            // ADR-3191: an offline deliverable shades every placed volume; the live tiers cap the count.
            QualitySettings volumeQuality = qualitySettings_;
            if (offlineDeliverable_) {
                volumeQuality.volumeShadowedMax = 0;
            }
            volumes_->update(scene, time, hdr_.width(), hdr_.height(), hdr_.depthView(), fields_.get(),
                             particles_->glowSystems(), volumeQuality, apply);
            volumes_->encode(encoder, hdr_.colorView(), frameBindGroup_);
        }
    }
    stats_.volume = volumes_->stats();
    stats_.volumetricLight = volumetricLight_->stats();

    // ---- DF: screen-space distortion (Effect Library Wave 1) ----
    // After the volume composite and the debug pass, so fog, media and god rays bend with the scene;
    // before post layers, temporal capture and the post chain, so bloom, DoF and grading see the bent
    // image and the temporal ring captures it. The gate: a frame with no producer encodes nothing,
    // acquires nothing and writes nothing -- byte-identical to a frame without DF. The gate is
    // inside `encode` (it also resets the pass's stats, so a gate-held frame reports `encoded` false).
    {
        DistortionTargets df;
        df.viewProj = frame.viewProj;
        df.nearPlane = frame.clusterDepth.z;
        df.width = hdr_.width();
        df.height = hdr_.height();
        df.hdr = hdr_.colorTexture();
        df.hdrView = hdr_.colorView();
        df.depthView = hdr_.depthView();
        df.emissionView = emission_.view;
        df.frameBindGroup = frameBindGroup_;
        distortion_->encode(encoder, scene.distortion, df, *pool_);
    }
    stage(cpu.volumeEncodeMs);

    splitSubmission(encoder, "volumetric"); // ADR-2445
    // ---- post layers: HDR -> ping-pong HDR ----
    wgpu::TextureView finalHdr = hdr_.colorView();
    hdrOutput_ = hdr_.colorTexture();
    int ping = 0;
    shaders::SceneCameraUniforms layerCamera; // ADR-3330
    for (int c = 0; c < 4; ++c) {
        if (c < 3) {
            layerCamera.position[c] = frame.cameraPos[c];
        }
        layerCamera.right[c] = frame.cameraRight[c];
        layerCamera.up[c] = frame.cameraUp[c];
        layerCamera.forward[c] = frame.cameraForward[c];
        layerCamera.depthRange[c] = frame.depthRange[c];
    }
    // ADR-1935: one loop for both image stages -- Post before the temporal stage, Late after it.
    const auto runImageLayers = [&](shaders::LayerStage which) -> Result<void> {
        if (layerSet == nullptr) {
            return {};
        }
        for (const auto& layer : layerSet->layers()) {
            if (!layer->shown() || layer->stage != which) {
                continue;
            }
            auto* gpuLayer = shaderStack_->find(layer->id);
            if (gpuLayer == nullptr) {
                continue;
            }
            if (auto r = ensurePostTargets(hdr_.width(), hdr_.height()); !r) {
                return r;
            }
            ShaderFrameContext postCtx = shaderCtx;
            postCtx.inputImage = finalHdr;
            // ADR-3330: the depth buffer itself, which the scene pass always stores, and not the linear depth, which is
            // there only when something asked for the prepass. Nothing writes it from here to the debug pass.
            postCtx.sceneDepth = hdr_.depthView();
            postCtx.sceneCamera = layerCamera;
            gpuLayer->renderPasses(encoder, *layer, postCtx);
            wgpu::RenderPassColorAttachment color{};
            color.view = post_[ping].colorView();
            color.loadOp = wgpu::LoadOp::Clear;
            color.storeOp = wgpu::StoreOp::Store;
            wgpu::RenderPassDescriptor pass{};
            pass.label = which == shaders::LayerStage::Late ? "late-layer-pass" : "post-layer-pass";
            pass.colorAttachmentCount = 1;
            pass.colorAttachments = &color;
            pass.timestampWrites = timeline_->mark(which == shaders::LayerStage::Late ? "shaderlayer/late" : "shaderlayer",
                                                   gpu::FrameTimeline::PassKind::Render);
            // ADR-3274: a label per layer: one project's layers cost nothing alike
            const std::string cost = fmt::format("{} {}", which == shaders::LayerStage::Late ? "late-layer" : "post-layer", layer->id);
            pass.label = cost.c_str();
            Result<void> under;
            gpu::encodePass(timeline_.get(), encoder, pass, hdr_.width(), hdr_.height(), [&](wgpu::RenderPassEncoder& rp, bool) {
                if (layer->opacity < 1.0f) { // ADR-3390: the layer over the picture it read
                    if (auto r = shaderStack_->drawInput(rp, kHdrFormat, postCtx.inputImage); !r) {
                        under = r;
                    }
                }
                gpuLayer->drawOutput(rp, kHdrFormat, false, *layer, postCtx);
            });
            if (!under) {
                return under;
            }
            ++stats_.drawCalls;
            finalHdr = post_[ping].colorView();
            hdrOutput_ = post_[ping].colorTexture();
            ping = 1 - ping;
        }
        return {};
    };
    if (auto r = runImageLayers(shaders::LayerStage::Post); !r) {
        return r;
    }

    // ---- temporal media: capture the clean radiance, apply the temporal effects (ADR-410) ----
    //
    // Deliberately BEFORE the post chain. The ring must hold the scene's own radiance, not a
    // graded, bloomed, tone-mapped frame: post is a look, it changes when a grade changes, and a
    // history of looks cannot be rebuilt by re-rendering. Capturing here is what makes the family
    // a cache of a pure function rather than an accumulator, which is the whole of ADR-410.
    {
        TemporalFrameInputs temporalIn;
        temporalIn.sceneHdr = finalHdr;
        temporalIn.velocity = velocity_.view;
        temporalIn.width = hdr_.width();
        temporalIn.height = hdr_.height();
        // The frame index, not the render time: `beginFrame` distinguishes a repeat from a jump by
        // comparing indices, and a float second cannot be compared for equality to do that.
        temporalIn.frameIndex = time.frameIndex;
        temporalIn.renderTime = time.renderTime;
        // ADR-1931: the stride is anchored to the timeline's frame, known when the clock is fixed-step.
        if (timelineFrameRate_ > 0.0) {
            temporalIn.captureFrame = static_cast<std::uint64_t>(std::llround(std::max(time.renderTime, 0.0) * timelineFrameRate_));
            temporalIn.haveCaptureFrame = true;
        }
        temporalIn.settings = inheritedTemporal_ != nullptr ? inheritedTemporal_ : &scene.temporal;
        temporalIn.resolutionScale = qualitySettings_.temporalHistoryScale;
        temporalIn.hdrFormat = kHdrFormat;
        // ADR-1934: the identity gate reads the identifier target through each entity's slot.
        const scene::TemporalSettings& ts = inheritedTemporal_ != nullptr ? *inheritedTemporal_ : scene.temporal;
        if (ts.slit.enabled && ts.slit.gate > 0.5f) {
            temporalSlots_.resize(scene.entities.size());
            for (std::size_t i = 0; i < scene.entities.size(); ++i) {
                temporalSlots_[i] = scene.entities[i].temporalSlot;
            }
            temporalIn.identifier = ids_.view;
            temporalIn.entitySlots = &temporalSlots_;
        }
        if (toggles_.post) {
            finalHdr = temporal_->run(encoder, temporalIn, *pool_);
        }
        stats_.temporal = temporal_->stats();
    }
    // ---- ADR-1935: late layers, on what the temporal stage returned ----
    // The temporal stage may return a pool texture rather than one of the post targets; the late loop writes the
    // post target `ping` points at, which is never the one holding `finalHdr` when that is a post target.
    if (auto r = runImageLayers(shaders::LayerStage::Late); !r) {
        return r;
    }
    // ---- debug drawing (ADR-031): whatever the host queued this frame, over the lit scene ----
    //
    // ADR-1931: AFTER the temporal stage, which captures the frame into its history. Drawn before it, as it was, the
    // overlays (`--debug-draw` bounds, lights, paths) were written into the ring and smeared through every temporal
    // effect for as long as the history reached. Drawn into whatever the temporal stage returned, with the scene's
    // depth (the same size), so it still sits in the picture and is still graded by the post chain.
    if (!debug_->empty()) {
        debug_->upload();
        wgpu::RenderPassColorAttachment colour{};
        colour.view = finalHdr;
        colour.loadOp = wgpu::LoadOp::Load;
        colour.storeOp = wgpu::StoreOp::Store;
        wgpu::RenderPassDepthStencilAttachment depth{};
        depth.view = hdr_.depthView();
        depth.depthLoadOp = wgpu::LoadOp::Load;
        depth.depthStoreOp = wgpu::StoreOp::Store;
        wgpu::RenderPassDescriptor pass{};
        pass.label = "debug-pass";
        pass.colorAttachmentCount = 1;
        pass.colorAttachments = &colour;
        pass.depthStencilAttachment = &depth;
        pass.timestampWrites = timeline_->mark("debug", gpu::FrameTimeline::PassKind::Render);
        wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass);
        debug_->render(rp, frameBindGroup_, debugDepthTest_);
        rp.End();
        debug_->clear();
    }


    splitSubmission(encoder, "postLayers"); // ADR-2445
    // ---- built-in post chain: DoF, motion blur, bloom, grading ----
    {
        PostFrameInputs postIn;
        postIn.sceneHdr = finalHdr;
        postIn.depth = hdr_.depthView();
        postIn.velocity = velocity_.view; // ADR-040: motion blur reconstructs from it
        // ADR-039's selective bloom: weight the bloom by how much of a pixel's radiance is actually
        // *emitted*, so a brightly lit surface stops glowing like a light source. The target has
        // always been written -- the debug view reads it -- and was never handed to the post chain,
        // so `post/bloom/emissionWeight` resolved, ran and changed nothing.
        postIn.emission = emission_.view;
        postIn.normal = normalRough_.view; // ADR-1072: the outline's crease test
        // ADR-035's identifier target, wired for the same reason the emission target above was:
        // `post/output/sharpenId` was a registered, round-tripping parameter whose shader path
        // exists and is tested, and which could not affect any frame a user rendered, because
        // nothing ever set this view and `fs_sharpen` gates the mask on its presence. Built, and
        // unreachable -- the failure family that has now bitten five times in this session.
        //
        // Default-neutral by construction: `sharpenId` is 0 by default and the shader's mask is
        // `identifierAvailable > 0.5 && maskId != 0u`, so with the default the mask stays 1.0 and
        // every existing frame is unchanged. Proved rather than asserted -- see ADR-372.
        postIn.identifier = ids_.view;
        postIn.width = hdr_.width();
        postIn.height = hdr_.height();
        postIn.prevViewProj = havePrevViewProj_ ? prevViewProj_ : frame.viewProj;
        postIn.invViewProj = frame.invViewProj;
        postIn.cameraPos = scene.camera.position;
        postIn.frameIndex = time.frameIndex;
        postIn.renderTime = time.renderTime;                         // ADR-1065
        postIn.tapScale = qualitySettings_.postEffectTapScale;     // ADR-1065
        // ADR-037/040: the shutter that sets the motion-blur length belongs to the camera. The
        // engine already mirrors the whole lens into post settings; a scene driven through this
        // renderer directly may not have, so the shutter is taken from the camera either way.
        scene::PostSettings postSettings = postOf(scene);
        postSettings.lens.shutterAngle = scene.camera.lens.shutterAngle;
        // ADR-1024: the live floor on the scene's FXAA. 0 everywhere but the live editor.
        postSettings.antialias = std::max(postSettings.antialias, qualitySettings_.antialiasFloor);
        // ADR-1083: the live ladder's gates. Closed, the pass is skipped as though the scene had not
        // asked for it (amount 0 / disabled are the post chain's own "off"); open, nothing changes.
        if (!qualitySettings_.motionBlur) {
            postSettings.motionBlurAmount = 0.0f;
        }
        if (!qualitySettings_.depthOfField) {
            postSettings.dofEnabled = false;
        }
        // ADR-1094: the gather effects' taps. Motion blur's samples here; depth of field's cap in the post chain.
        if (qualitySettings_.postEffectQuality < 0.999f) {
            const float q = std::clamp(qualitySettings_.postEffectQuality, 0.125f, 1.0f);
            postSettings.motionBlurSamples = std::max<std::uint32_t>(
                4u, static_cast<std::uint32_t>(std::lround(static_cast<float>(postSettings.motionBlurSamples) * q)));
        }
        postIn.effectQuality = qualitySettings_.postEffectQuality;
        postIn.settings = &postSettings;
        postIn.antialias = toggles_.antialias; // ADR-187
        postIn.composition = &scene.composition; // ADR-038 depth layers grade the composite
        if (toggles_.post) {
            finalHdr = postProcessor_->run(encoder, postIn, *pool_);
        }
        if (toggles_.post && postProcessor_->outputTexture() != nullptr) {
            hdrOutput_ = postProcessor_->outputTexture();
        }
        stats_.post = postProcessor_->stats();
        stats_.transientTextures = static_cast<std::uint32_t>(pool_->size());
    }
    prevViewProj_ = frame.viewProj;
    havePrevViewProj_ = true;
    stage(cpu.postEncodeMs);

    // ---- pass 2: tonemap -> target ----
    {
        auto pipeline = tonemapPipelineFor(target.format);
        if (!pipeline) {
            return std::unexpected(pipeline.error());
        }
        wgpu::RenderPassColorAttachment color{};
        color.view = target.view;
        color.loadOp = wgpu::LoadOp::Clear;
        color.storeOp = wgpu::StoreOp::Store;
        color.clearValue = {0.0, 0.0, 0.0, 1.0};
        wgpu::RenderPassDescriptor pass{};
        pass.label = "tonemap-pass";
        pass.colorAttachmentCount = 1;
        pass.colorAttachments = &color;
        pass.timestampWrites = timeline_->mark("tonemap", gpu::FrameTimeline::PassKind::Render);
        gpu::encodePass(timeline_.get(), encoder, pass, target.width, target.height, [&](wgpu::RenderPassEncoder& rp, bool) {
        rp.SetPipeline(*pipeline);
        rp.SetBindGroup(0, finalHdr.Get() == hdr_.colorView().Get() ? tonemapBindGroup_ : tonemapBindGroupFor(finalHdr));
        rp.Draw(3);
        }, gpu::RowCost::Even);
        ++stats_.drawCalls;
        ++stats_.triangles; // as the skybox above: a fullscreen triangle, not scene geometry
        ++stats_.state.pipelineBinds;
        ++stats_.state.bindGroupBinds;
    }
    // ---- overdraw / fragment-density counting (ADR-115): opt-in, and only opt-in ----
    //
    // This pass exists only while one of the two views that read it is selected. It is not part of
    // the normal frame at any quality tier, because the technique it uses -- a fragment shader that
    // writes a storage buffer -- disables hidden-surface removal on the hardware this engine ships
    // on (see overdraw_count.wgsl), and a diagnostic that costs the frame it is diagnosing is not a
    // diagnostic worth having on by default.
    if (auxDebugView_ == AuxDebugView::Overdraw || auxDebugView_ == AuxDebugView::FragmentDensity) {
        // Say what this view cannot see, to whoever is looking at it. The pass covers plain opaque
        // entities only, so on a scene that is mostly procedural scatter it draws a confident,
        // detailed, *partial* picture -- which is worse than an empty one, because a blank view
        // announces its own failure and a partial view does not. An investigation into Glowmere's
        // quad overdraw selected this view, got the terrain and none of the ecology, and had to
        // build a CPU instrument instead (ADR-126). Warn once per selection, not per frame.
        if (!warnedOverdrawScope_ && !scene.procedurals.empty()) {
            log::warn("overdraw view: {} procedural object(s) are not counted -- this pass covers "
                      "plain opaque entities only, so the picture is partial",
                      scene.procedurals.size());
            warnedOverdrawScope_ = true;
        }
        encoder.ClearBuffer(overdrawBuffer_);
        if (!overdrawGroup_) {
            wgpu::BindGroupEntry entry{};
            entry.binding = 0;
            entry.buffer = overdrawBuffer_;
            entry.size = overdrawBufferBytes_;
            wgpu::BindGroupDescriptor desc{};
            desc.label = "overdraw-group";
            desc.layout = overdrawLayout_;
            desc.entryCount = 1;
            desc.entries = &entry;
            overdrawGroup_ = context_.device().CreateBindGroup(&desc);
        }
        wgpu::RenderPassDepthStencilAttachment depth{};
        depth.view = hdr_.depthView();
        // Load, not clear: this pass must not disturb the real scene depth the rest of the frame
        // still reads (linear depth, AO, water). `depthCompare = Always` in the pipeline means it
        // never tests against it anyway -- the attachment is here because a render pass needs one.
        depth.depthLoadOp = wgpu::LoadOp::Load;
        depth.depthStoreOp = wgpu::StoreOp::Discard;
        wgpu::RenderPassDescriptor pass{};
        pass.label = "overdraw-count-pass";
        pass.colorAttachmentCount = 0;
        pass.depthStencilAttachment = &depth;
        pass.timestampWrites = timeline_->mark("overdraw", gpu::FrameTimeline::PassKind::Render);
        wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass);
        rp.SetBindGroup(0, frameBindGroupAux_);
        rp.SetBindGroup(2, overdrawGroup_);
        rp.SetPipeline(overdrawCountPipeline_);
        // Opaque geometry only (the same list the depth prepass draws), and skinned characters are
        // skipped: this diagnostic answers "is static geometry overdrawing", the question the
        // renderer-upgrade audit's quad-overdraw finding was about, not a complete fragment count
        // for every subsystem. Procedural instances, SDFs, particles and transparency are outside
        // its scope for now.
        for (const auto& item : opaque) {
            if (item.skinned()) {
                continue;
            }
            const GpuMesh& mesh = *item.geometry;
            rp.SetBindGroup(1, objectBindGroup_, 1, &item.offset);
            rp.SetVertexBuffer(0, mesh.vertices);
            rp.SetIndexBuffer(*item.indices, wgpu::IndexFormat::Uint32);
            rp.DrawIndexed(mesh.indexCount);
        }
        rp.End();
    }
    // ---- auxiliary-target debug view (ADR-035): one target full-screen, over the finished frame ----
    //
    // **After** the tone map, not before it, and that is a correction rather than a preference
    // (forensics Phase 4.4). Drawn into the HDR target, which is where this pass used to live, every
    // diagnostic went through auto-exposure and a filmic curve on its way to the screen: a normal
    // encoded as 0.5 did not arrive as 0.5, an identifier's palette shifted with how bright the
    // scene happened to be, and a linear depth could not be read as a number at all -- 1.0 landed on
    // the screen as 202. A diagnostic whose values are a function of the picture it is diagnosing is
    // the kind of instrument this investigation exists to remove. Here the byte on the screen is the
    // value the shader wrote, up to the hardware's own encode on an sRGB target.
    // ADR-410: the ring is a texture ARRAY that the aux debug bind group does not carry, and
    // extending that group for one view would make every other view pay for a binding it never
    // samples. So this view is drawn by its own pass and returns before the aux chain, which is
    // also why the enum comment warns that this one is not an ADR-035 target.
    if (auxDebugView_ == AuxDebugView::TemporalHistory) {
        temporal_->encodeDebugView(encoder, target.view, target.width, target.height, target.format);
    } else if (auxDebugView_ != AuxDebugView::None) {
        auto auxPipeline = auxDebugPipelineFor(target.format);
        if (!auxPipeline) {
            return std::unexpected(auxPipeline.error());
        }
        if (!auxDebugGroup_) {
            std::array<wgpu::BindGroupEntry, 8> entries{};
            entries[0].binding = 0;
            entries[0].buffer = auxDebugUniforms_;
            entries[0].size = sizeof(AuxDebugUniforms);
            entries[1].binding = 1;
            entries[1].textureView = normalRough_.view;
            entries[2].binding = 2;
            entries[2].textureView = velocity_.view;
            entries[3].binding = 3;
            entries[3].textureView = emission_.view;
            entries[4].binding = 4;
            entries[4].textureView = ids_.view;
            entries[5].binding = 5;
            entries[5].textureView = ao_->output();
            entries[6].binding = 6;
            entries[6].textureView = linearDepth_.view;
            entries[7].binding = 7;
            entries[7].buffer = overdrawBuffer_;
            entries[7].size = overdrawBufferBytes_;
            wgpu::BindGroupDescriptor desc{};
            desc.label = "aux-debug-group";
            desc.layout = auxDebugLayout_;
            desc.entryCount = entries.size();
            desc.entries = entries.data();
            auxDebugGroup_ = context_.device().CreateBindGroup(&desc);
        }
        AuxDebugUniforms aux{};
        // Each view needs a default in the range of the quantity it shows, or it saturates and
        // reads as a silhouette. Velocity wants 40; FragmentDensity divides a 3x3 mean fragment
        // count and clamps to 1, so at a scale of 1 every shaded pixel is white and the view is a
        // black-and-white mask -- 8 puts an ordinary 1-8x shading load across the whole ramp.
        // Overdraw (mode 11) genuinely wants 1: there the scale is a band divisor, not a ceiling,
        // and one band per count is the palette those tools have always used.
        float defaultScale = 1.0f;
        if (auxDebugView_ == AuxDebugView::Velocity) {
            defaultScale = 40.0f;
        } else if (auxDebugView_ == AuxDebugView::FragmentDensity) {
            defaultScale = 8.0f;
        }
        aux.info = glm::vec4(static_cast<float>(auxDebugView_),
                             auxDebugScale_ > 0.0f ? auxDebugScale_ : defaultScale,
                             static_cast<float>(hdr_.width()), static_cast<float>(hdr_.height()));
        // The near and far planes the frame was actually built with, so a linear-depth display is
        // in metres against this camera rather than against a constant somebody has to remember.
        // The selected object's pick id is here for the object-depth view: -1 means "nothing
        // selected", which the shader shows as an empty frame rather than as object zero.
        float selectedId = -1.0f;
        if (!diagnosticEntity_.empty()) {
            if (const RenderObjectDiagnostic* selected = diagnosticObject(diagnosticEntity_); selected != nullptr) {
                selectedId = static_cast<float>(scene::packPickId(scene::PickSpace::Entity, selected->entityIndex));
            }
        }
        aux.depth = glm::vec4(diagnosticFrame_.nearPlane, diagnosticFrame_.farPlane, selectedId, 0.0f);
        gpu::writeBuffer(queue, auxDebugUniforms_, 0, &aux, sizeof(aux));
        wgpu::RenderPassColorAttachment colour{};
        colour.view = target.view;
        colour.loadOp = wgpu::LoadOp::Clear;
        colour.storeOp = wgpu::StoreOp::Store;
        colour.clearValue = {0.0, 0.0, 0.0, 1.0};
        wgpu::RenderPassDescriptor pass{};
        pass.label = "aux-debug-pass";
        pass.colorAttachmentCount = 1;
        pass.colorAttachments = &colour;
        pass.timestampWrites = timeline_->mark("auxdebug", gpu::FrameTimeline::PassKind::Render);
        wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass);
        rp.SetPipeline(*auxPipeline);
        rp.SetBindGroup(0, auxDebugGroup_);
        rp.Draw(3);
        rp.End();
        ++stats_.drawCalls;
        ++stats_.state.pipelineBinds;
        ++stats_.state.bindGroupBinds;
    }

    // ---- pass 3: the 2D composition over the finished picture (ADR-083) ----
    // Display-referred, after the tone map, loading the target rather than clearing it. Nothing
    // here knows what the scene was; that is the point.
    // ADR-3394: a shader layer of the stage over redraws one layer of it, at the output's size and in display colours.
    {
        struct Effects final : OverlayEffects {
            const shaders::ShaderLayerSet* set = nullptr;
            ShaderStack* stack = nullptr;
            gpu::TransientPool* textures = nullptr;
            gpu::FrameTimeline* timeline = nullptr;
            ShaderFrameContext context;
            std::vector<std::uint32_t> ran;
            std::uint32_t drawn = 0;

            [[nodiscard]] ShaderLayerGpu* on(const shaders::ShaderLayer& layer, std::uint32_t source) const {
                if (layer.stage != shaders::LayerStage::Over || layer.source != source || !layer.shown()) {
                    return nullptr;
                }
                ShaderLayerGpu* gpuLayer = stack->find(layer.id);
                return gpuLayer != nullptr && gpuLayer->usable() && !gpuLayer->drawsError() ? gpuLayer : nullptr;
            }
            [[nodiscard]] bool affects(std::uint32_t source) const override {
                return std::any_of(set->layers().begin(), set->layers().end(), [&](const auto& l) { return on(*l, source) != nullptr; });
            }
            [[nodiscard]] gpu::TransientPool& pool() override { return *textures; }
            // Every one on this source, in the layers' order, each reading what the one before it made.
            gpu::TransientTexture run(wgpu::CommandEncoder& encoder, std::uint32_t source, gpu::TransientTexture picture) override {
                for (const auto& layer : set->layers()) {
                    ShaderLayerGpu* gpuLayer = on(*layer, source);
                    if (gpuLayer == nullptr) {
                        continue;
                    }
                    ran.push_back(layer->id);
                    ShaderFrameContext ctx = context;
                    ctx.width = picture.width;
                    ctx.height = picture.height;
                    ctx.layerImage = picture.view;
                    gpuLayer->renderPasses(encoder, *layer, ctx);
                    const gpu::TransientTexture made = textures->acquire(picture.width, picture.height, kHdrFormat);
                    wgpu::RenderPassColorAttachment color{};
                    color.view = made.view;
                    color.loadOp = wgpu::LoadOp::Clear;
                    color.storeOp = wgpu::StoreOp::Store;
                    color.clearValue = {0.0, 0.0, 0.0, 0.0};
                    wgpu::RenderPassDescriptor pass{};
                    const std::string cost = fmt::format("over-layer {}", layer->id);
                    pass.label = cost.c_str();
                    pass.colorAttachmentCount = 1;
                    pass.colorAttachments = &color;
                    pass.timestampWrites = timeline->mark("shaderlayer/over", gpu::FrameTimeline::PassKind::Render);
                    gpu::encodePass(timeline, encoder, pass, picture.width, picture.height, [&](wgpu::RenderPassEncoder& rp, bool) {
                        if (layer->opacity < 1.0f) { // ADR-3390: over what it read, which here is the layer itself
                            if (auto r = stack->drawInput(rp, kHdrFormat, picture.view); !r) {
                                log::error("shader layer '{}': {}", layer->name, r.error().message);
                            }
                        }
                        gpuLayer->drawOutput(rp, kHdrFormat, false, *layer, ctx);
                    });
                    ++drawn;
                    textures->release(picture);
                    picture = made;
                }
                return picture;
            }
        } effects;
        const bool any = overlay_ != nullptr && layerSet != nullptr &&
                         std::any_of(layerSet->layers().begin(), layerSet->layers().end(),
                                     [](const auto& l) { return l->stage == shaders::LayerStage::Over; });
        if (any) {
            effects.set = layerSet;
            effects.stack = shaderStack_.get();
            effects.textures = pool_.get();
            effects.timeline = timeline_.get();
            effects.context = shaderCtx;
        }
        if (overlay_ != nullptr) {
            overlay_->encodeOverlay(encoder, target, any ? &effects : nullptr);
        }
        if (any) {
            stats_.drawCalls += effects.drawn;
            for (const auto& layer : layerSet->layers()) { // its source did not show: it starts over when that comes back
                if (layer->stage == shaders::LayerStage::Over && std::find(effects.ran.begin(), effects.ran.end(), layer->id) == effects.ran.end()) {
                    if (auto* gpuLayer = shaderStack_->find(layer->id)) {
                        gpuLayer->noteFadedOut();
                    }
                }
            }
        }
    }
    timeline_->resolve(encoder);
    pool_->endFrame();

    // ---- what the frame actually submitted (ADR-077) ----
    // Folded here, at the end of encoding, because this is the first moment every draw has been
    // recorded. The procedural renderer counts its own three budgets as it records them, and the
    // instance counts behind its indirect draws come from the last completed cull readback -- see
    // SubmittedGeometry::estimatedDraws for what that means.
    {
        const ProceduralStats& proc = procedurals_->stats();
        stats_.geometry.camera += proc.submittedCamera;
        stats_.geometry.depth += proc.submittedDepth;
        stats_.geometry.shadow += proc.submittedShadow;
        // The pre-cull figure, kept under a name that says so. Entities have neither LOD nor a
        // cull pass, so for them submitted and logical are the same number; this is the ecology's.
        stats_.geometry.logicalTriangles = proc.logicalTriangles;
        stats_.geometry.logicalInstances = proc.instances;
        stats_.drawCalls += proc.drawCalls;
        stats_.state += proc.state;
        stats_.state.renderPasses = timeline_->renderPasses();
        stats_.state.computePasses = timeline_->computePasses();
        stats_.unclassifiedPasses = timeline_->unclassifiedPasses();
        // Added to, not assigned: the fullscreen triangles counted during the pass above stay in
        // the legacy total, which is what `tests/rendering/test_gpu.cpp` pins and what the editor
        // status line has always shown.
        stats_.triangles += static_cast<std::uint32_t>(
            std::min<std::uint64_t>(stats_.geometry.camera.triangles, 0xFFFFFFFFull - stats_.triangles));
    }
    stage(cpu.tonemapEncodeMs);
    cpu.totalMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - renderStart).count();
    // AVGEN_FRAME_COUNTERS=1 prints the submission split. The headline `tris=` and `draws=` reach
    // the log through src/app, but the per-pass split, the staleness flags and the pass
    // classification do not, and a counter nobody can get at from a command line does not get read.
    static const bool dumpCounters = std::getenv("AVGEN_FRAME_COUNTERS") != nullptr;
    if (dumpCounters && time.frameIndex % 30 == 0) {
        const GeometryCounters& g = stats_.geometry;
        const SubmittedGeometry procShadow = procedurals_->stats().submittedShadow;
        log::info("submitted: camera {} tris / {} inst / {} draws ({} estimated, {} unmeasured); "
                  "depth {} / {} / {}; shadow {} / {} / {} over {} casters; logical {} tris / {} inst; "
                  "binds {}pipe {}group {}vb {}ib ({} redundant avoided); passes {}render {}compute "
                  "{}unclassified; shadow split: ecology {} tris / {} inst, entities {} tris / {} inst; "
                  "ecology cull: {} records, {} visible, {} casting",
                  g.camera.triangles, g.camera.instances, g.camera.draws, g.camera.estimatedDraws,
                  g.camera.unmeasuredDraws, g.depth.triangles, g.depth.instances, g.depth.draws,
                  g.shadow.triangles, g.shadow.instances, g.shadow.draws, stats_.shadowCasters,
                  g.logicalTriangles, g.logicalInstances, stats_.state.pipelineBinds,
                  stats_.state.bindGroupBinds, stats_.state.vertexBufferBinds,
                  stats_.state.indexBufferBinds, stats_.state.redundantBindsAvoided,
                  stats_.state.renderPasses, stats_.state.computePasses, stats_.unclassifiedPasses,
                  // The shadow budget split by who spent it. `geometry.shadow` sums the ecology's
                  // instanced draws and the entity meshes (terrain chunks among them), and those
                  // two have very different shapes -- thousands of small instanced draws against a
                  // handful of large single ones -- so the combined figure's triangles-per-instance
                  // says nothing about either. Without the split, "shadows submit 1.85x the
                  // camera's geometry" cannot be turned into a decision about what to change.
                  procShadow.triangles, procShadow.instances,
                  g.shadow.triangles - procShadow.triangles,
                  g.shadow.instances - procShadow.instances,
                  // ADR-287. The three numbers the ecology's caster gap was invisible in: how many
                  // instances the cull looked at, how many the camera kept, and how many the shadow
                  // maps are drawn from. The last two were ONE number until the second list existed
                  // -- 496 and 496 on this scene -- and nothing printed could have said so.
                  stats_.procedural.culledInstances + stats_.procedural.visibleInstances,
                  stats_.procedural.visibleInstances, stats_.procedural.shadowInstances);
    }
    // AVGEN_SHADOW_STATS=1 prints everything §15 asks a shadow diagnostic to expose, per frame and
    // per view: the cascade id, the depths it covers, the volume it covers them with, its texel,
    // both halves of its bias in the units each is applied in, the caster accounting, and the
    // light direction and camera position the fit was made from. One line per view, because a
    // cascade is the unit somebody is asking about.
    //
    // It is printed rather than only exposed because a counter nobody can get at from a command
    // line does not get read -- the same reason AVGEN_FRAME_COUNTERS exists. Nothing here is
    // recomputed: every number is `ShadowRenderer::stats()`, which is written from `reportView`,
    // which is the same call that writes the uniform the shader reads.
    static const bool dumpShadow = std::getenv("AVGEN_SHADOW_STATS") != nullptr;
    if (dumpShadow && time.frameIndex % 30 == 0) {
        const ShadowStats& sh = stats_.shadows;
        log::info("shadows: {} view(s) ({} cascade, {} spot, {} point) at {}x{}; range {:.2f} m, "
                  "fade from {:.2f} m, coarsest texel {:.4f} m; splits {:.2f}/{:.2f}/{:.2f}/{:.2f}; "
                  "{} casters, {} entity draws, {} rejected by a view's own frustum; "
                  "light ({:.3f}, {:.3f}, {:.3f}) camera ({:.2f}, {:.2f}, {:.2f})",
                  sh.views, sh.cascades, sh.spots, sh.points, sh.resolution, sh.resolution, sh.range,
                  sh.fadeStart, sh.coarsestTexel, sh.splits[0], sh.splits[1], sh.splits[2],
                  sh.splits[3], stats_.shadowCasters, sh.entityDraws, sh.entitiesCulled,
                  sh.lightDirection.x, sh.lightDirection.y, sh.lightDirection.z, sh.cameraPosition.x,
                  sh.cameraPosition.y, sh.cameraPosition.z);
        for (std::uint32_t v = 0; v < sh.views && v < kMaxShadowViews; ++v) {
            const ShadowViewReport& r = sh.view[v];
            log::info("  view {} {}: depth {:.2f}..{:.2f} m, center ({:.2f}, {:.2f}, {:.2f}), "
                      "half-extent {:.2f} m, texel {:.4f} m, depth range {:.2f} m, "
                      "bias {:.4f} m = {:.6f} normalized, normal offset {:.4f} m, "
                      "{} draws, {} culled",
                      r.index, r.cascade ? "cascade" : (r.cube ? "cube face" : "spot"), r.nearDepth,
                      r.farDepth, r.center.x, r.center.y, r.center.z, r.orthoRadius,
                      r.texelWorldSize, r.depthRange, r.worldBias, r.depthBias, r.normalOffset,
                      r.entityDraws, r.entitiesCulled);
        }
    }
    // AVGEN_CPU_STAGES=1 prints the breakdown. It is reachable from the API as stats().cpu, but the
    // headless benchmark's own log line is in src/app and a measurement nobody can get at from a
    // command line does not get taken. Read once, like AVGEN_TIMELINE_RAW.
    static const bool dumpStages = std::getenv("AVGEN_CPU_STAGES") != nullptr;
    if (dumpStages && time.frameIndex % 30 == 0) {
        log::info("cpu stages (ms): total {:.3f} = uploads {:.3f} lights {:.3f} objects {:.3f} "
                  "fields {:.3f} sim {:.3f} particles {:.3f} procedural {:.3f} sdf {:.3f} "
                  "shadow {:.3f} background {:.3f} depth {:.3f} scene {:.3f} volume {:.3f} "
                  "post {:.3f} tonemap {:.3f} | unattributed {:.4f}",
                  cpu.totalMs, cpu.uploadsMs, cpu.lightsMs, cpu.objectsMs, cpu.fieldsMs,
                  cpu.simulationMs, cpu.particlesMs, cpu.proceduralMs, cpu.sdfMs, cpu.shadowEncodeMs,
                  cpu.backgroundEncodeMs, cpu.depthEncodeMs, cpu.sceneEncodeMs, cpu.volumeEncodeMs,
                  cpu.postEncodeMs, cpu.tonemapEncodeMs, cpu.unattributedMs());
    }
    return {};
}

namespace {

Result<wgpu::Texture> makeReadbackTarget(gpu::Context& context, std::uint32_t width, std::uint32_t height) {
    wgpu::TextureDescriptor desc{};
    desc.label = "render-to-image";
    desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
    desc.dimension = wgpu::TextureDimension::e2D;
    desc.size = {width, height, 1};
    desc.format = wgpu::TextureFormat::RGBA8Unorm;
    wgpu::Texture texture = context.device().CreateTexture(&desc);
    if (!texture) {
        return fail("cannot create {}x{} readback texture", width, height);
    }
    return texture;
}

} // namespace

// ---- submission, timings and the image paths ----------------------------------------------------

Result<wgpu::Texture> SceneRenderer::renderSubmitted(const scene::Scene& scene, const FrameTime& time,
                                                     std::uint32_t width, std::uint32_t height,
                                                     const ShaderFrameInputs* shaderInputs) {
    auto texture = makeReadbackTarget(context_, width, height);
    if (!texture) {
        return texture;
    }
    gpu::TargetView target{.view = texture->CreateView(),
                           .format = wgpu::TextureFormat::RGBA8Unorm,
                           .width = width,
                           .height = height};
    if (auto r = resize(width, height); !r) {
        return std::unexpected(r.error());
    }
    wgpu::CommandEncoder encoder = context_.device().CreateCommandEncoder();
    if (auto r = render(encoder, scene, time, target, shaderInputs); !r) {
        return std::unexpected(r.error());
    }
    if (slicer_->failed()) { // ADR-3274: nothing more is submitted for it
        return slicer_->tooHeavy() ? fail("one step of the frame is too heavy at {}x{}: {}", width, height, slicer_->failure())
                                   : fail("the GPU did not run the frame's commands: {}", slicer_->failure());
    }
    // The three costs the live path does not pay here and the offline one does. They are outside
    // render(), so without them the CPU breakdown of an offline frame would stop at the last pass
    // encoded and the wall clock around it would be unexplained (ADR-077).
    const auto elapsed = [](std::chrono::steady_clock::time_point from) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
    };
    // ADR-2131: the frame's last command, so a frame the GPU never ran is an error rather than a black image
    if (!executionStamp_) {
        wgpu::BufferDescriptor bd{};
        bd.label = "render-execution-stamp";
        bd.size = 256;
        bd.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc;
        executionStamp_ = context_.device().CreateBuffer(&bd);
    }
    const std::uint64_t stamp = context_.encodeExecutionStamp(encoder, executionStamp_, 0);
    auto mark = std::chrono::steady_clock::now();
    wgpu::CommandBuffer commands = context_.finishStamped(encoder, "frame tail"); // ADR-2700
    stats_.cpu.finishMs = elapsed(mark);
    mark = std::chrono::steady_clock::now();
    context_.submit(commands);
    stats_.cpu.submitMs = elapsed(mark);
    collectFrameTimings();
    mark = std::chrono::steady_clock::now();
    context_.waitForQueue();
    stats_.cpu.queueWaitMs = elapsed(mark);
    if (splitSubmissions_ && std::getenv("AVGEN_SEGMENT_TIMING") != nullptr) {
        std::fprintf(stderr, "[segment] postChain+readback %.1f ms\n", stats_.cpu.submitMs + stats_.cpu.queueWaitMs);
    }
    stats_.cpu.totalMs += stats_.cpu.finishMs + stats_.cpu.submitMs + stats_.cpu.queueWaitMs;
    // Again after the queue drained: a frame submitted two or three frames ago has landed in the
    // readback ring by now, so the numbers reported alongside this frame are only that stale.
    collectFrameTimings();
    if (auto landed = gpu::readBuffer(context_, executionStamp_, 0, gpu::Context::kExecutionStampBytes); !landed) {
        return std::unexpected(landed.error());
    } else {
        std::uint64_t value = 0;
        std::memcpy(&value, landed->data(), sizeof value);
        if (value != stamp) {
            context_.reportNotExecuted("renderer frame");
            return fail("the GPU did not run the frame's commands (ADR-2131): {}", context_.lastError());
        }
    }
    // ADR-2700: and every earlier buffer of the frame, which a hang can discard while this one runs
    if (const std::string missing = context_.verifyLedgerNow(); !missing.empty()) {
        context_.reportNotExecuted(fmt::format("renderer frame, buffer(s) [{}]", missing));
        return fail("the GPU did not run all of the frame's commands (ADR-2700): {}", context_.lastError());
    }
    return texture;
}

// Pumps the frame timeline and fans its per-pass intervals out into stats(). Everything here is
// non-blocking: the timeline reports whichever frame's readback has completed, two or three back.
void SceneRenderer::collectFrameTimings() {
    timeline_->collect();
    // Each subsystem reads its own label off the timeline (msFor) and keeps the "did this pass run
    // at all this frame" bookkeeping it already had, so a pass that is off still reports -1.
    procedurals_->collectTimings();
    particles_->collectTimings();
    sdfs_->collectTimings();
    volumes_->collectTimings();
    simulation_->collectTimings();
    ao_->collectTimings();
    shadowMask_->collectTimings();
    closeCasters_->collectTimings();
    distortion_->collectTimings();

    stats_.gpuFrameMs = timeline_->frameMs();
    stats_.gpuPasses = static_cast<std::uint32_t>(timeline_->passes().size());
    // Re-read the procedural stats now that every pass has recorded its draws. The copy taken
    // during update() is made before a single draw exists, so any counter incremented while
    // recording -- indirect draws, empty draws -- was being thrown away and read back as zero.
    stats_.procedural = procedurals_->stats();
    if (toggles_.particles) {
        stats_.particles = particles_->stats();
    }
    stats_.sdf = sdfs_->stats();
    stats_.volume = volumes_->stats();
    stats_.simulation = simulation_->stats();
    stats_.skinning = skinning_->stats(); // ADR-086
    stats_.ao = ao_->stats();
    stats_.shadowMask = shadowMask_->stats();
    stats_.shadows.shadowMs = stats_.shadows.views > 0 ? timeline_->msFor("shadow") : -1.0;
    stats_.post.postMs = timeline_->msForPrefix("post/");

    // ---- frame-wide submission accounting (the performance spec's counters) ----
    stats_.indirectDraws = stats_.procedural.indirectDraws;
    stats_.emptyDraws = stats_.procedural.emptyIndirectDraws;
    stats_.skippedDraws = stats_.procedural.skippedIndirectDraws;
    stats_.visibleInstances = stats_.procedural.visibleInstances;
    stats_.culledInstances = stats_.procedural.culledInstances;
    for (std::size_t i = 0; i < 4; ++i) {
        stats_.lodCounts[i] = stats_.procedural.lodCounts[i];
    }
    // ADR-351. Copied rather than accumulated, for the reason the comment below gives about running
    // twice per submitted frame.
    stats_.entityLod.drawables = entityLod_.drawables;
    stats_.entityLod.demoted = entityLod_.demoted;
    stats_.entityLod.changed = entityLod_.changed;
    stats_.entityLod.held = entityLod_.held;
    stats_.entityLod.sourceTriangles = entityLod_.sourceTriangles;
    stats_.entityLod.drawnTriangles = entityLod_.drawnTriangles;
    for (std::size_t i = 0; i < entityLod_.rungCounts.size() && i < 8; ++i) {
        stats_.entityLod.rungs[i] = entityLod_.rungCounts[i];
    }
    // Assigned, not accumulated: this runs twice per submitted frame (once before the queue
    // drains and once after), and a counter that adds on each pass would double what it reports.
    stats_.computeDispatches = clusterDispatches_ + stats_.simulation.dispatches +
                               stats_.particles.dispatches + stats_.procedural.effectorDispatches +
                               stats_.procedural.cullDispatches;
    // ADR-1600: the procedural world's shadow draws and casters as well as the entities'. Rainbow World read "0 casters
    // ... 0 draws" beside a 1.7 ms shadow pass, because only entities were counted. Assigned, as above.
    const bool shadowsRan = stats_.shadows.views > 0 && !stats_.shadows.skippedNothingLit;
    stats_.shadowDraws = stats_.shadows.entityDraws + stats_.procedural.submittedShadow.draws;
    stats_.shadowCasters = stats_.shadows.entityCasters + (shadowsRan ? stats_.procedural.shadowCasterObjects : 0u);
}

Result<void> SceneRenderer::renderFrame(const scene::Scene& scene, const FrameTime& time,
                                        std::uint32_t width, std::uint32_t height,
                                        const ShaderFrameInputs* shaderInputs) {
    auto texture = renderSubmitted(scene, time, width, height, shaderInputs);
    if (!texture) {
        return std::unexpected(texture.error());
    }
    return {};
}

Result<gpu::Image8> SceneRenderer::renderToImage(const scene::Scene& scene, const FrameTime& time,
                                                 std::uint32_t width, std::uint32_t height,
                                                 const ShaderFrameInputs* shaderInputs) {
    auto texture = renderSubmitted(scene, time, width, height, shaderInputs);
    if (!texture) {
        return std::unexpected(texture.error());
    }
    return gpu::readTexture8(context_, *texture, width, height, false);
}

Result<gpu::ImageF> SceneRenderer::renderToImageFloat(const scene::Scene& scene, const FrameTime& time,
                                                      std::uint32_t width, std::uint32_t height,
                                                      const ShaderFrameInputs* shaderInputs) {
    auto texture = renderSubmitted(scene, time, width, height, shaderInputs);
    if (!texture) {
        return std::unexpected(texture.error());
    }
    if (hdrOutput_ == nullptr) {
        return fail("no HDR output texture after render");
    }
    // ADR-277, and ADR-251 again at the call site it did not reach. `width`/`height` are the
    // OUTPUT size; `hdrOutput_` is the scene target, which `resize()` sizes to `output *
    // renderScale`. Reading the output's extent out of it returned the top-left corner of a
    // supersampled frame -- the right size, the right format, scene-linear, and the wrong part of
    // the picture, which is ADR-251's sentence about the same mistake in `RenderJob::renderOne`.
    // The caller gets the scene target's own extent and is told nothing it has to correct for: a
    // measurement in normalised coordinates is comparable across render scales as it stands, and
    // one in pixels was already a measurement of the scene target rather than of the output.
    return gpu::readTextureF16(context_, hdrOutput_, hdrOutput_.GetWidth(), hdrOutput_.GetHeight());
}

// ---- ADR-1879: the portal view --------------------------------------------------------------------------------------

Result<void> SceneRenderer::ensurePortalPipeline() {
    if (portalPipeline_) return {};
    auto module = shaders_.load("portal.wgsl");
    if (!module) return std::unexpected(module.error());
    const wgpu::Device& device = context_.device();
    std::array<wgpu::BindGroupLayoutEntry, 3> entries{};
    entries[0].binding = 0;
    entries[0].visibility = wgpu::ShaderStage::Fragment;
    entries[0].texture.sampleType = wgpu::TextureSampleType::Float;
    entries[1].binding = 1;
    entries[1].visibility = wgpu::ShaderStage::Fragment;
    entries[1].sampler.type = wgpu::SamplerBindingType::Filtering;
    entries[2].binding = 2;
    entries[2].visibility = wgpu::ShaderStage::Fragment;
    entries[2].buffer.type = wgpu::BufferBindingType::Uniform;
    entries[2].buffer.minBindingSize = 16;
    wgpu::BindGroupLayoutDescriptor ld{};
    ld.label = "portal-view";
    ld.entryCount = entries.size();
    ld.entries = entries.data();
    portalLayout_ = device.CreateBindGroupLayout(&ld);
    const std::array<wgpu::BindGroupLayout, 2> layouts{frameLayout_, portalLayout_};
    wgpu::PipelineLayoutDescriptor pl{};
    pl.label = "portal-view";
    pl.bindGroupLayoutCount = layouts.size();
    pl.bindGroupLayouts = layouts.data();
    const wgpu::PipelineLayout layout = device.CreatePipelineLayout(&pl);
    const auto formats = sceneTargetFormats(kHdrFormat);
    std::array<wgpu::ColorTargetState, kSceneTargetCount> targets{};
    for (std::uint32_t i = 0; i < kSceneTargetCount; ++i) {
        targets[i] = wgpu::ColorTargetState{};
        targets[i].format = formats[i];
        // colour, and the emission (cleared: what this world glowed behind the opening must not bloom over the other)
        targets[i].writeMask = (i == 0 || i == 3) ? wgpu::ColorWriteMask::All : wgpu::ColorWriteMask::None;
    }
    wgpu::FragmentState fragment{};
    fragment.module = *module;
    fragment.entryPoint = "fs_portal";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = targets.data();
    wgpu::DepthStencilState depth{};
    depth.format = kDepthFormat;
    depth.depthWriteEnabled = wgpu::OptionalBool::True;
    depth.depthCompare = wgpu::CompareFunction::Less;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "portal-view";
    desc.layout = layout;
    desc.vertex.module = *module;
    desc.vertex.entryPoint = "vs_portal";
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.depthStencil = &depth;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    portalPipeline_ = gpu::createRenderPipeline(device, &desc);
    if (!portalPipeline_) return fail("portal view pipeline could not be created");
    wgpu::BufferDescriptor bd{};
    bd.label = "portal-view-params";
    bd.size = 16;
    bd.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
    portalParams_ = device.CreateBuffer(&bd);
    wgpu::SamplerDescriptor sd{};
    sd.minFilter = wgpu::FilterMode::Linear;
    sd.magFilter = wgpu::FilterMode::Linear;
    sd.addressModeU = wgpu::AddressMode::ClampToEdge;
    sd.addressModeV = wgpu::AddressMode::ClampToEdge;
    portalSampler_ = device.CreateSampler(&sd);
    return {};
}

Result<void> SceneRenderer::encodePortalView(wgpu::CommandEncoder& encoder, const scene::Scene& scene, const FrameTime& time,
                                             std::uint32_t width, std::uint32_t height, const gpu::TargetView* direct) {
    // a scene another renderer of this journey already draws (the root, ADR-1885): draw it there, plain, and read its
    // radiance; no renderer of our own is made for it (a fresh renderer's init in the middle of the owner's frame
    // disturbed the owner's draw)
    SceneRenderer* owner = nullptr;
    if (registry_) {
        if (const auto it = registry_->find(scene.portal.world); it != registry_->end() && it->second != this) owner = it->second;
    }
    // the owner is drawing its own world in this frame already (a view back into the world the camera is still in):
    // the nested view is not drawn, and the portal pass composites nothing
    // (or, for a hand-off, is itself handing the frame on to the world this view looks from: two worlds that both
    // report the camera crossed into the other would otherwise hand the frame back and forth without end. A plain view
    // back into it -- the glimpse through the way home -- is drawn: M3c, the Moon's crater floor showed nothing)
    // ADR-1903: a hand-back to a renderer that is handing off to us (the crossing's own frame, when the world we cross
    // into still thinks the camera is here) draws that world plainly -- its own world, no portals, so nothing can loop
    // -- straight into the frame, instead of nothing (which left this world showing: a one-frame pop)
    if (owner != nullptr && !owner->busy_ && owner->handingOff_ && direct != nullptr) {
        const bool wasPlain = owner->plain_;
        owner->plain_ = true;
        auto r = owner->render(encoder, *scene.portal.world, time, *direct);
        owner->plain_ = wasPlain;
        if (!r) log::warn("portal view: {}", r.error().message);
        return r;
    }
    if (owner != nullptr && owner->busy_) {
        portalSource_ = nullptr;
        return {};
    }
    if (auto r = ensurePortalPipeline(); !r) {
        log::warn("portal view: {}", r.error().message);
        return r;
    }
    if (owner == nullptr) {
        if (!portalRenderer_) {
            portalRenderer_ = std::make_unique<SceneRenderer>(context_, shaders_);
            portalRenderer_->portalDepth_ = portalDepth_ + 1;
            if (auto r = portalRenderer_->init(); !r) {
                log::warn("portal view: {}", r.error().message);
                portalRenderer_.reset();
                return r;
            }
        }
        owner = portalRenderer_.get();
        owner->registry_ = registry_;
        owner->setQualitySettings(qualitySettings_);
        owner->setPassToggles(toggles_);
        owner->setSplitSubmissions(splitSubmissions_); // ADR-3274: a view into another world is as heavy as its own
        owner->slicer_->setTuning(slicer_->baseTuning());
        // one picture across worlds: the destination is finished with this frame's post and temporal settings (the
        // engine sets them on the root scene only), so the crossing does not change the grade
        owner->inheritedPost_ = &postOf(scene);
        owner->inheritedTemporal_ = inheritedTemporal_ != nullptr ? inheritedTemporal_ : &scene.temporal;
    }
    portalSource_ = owner;
    owner->liveWindow_ = liveWindow_;
    owner->historyConvergence_ = historyConvergence_; // ADR-3441
    owner->setWorkContext(workContext_);
    if (direct != nullptr) {
        auto r = owner->render(encoder, *scene.portal.world, time, *direct);
        if (!r) log::warn("portal view: {}", r.error().message);
        slicer_->adoptFailure(*owner->slicer_);
        return r;
    }
    if (!portalTarget_ || portalTarget_.GetWidth() != width || portalTarget_.GetHeight() != height) {
        wgpu::TextureDescriptor td{};
        td.label = "portal-view-target";
        td.size = {width, height, 1};
        td.format = wgpu::TextureFormat::RGBA8Unorm;
        td.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
        portalTarget_ = context_.device().CreateTexture(&td);
    }
    const gpu::TargetView target{.view = portalTarget_.CreateView(),
                                 .format = wgpu::TextureFormat::RGBA8Unorm,
                                 .width = width,
                                 .height = height};
    const bool wasPlain = owner->plain_;
    owner->plain_ = owner != portalRenderer_.get();
    auto r = owner->render(encoder, *scene.portal.world, time, target);
    owner->plain_ = wasPlain;
    if (!r) log::warn("portal view: {}", r.error().message);
    slicer_->adoptFailure(*owner->slicer_); // ADR-3274: the frame is lost whichever world's piece it was
    return r;
}

} // namespace avgen::rendering
