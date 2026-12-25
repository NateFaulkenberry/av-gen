#include "rendering/water_renderer.hpp"
#include "gpu/resource_stats.hpp"
#include "gpu/frame_input_hash.hpp"

#include "core/log.hpp"

#include <cmath>

#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_targets.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <string_view>

namespace avgen::rendering {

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

} // namespace

WaterUniforms waterUniformsFrom(const scene::WaterSettings& s, float flowTime, float fastest,
                                bool linearDepthValid) {
    WaterUniforms u;
    // The last of the four doors NaN walked through (forensics 9.3). Every `std::max` and
    // `std::clamp` below is a comparison, and a NaN loses every comparison it takes part in -- so
    // the floors that look like guards here are not guards at all: `std::max(NaN, 1e-3f)` is NaN.
    // What arrives on the GPU is a surface whose depth falloff, ripple scale or opacity is not a
    // number, and water shades a whole region of the frame, so it is the one surface in the engine
    // where a single bad value can take the picture with it.
    //
    // Refused whole rather than field by field: a water surface with one arbitrary field replaced is
    // a surface nobody authored, and "the water looks wrong" is a harder report to act on than "the
    // water is missing and the log says why".
    const auto finite3 = [](const glm::vec3& v) {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    };
    const float scalars[] = {s.shallow,   s.clarity,    s.foam,      s.glow,       s.sparkle,
                             s.reflection, s.fresnel,   s.specular,  s.roughness,  s.maxOpacity,
                             s.ripple,    s.rippleScale, s.rippleSpeed, s.chop,     s.foamWidth,
                             s.edgeFade,  s.refraction, s.glowScale, s.glowCoverage, s.glowDepth,
                             s.swell,     s.emissiveIntensity, flowTime, fastest, s.cascade,
                             // ADR-916. A NaN shear or cell would take every seam -- and through the
                             // shared sample point, every ripple -- with it.
                             s.tears,     s.tearShear,  s.tearCoverage, s.tearCell, s.tearSpacing,
                             s.tearStretch, s.tearAngle, s.tearDrift,   s.tearWind,
                             // ADR-1286
                             s.ssr, s.ssrDistance, s.ssrSteps, s.ssrGain, s.transmission, s.undulation,
                             s.undulationScale, s.roughnessVariation, s.streak, s.reflectionRays,
                             s.tintPatches, s.tintPatchScale, s.glints,
                             // ADR-1643
                             s.flowStreaks, s.streakDensity, s.streakLength, s.streakLines, s.streakSpeed,
                             s.streakHighlight, s.streakColorScale,
                             // ADR-1650
                             s.skyMirror,
                             // ADR-2021
                             s.ssrBlur, s.ssrEdgeFade,
                             // ADR-3182, ADR-3183
                             s.flow, s.whitewater, s.wakeLength,
                             // ADR-3199
                             s.splash};
    bool ok = finite3(s.shallowColor) && finite3(s.deepColor) && finite3(s.foamColor) &&
              finite3(s.glowColor) && finite3(s.sparkleColor) && finite3(s.reflectionTint) &&
              finite3(s.emissiveColor) && finite3(s.absorption) && finite3(s.reflectionTint2) &&
              finite3(s.streakColor1) && finite3(s.streakColor2) && finite3(s.streakColor3) &&
              finite3(s.ssrTint); // ADR-2021
    for (const float v : scalars) {
        ok = ok && std::isfinite(v);
    }
    if (!ok) {
        log::warn("water: a non-finite surface setting; drawing no water this frame rather than "
                  "shading one nobody authored");
        u.shallowColor = glm::vec4(0.0f);
        u.deepColor = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        u.surface = glm::vec4(0.0f, 0.0f, 1.0f, 0.0f); // maxOpacity 0: the surface contributes nothing
        u.ripples = glm::vec4(0.0f, 1.0f, 0.0f, 0.0f);
        u.life = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
        u.params = glm::vec4(0.0f, 1.0f, linearDepthValid ? 1.0f : 0.0f, 0.0f);
        return u;
    }
    u.shallowColor = glm::vec4(s.shallowColor, std::max(s.shallow, 1e-3f));
    u.deepColor = glm::vec4(s.deepColor, std::max(s.clarity, 1e-3f));
    u.foamColor = glm::vec4(s.foamColor, s.foam);
    u.glowColor = glm::vec4(s.glowColor, s.glow);
    u.sparkleColor = glm::vec4(s.sparkleColor, s.sparkle);
    u.reflectTint = glm::vec4(s.reflectionTint, s.reflection);
    u.emissive = glm::vec4(s.emissiveColor * s.emissiveIntensity, 0.0f);
    // Roughness is floored well above zero: a perfect mirror picks mip 0 of the environment, which
    // on a night sky is the star field reproduced sharply in the river, and reads as a bug.
    u.surface = glm::vec4(s.fresnel, s.specular, std::clamp(s.roughness, 0.02f, 1.0f), s.maxOpacity);
    u.ripples = glm::vec4(s.ripple, std::max(s.rippleScale, 1e-4f), s.rippleSpeed, s.chop);
    // ADR-985: the whitewater on steep water rides the slot the shoreline left free.
    u.shore = glm::vec4(s.foamWidth, s.edgeFade, s.refraction, s.cascade);
    u.life = glm::vec4(std::max(s.glowScale, 1e-4f), s.glowCoverage, s.glowDepth, s.swell);
    u.params = glm::vec4(flowTime, std::max(fastest, 1e-3f), linearDepthValid ? 1.0f : 0.0f, 0.0f);
    // ADR-916. Packed as authored even at `tears` 0: the shader's own gate is what keeps a surface with
    // no tears byte-identical to one without the code, and the identity test holds it to that with
    // every other tear setting off its default. The cell and spacing are floored only against a
    // divide; `validate` has already refused anything smaller.
    u.tears = glm::vec4(s.tears, s.tearShear, s.tearCoverage, std::max(s.tearCell, 1e-3f));
    u.tearShape = glm::vec4(std::max(s.tearSpacing, 1e-3f), std::max(s.tearStretch, 1e-3f), s.tearDrift, s.tearWind);
    u.tearFrame = glm::vec4(std::cos(s.tearAngle), std::sin(s.tearAngle), s.tearFollowsWind ? 1.0f : 0.0f, 0.0f);
    // ADR-1286. Packed as authored; only the cinematic pipeline reads them, and only a cinematic material
    // (`WaterSettings::cinematic`) is drawn by it.
    u.cineA = glm::vec4(s.ssr, s.ssrDistance, s.transmission, s.roughnessVariation);
    u.cineB = glm::vec4(s.undulation, std::max(s.undulationScale, 1e-3f), s.ssrSteps, s.ssrGain);
    u.cineAbsorb = glm::vec4(s.absorption, 0.0f);
    u.cineC = glm::vec4(s.streak, s.reflectionRays, s.tintPatches, s.glints);
    u.cineTint2 = glm::vec4(s.reflectionTint2, std::max(s.tintPatchScale, 1e-3f));
    u.cineD = glm::vec4(s.ssrTint, s.ssrBlur); // ADR-2021
    u.cineE = glm::vec4(std::max(s.ssrEdgeFade, 1e-4f), 0.0f, 0.0f, 0.0f);
    // ADR-1643. Read only by the streaks pipeline, which draws a surface only when `flowStreaks` > 0.
    u.streakA = glm::vec4(s.flowStreaks, std::clamp(s.streakDensity, 0.0f, 1.0f), std::max(s.streakLength, 0.5f),
                          std::clamp(s.streakLines, 4.0f, 2000.0f));
    u.streakB = glm::vec4(s.streakSpeed, s.streakHighlight, std::max(s.streakColorScale, 1e-3f), 0.0f);
    u.streakColor1 = glm::vec4(s.streakColor1, 0.0f);
    u.streakColor2 = glm::vec4(s.streakColor2, 0.0f);
    u.streakColor3 = glm::vec4(s.streakColor3, 0.0f);
    // ADR-1650. Read only by the sky-mirror pipeline, which draws a surface only when `skyMirror` > 0.
    u.mirror = glm::vec4(std::clamp(s.skyMirror, 0.0f, 1.0f), 0.0f, 0.0f, 0.0f);
    // ADR-3183: the whitewater rides the two lanes every variant of the record has free (the emissive's w and the
    // params' w), because a field appended to the record would sit at a different offset in each variant (they strip
    // the blocks before it). Its code runs only above 0, so a surface without it draws the bytes it did.
    u.emissive.w = std::max(s.whitewater, 0.0f);
    u.params.w = std::clamp(s.wakeLength, 0.5f, 20.0f);
    return u;
}

void applyWaterSsrScale(WaterUniforms& u, float scale) {
    if (!(scale < 1.0f)) {
        return;
    }
    if (scale <= 0.0f) {
        u.cineA.x = 0.0f;
        return;
    }
    u.cineB.z = std::max(8.0f, std::round(u.cineB.z * scale));
    u.cineC.y = std::max(1.0f, std::round(u.cineC.y * scale));
}

Result<void> WaterRenderer::init(gpu::Context& context, gpu::ShaderLibrary& shaders,
                                 wgpu::TextureFormat hdrFormat, wgpu::TextureFormat depthFormat,
                                 const wgpu::BindGroupLayout& frameLayout,
                                 const wgpu::BindGroupLayout& objectLayout,
                                 const wgpu::BindGroupLayout& iblLayout) {
    context_ = &context;
    hdrFormat_ = hdrFormat;
    depthFormat_ = depthFormat;
    const wgpu::Device& device = context.device();

    // ADR-3199: the feet of the falls, read by every water pipeline at group 2 binding 3 and by the spray's own group.
    static_assert(scene::kMaxWaterPlunges * 3 == 48, "water.wgsl and water_spray.wgsl declare 48 vec4s");
    wgpu::BindGroupLayoutEntry plungeEntry{};
    plungeEntry.binding = 3;
    plungeEntry.visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
    plungeEntry.buffer.type = wgpu::BufferBindingType::Uniform;
    plungeEntry.buffer.minBindingSize = sizeof(PlungeUniforms);
    {
        wgpu::BufferDescriptor desc{};
        desc.label = "water-plunges";
        desc.size = sizeof(PlungeUniforms);
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        plungeBuffer_ = device.CreateBuffer(&desc);
        wgpu::BindGroupLayoutEntry own = plungeEntry;
        own.binding = 0;
        wgpu::BindGroupLayoutDescriptor layout{};
        layout.label = "water-spray-layout";
        layout.entryCount = 1;
        layout.entries = &own;
        sprayLayout_ = device.CreateBindGroupLayout(&layout);
        const std::array<wgpu::BindGroupLayout, 2> groups = {frameLayout, sprayLayout_};
        wgpu::PipelineLayoutDescriptor pdesc{};
        pdesc.label = "water-spray-pipeline-layout";
        pdesc.bindGroupLayoutCount = groups.size();
        pdesc.bindGroupLayouts = groups.data();
        sprayPipelineLayout_ = device.CreatePipelineLayout(&pdesc);
        wgpu::BindGroupEntry entry{};
        entry.binding = 0;
        entry.buffer = plungeBuffer_;
        entry.size = sizeof(PlungeUniforms);
        wgpu::BindGroupDescriptor bg{};
        bg.label = "water-spray-bind-group";
        bg.layout = sprayLayout_;
        bg.entryCount = 1;
        bg.entries = &entry;
        sprayBindGroup_ = device.CreateBindGroup(&bg);
    }
    {
        std::array<wgpu::BindGroupLayoutEntry, 2> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.hasDynamicOffset = true;
        entries[0].buffer.minBindingSize = sizeof(WaterUniforms);
        entries[1] = plungeEntry;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "water-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        waterLayout_ = device.CreateBindGroupLayout(&desc);
    }
    {
        const std::array<wgpu::BindGroupLayout, 4> layouts = {frameLayout, objectLayout, waterLayout_,
                                                              iblLayout};
        wgpu::PipelineLayoutDescriptor desc{};
        desc.label = "water-pipeline-layout";
        desc.bindGroupLayoutCount = layouts.size();
        desc.bindGroupLayouts = layouts.data();
        pipelineLayout_ = device.CreatePipelineLayout(&desc);
    }
    // ADR-1286: the cinematic layout -- the same uniforms, plus the copy of the lit frame and a sampler.
    {
        std::array<wgpu::BindGroupLayoutEntry, 4> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.hasDynamicOffset = true;
        entries[0].buffer.minBindingSize = sizeof(WaterUniforms);
        entries[1].binding = 1;
        entries[1].visibility = wgpu::ShaderStage::Fragment;
        entries[1].texture.sampleType = wgpu::TextureSampleType::Float;
        entries[1].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[2].binding = 2;
        entries[2].visibility = wgpu::ShaderStage::Fragment;
        entries[2].sampler.type = wgpu::SamplerBindingType::Filtering;
        entries[3] = plungeEntry; // ADR-3199
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "water-cinematic-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        cineLayout_ = device.CreateBindGroupLayout(&desc);
        const std::array<wgpu::BindGroupLayout, 4> layouts = {frameLayout, objectLayout, cineLayout_, iblLayout};
        wgpu::PipelineLayoutDescriptor pdesc{};
        pdesc.label = "water-cinematic-pipeline-layout";
        pdesc.bindGroupLayoutCount = layouts.size();
        pdesc.bindGroupLayouts = layouts.data();
        cinePipelineLayout_ = device.CreatePipelineLayout(&pdesc);
        wgpu::SamplerDescriptor sdesc{};
        sdesc.label = "water-cinematic-sampler";
        sdesc.magFilter = wgpu::FilterMode::Linear;
        sdesc.minFilter = wgpu::FilterMode::Linear;
        sdesc.addressModeU = wgpu::AddressMode::ClampToEdge;
        sdesc.addressModeV = wgpu::AddressMode::ClampToEdge;
        cineSampler_ = device.CreateSampler(&sdesc);
    }
    {
        wgpu::BufferDescriptor desc{};
        desc.label = "water-uniforms";
        desc.size = static_cast<std::uint64_t>(kStride) * kMaxWaterMaterials;
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        uniforms_ = device.CreateBuffer(&desc);
        staging_.assign(static_cast<std::size_t>(desc.size), 0);

        std::array<wgpu::BindGroupEntry, 2> entries{};
        entries[0].binding = 0;
        entries[0].buffer = uniforms_;
        entries[0].size = sizeof(WaterUniforms);
        entries[1].binding = 3; // ADR-3199
        entries[1].buffer = plungeBuffer_;
        entries[1].size = sizeof(PlungeUniforms);
        wgpu::BindGroupDescriptor bg{};
        bg.label = "water-bind-group";
        bg.layout = waterLayout_;
        bg.entryCount = entries.size();
        bg.entries = entries.data();
        bindGroup_ = device.CreateBindGroup(&bg);
    }
    return createPipeline(shaders);
}

Result<void> WaterRenderer::reload(gpu::ShaderLibrary& shaders) {
    if (context_ == nullptr) {
        return {};
    }
    return createPipeline(shaders);
}

Result<std::string> waterSourceWithoutTears(const std::string& source) {
    return waterSourceWithout(source, "tears (ADR-916)");
}

Result<std::string> waterSourceWithout(const std::string& source, std::string_view tag) {
    const std::string kBegin = "---- " + std::string(tag) + " begin ----";
    const std::string kEnd = "---- " + std::string(tag) + " end ----";
    std::string out;
    out.reserve(source.size());
    bool inside = false;
    std::size_t at = 0;
    while (at < source.size()) {
        const std::size_t newline = source.find('\n', at);
        const std::size_t next = newline == std::string::npos ? source.size() : newline + 1;
        const std::string_view line(source.data() + at, next - at);
        if (!inside && line.find(kBegin) != std::string_view::npos) {
            inside = true;
        } else if (inside) {
            if (line.find(kEnd) != std::string_view::npos) {
                inside = false;
            }
        } else {
            out.append(line);
        }
        at = next;
    }
    if (inside) {
        return fail("water.wgsl: a '{}' block is never closed", kBegin);
    }
    return out;
}

Result<void> WaterRenderer::createPipeline(gpu::ShaderLibrary& shaders) {
    // Two pipelines from one file (ADR-916): the tears in, and the tears compiled out. A material
    // whose `tears` is 0 is drawn with the second, so it runs exactly the shader it ran before tears
    // existed and its pixels are the same bytes -- which gating the code inside one shader could not
    // give: with the tear's data flowing through the shared ripple path, the compiler built that path
    // differently and glints moved. The cost is one more compile at start-up.
    auto source = shaders.loadSource("water.wgsl");
    if (!source) {
        return std::unexpected(source.error());
    }
    // ADR-1286: the cinematic block is compiled out of both of the older pipelines, so they are the
    // shaders they were; the full source (tears and cinematic) is the third.
    // ADR-1643: the flow streaks are compiled out of all three of those, so each is the shader it was; the source with
    // tears, cinematic and streaks is the fourth, which draws only a surface with streaks.
    // ADR-1650: the sky mirror is compiled out of all four, so each is the shader it was; the full source is the fifth,
    // which draws only a surface with the mirror (with or without streaks: their code is gated on their amount).
    auto mirrorModule = shaders.compile(*source, "water.wgsl (cinematic, flow streaks, sky mirror)");
    if (!mirrorModule) {
        return std::unexpected(mirrorModule.error());
    }
    auto mirror = buildPipeline(*mirrorModule, "water-cinematic-mirror", cinePipelineLayout_);
    if (!mirror) {
        return std::unexpected(mirror.error());
    }
    mirrorPipeline_ = *mirror;
    modules_[Mirror] = *mirrorModule;
    auto noMirror = waterSourceWithout(*source, "sky mirror (ADR-1650)");
    if (!noMirror) {
        return std::unexpected(noMirror.error());
    }
    auto noStreaks = waterSourceWithout(*noMirror, "flow streaks (ADR-1643)");
    if (!noStreaks) {
        return std::unexpected(noStreaks.error());
    }
    auto streaksModule = shaders.compile(*noMirror, "water.wgsl (cinematic, flow streaks)");
    if (!streaksModule) {
        return std::unexpected(streaksModule.error());
    }
    auto streaks = buildPipeline(*streaksModule, "water-cinematic-streaks", cinePipelineLayout_);
    if (!streaks) {
        return std::unexpected(streaks.error());
    }
    streaksPipeline_ = *streaks;
    modules_[Streaks] = *streaksModule;
    auto tornSource = waterSourceWithout(*noStreaks, "cinematic (ADR-1286)");
    if (!tornSource) {
        return std::unexpected(tornSource.error());
    }
    auto plainSource = waterSourceWithoutTears(*tornSource);
    if (!plainSource) {
        return std::unexpected(plainSource.error());
    }
    auto cineModule = shaders.compile(*noStreaks, "water.wgsl (cinematic)");
    if (!cineModule) {
        return std::unexpected(cineModule.error());
    }
    auto cine = buildPipeline(*cineModule, "water-cinematic", cinePipelineLayout_);
    if (!cine) {
        return std::unexpected(cine.error());
    }
    cinePipeline_ = *cine;
    modules_[Cine] = *cineModule;
    auto module = shaders.compile(*tornSource, "water.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    auto plainModule = shaders.compile(*plainSource, "water.wgsl (tears compiled out)");
    if (!plainModule) {
        return std::unexpected(plainModule.error());
    }
    auto torn = buildPipeline(*module, "water", pipelineLayout_);
    if (!torn) {
        return std::unexpected(torn.error());
    }
    auto plain = buildPipeline(*plainModule, "water-no-tears", pipelineLayout_);
    if (!plain) {
        return std::unexpected(plain.error());
    }
    auto spray = buildSprayPipeline(shaders); // ADR-3199
    if (!spray) {
        return std::unexpected(spray.error());
    }
    sprayPipeline_ = *spray;
    pipeline_ = *torn;
    plainPipeline_ = *plain;
    modules_[Torn] = *module;
    modules_[Plain] = *plainModule;
    // A reload's twins are rebuilt from the new modules the next time a surface asks.
    idPipelines_ = {};
    idPipelinesFailed_ = false;
    return {};
}

void WaterRenderer::ensureIdPipelines() {
    if (idPipelines_[Plain] || idPipelinesFailed_ || context_ == nullptr) {
        return;
    }
    constexpr std::array<const char*, kVariants> kLabels = {"water-ids", "water-no-tears-ids", "water-cinematic-ids",
                                                            "water-cinematic-streaks-ids",
                                                            "water-cinematic-mirror-ids"};
    for (std::size_t v = 0; v < kVariants; ++v) {
        const wgpu::PipelineLayout& layout = v >= Cine ? cinePipelineLayout_ : pipelineLayout_;
        auto built = buildPipeline(modules_[v], kLabels[v], layout, true);
        if (!built) {
            log::warn("water: {}; the surface keeps the opaque geometry's identifier", built.error().message);
            idPipelines_ = {};
            idPipelinesFailed_ = true;
            return;
        }
        idPipelines_[v] = *built;
    }
}

Result<wgpu::RenderPipeline> WaterRenderer::buildPipeline(const wgpu::ShaderModule& module, const char* label,
                                                         const wgpu::PipelineLayout& layout, bool writesIds) {
    VertexLayoutStorage vertex;

    wgpu::BlendState blend{};
    blend.color.operation = wgpu::BlendOperation::Add;
    blend.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
    blend.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    blend.alpha.operation = wgpu::BlendOperation::Add;
    blend.alpha.srcFactor = wgpu::BlendFactor::One;
    blend.alpha.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    // The emission target takes the water's glint and sparkle *additively* rather than replacing
    // what is behind it, which is the only way a transparent surface can contribute to the bloom
    // mask without erasing the bloom of the glowing things it is drawn over.
    wgpu::BlendState additive{};
    additive.color.operation = wgpu::BlendOperation::Add;
    additive.color.srcFactor = wgpu::BlendFactor::One;
    additive.color.dstFactor = wgpu::BlendFactor::One;
    additive.alpha.operation = wgpu::BlendOperation::Add;
    additive.alpha.srcFactor = wgpu::BlendFactor::One;
    additive.alpha.dstFactor = wgpu::BlendFactor::One;

    const auto formats = sceneTargetFormats(hdrFormat_);
    std::array<wgpu::ColorTargetState, kSceneTargetCount> targets{};
    for (std::uint32_t i = 0; i < kSceneTargetCount; ++i) {
        targets[i] = wgpu::ColorTargetState{};
        targets[i].format = formats[i];
        // Normals, velocity and identifiers stay the opaque geometry's (ADR-035): one of those
        // averaged over a transparency is worse than none. Emission is the exception, above.
        targets[i].writeMask = (i == 0 || i == 3) ? wgpu::ColorWriteMask::All : wgpu::ColorWriteMask::None;
    }
    // ADR-2021: a surface that is an object in its own right (an imported lake) claims its pixels in the ids target,
    // so an id AOV shows the water rather than the bed under it. Integer target: written, never blended.
    if (writesIds) {
        targets[kSceneTargetCount - 1].writeMask = wgpu::ColorWriteMask::All;
    }
    targets[0].blend = &blend;
    targets[3].blend = &additive;

    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = "fs_water";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = targets.data();

    wgpu::DepthStencilState depth{};
    depth.format = depthFormat_;
    depth.depthWriteEnabled = wgpu::OptionalBool::False;
    depth.depthCompare = wgpu::CompareFunction::Less;

    wgpu::RenderPipelineDescriptor desc{};
    desc.label = label;
    desc.layout = layout;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_water";
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex.layout;
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.frontFace = wgpu::FrontFace::CCW;
    // Never culled: a surface seen from under it is still a surface, and a camera that dips below
    // the waterline is a shot somebody will take.
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = 1; // Apple TBDR: every pipeline in this engine is single-sampled
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;

    const wgpu::Device& device = context_->device();
    device.PushErrorScope(wgpu::ErrorFilter::Validation);
    wgpu::RenderPipeline pipeline = gpu::createRenderPipeline(device, &desc);
    std::string error;
    auto future = device.PopErrorScope(
        wgpu::CallbackMode::WaitAnyOnly,
        [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
            if (type != wgpu::ErrorType::NoError) {
                error = std::string(msg.data, msg.length);
            }
        });
    context_->instance().WaitAny(future, UINT64_MAX);
    if (!error.empty()) {
        return fail("{} pipeline: {}", label, error);
    }
    return pipeline;
}

void WaterRenderer::upload(const wgpu::Queue& queue, const std::vector<WaterUniforms>& materials,
                           std::span<const bool> writesIds) {
    uploaded_ = static_cast<std::uint32_t>(std::min<std::size_t>(materials.size(), kMaxWaterMaterials));
    if (uploaded_ == 0) {
        return;
    }
    bool anyIds = false;
    for (std::uint32_t i = 0; i < uploaded_; ++i) {
        ids_[i] = i < writesIds.size() && writesIds[i]; // ADR-2021
        anyIds = anyIds || ids_[i];
    }
    if (anyIds) {
        ensureIdPipelines();
    }
    for (std::uint32_t i = 0; i < uploaded_; ++i) {
        std::memcpy(staging_.data() + static_cast<std::size_t>(i) * kStride, &materials[i],
                    sizeof(WaterUniforms));
        torn_[i] = materials[i].tears.x > 0.0f; // ADR-916: which pipeline draws this slot
        // ADR-1286: the same test as WaterSettings::cinematic, on the packed record
        cine_[i] = materials[i].cineA.x > 0.0f || materials[i].cineA.z > 0.0f || materials[i].cineA.w > 0.0f ||
                   materials[i].cineB.x > 0.0f || materials[i].cineC.z > 0.0f || materials[i].streakA.x > 0.0f ||
                   materials[i].mirror.x > 0.0f;
        streaks_[i] = materials[i].streakA.x > 0.0f; // ADR-1643
        mirror_[i] = materials[i].mirror.x > 0.0f;   // ADR-1650
    }
    gpu::writeBuffer(queue, uniforms_, 0, staging_.data(), static_cast<std::size_t>(uploaded_) * kStride);
}

Result<wgpu::RenderPipeline> WaterRenderer::buildSprayPipeline(gpu::ShaderLibrary& shaders) {
    auto module = shaders.load("water_spray.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    wgpu::BlendState over{};
    over.color.operation = wgpu::BlendOperation::Add;
    over.color.srcFactor = wgpu::BlendFactor::SrcAlpha;
    over.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    over.alpha.operation = wgpu::BlendOperation::Add;
    over.alpha.srcFactor = wgpu::BlendFactor::One;
    over.alpha.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    const auto formats = sceneTargetFormats(hdrFormat_);
    std::array<wgpu::ColorTargetState, kSceneTargetCount> targets{};
    for (std::uint32_t i = 0; i < kSceneTargetCount; ++i) {
        targets[i].format = formats[i];
        targets[i].writeMask = i == 0 ? wgpu::ColorWriteMask::All : wgpu::ColorWriteMask::None;
    }
    targets[0].blend = &over;
    wgpu::FragmentState fragment{};
    fragment.module = *module;
    fragment.entryPoint = "fs_spray";
    fragment.targetCount = kSceneTargetCount;
    fragment.targets = targets.data();
    wgpu::DepthStencilState depth{};
    depth.format = depthFormat_;
    depth.depthWriteEnabled = wgpu::OptionalBool::False;
    depth.depthCompare = wgpu::CompareFunction::Less;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "water-spray";
    desc.layout = sprayPipelineLayout_;
    desc.vertex.module = *module;
    desc.vertex.entryPoint = "vs_spray";
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleStrip;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.depthStencil = &depth;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
    const wgpu::Device& device = context_->device();
    device.PushErrorScope(wgpu::ErrorFilter::Validation);
    wgpu::RenderPipeline pipeline = gpu::createRenderPipeline(device, &desc);
    std::string error;
    auto future = device.PopErrorScope(wgpu::CallbackMode::WaitAnyOnly,
                                       [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
                                           if (type != wgpu::ErrorType::NoError) {
                                               error = std::string(msg.data, msg.length);
                                           }
                                       });
    context_->instance().WaitAny(future, UINT64_MAX);
    if (!error.empty()) {
        return fail("water-spray pipeline: {}", error);
    }
    return pipeline;
}

void WaterRenderer::uploadPlunges(const wgpu::Queue& queue, std::span<const scene::WaterPlunge> plunges, float seconds,
                                  bool linearDepthValid) {
    plunges_ = static_cast<std::uint32_t>(std::min(plunges.size(), scene::kMaxWaterPlunges));
    PlungeUniforms u;
    u.head = glm::vec4(static_cast<float>(plunges_), seconds, linearDepthValid ? 1.0f : 0.0f, 0.0f);
    for (std::uint32_t i = 0; i < plunges_; ++i) {
        const scene::WaterPlunge& p = plunges[i];
        u.feet[i * 3] = glm::vec4(p.center, p.halfWidth);
        u.feet[i * 3 + 1] = glm::vec4(p.outward, p.drop, p.amount);
        u.feet[i * 3 + 2] = glm::vec4(p.color, p.run);
    }
    gpu::writeBuffer(queue, plungeBuffer_, 0, &u, sizeof(u));
}

std::uint32_t WaterRenderer::drawSpray(const wgpu::RenderPassEncoder& pass) const {
    if (plunges_ == 0 || !sprayPipeline_) {
        return 0;
    }
    constexpr std::uint32_t kPerFoot = 640; // water_spray.wgsl: kDrops + kMist
    pass.SetPipeline(sprayPipeline_);
    pass.SetBindGroup(1, sprayBindGroup_);
    pass.Draw(4, plunges_ * kPerFoot);
    return plunges_ * kPerFoot;
}

void WaterRenderer::setSceneColor(const wgpu::TextureView& view) {
    if (context_ == nullptr || !view) {
        cineBindGroup_ = nullptr;
        return;
    }
    std::array<wgpu::BindGroupEntry, 4> entries{};
    entries[0].binding = 0;
    entries[0].buffer = uniforms_;
    entries[0].size = sizeof(WaterUniforms);
    entries[1].binding = 1;
    entries[1].textureView = view;
    entries[2].binding = 2;
    entries[2].sampler = cineSampler_;
    entries[3].binding = 3; // ADR-3199
    entries[3].buffer = plungeBuffer_;
    entries[3].size = sizeof(PlungeUniforms);
    wgpu::BindGroupDescriptor bg{};
    bg.label = "water-cinematic-bind-group";
    bg.layout = cineLayout_;
    bg.entryCount = entries.size();
    bg.entries = entries.data();
    cineBindGroup_ = context_->device().CreateBindGroup(&bg);
}

} // namespace avgen::rendering
