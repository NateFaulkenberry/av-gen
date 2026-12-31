#include "rendering/post_processor.hpp"
#include "gpu/resource_stats.hpp"
#include "gpu/frame_input_hash.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/work_slicer.hpp"
#include "gpu/shader_library.hpp"
#include "scene/lens_projection.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string_view>
#include <utility>

namespace avgen::rendering {

namespace {

// IEEE 754 binary16 -> float. The metering result is one RGBA16F texel, so a tiny decoder beats
// pulling in a whole readback path.
float halfToFloat(std::uint16_t h) {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
    std::uint32_t exponent = (h >> 10) & 0x1Fu;
    std::uint32_t mantissa = h & 0x3FFu;
    std::uint32_t bits = 0;
    if (exponent == 0) {
        if (mantissa != 0) { // subnormal: normalise it
            exponent = 127 - 15 + 1;
            while ((mantissa & 0x400u) == 0) {
                mantissa <<= 1;
                --exponent;
            }
            mantissa &= 0x3FFu;
            bits = sign | (exponent << 23) | (mantissa << 13);
        } else {
            bits = sign;
        }
    } else if (exponent == 31) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 127 - 15) << 23) | (mantissa << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

constexpr std::uint32_t kMeterFirstDivisor = 4;  // the prefilter drops straight to quarter size
constexpr std::uint32_t kMeterReduceFactor = 4;  // then quarters again per pass
// The most taps a side the anamorphic streak will spend. Beyond this the pass stops sampling more
// finely and reaches for a coarser pyramid level instead, so a long streak costs samples linearly
// rather than without bound. Forty-eight is the smallest budget measured to leave no comb at
// Glowmere's authored stretch (docs/post-artifact-forensics.md); the sweep is in
// tests/rendering/test_post_artifact_forensics_gpu.cpp.
constexpr std::uint32_t kAnamorphicTapBudget = 48;
// Image/Look §68.3: the separable low-pass the late look stage is built on. 32 taps a side at
// quarter resolution covers a full-resolution radius of about 128 px, which is the parameter's own
// hard maximum -- at the reference height. ADR-917 scales the radius with the frame, so at 4320
// lines the budget CAN be reached; the stage then takes the low-pass down an octave instead of
// truncating the gaussian, which is what it silently did before (a 3-sigma kernel cut at 0.9 sigma).
constexpr std::uint32_t kLookBlurTapBudget = 32;
// ADR-917: the largest velocity tile the scaled tile size may reach. 20 px at the reference is 80
// at four times the height and 160 at eight, and no deliverable this engine renders is further from
// the height it was tuned at; the cap only keeps a nonsense reference from dilating every smear
// across the frame.
constexpr std::uint32_t kMaxMotionBlurTile = 160;
// ADR-917: the largest tile the single-pass tile maximum takes -- the parameter's own hard maximum
// before tiles scaled, so every chain at or below twice its reference is the pass it always was.
// Larger tiles are taken separably (rows, then columns).
constexpr std::uint32_t kSinglePassMotionBlurTile = 40;

// ADR-917: the finest pyramid level that carries weight. Level 0 whenever the plan's octaves are
// below one (it keeps 1 - blend >= 0.05), which the box before the pyramids makes every case but a
// frame too small to box.
std::uint32_t firstWeightedLevel(const scene::PyramidPlan& plan) {
    std::uint32_t first = 0;
    while (first + 1 < plan.levels && plan.weight[first] <= 0.0f) {
        ++first;
    }
    return first;
}

} // namespace

PostProcessor::PostProcessor(gpu::Context& context, gpu::ShaderLibrary& shaders) : context_(context), shaders_(shaders) {}

void PostProcessor::resetExposure() {
    exposureState_.reset();
    haveMeasurement_ = false;
    measuredLuminance_ = 0.0f;
    // ADR-277. Copies of an earlier frame's metered luminance may still be in flight, and
    // `takeMeasurement` maps whatever is pending at the top of the next run(). Leaving the flags
    // set makes the first frame after a scene swap or a seek adopt a measurement the reset exists
    // to discard -- the reading is the old scene's, and this call is documented as the one that
    // makes an offline render reproduce a live one exactly. Dropping the flags drops the copies:
    // a buffer is written again before it is ever read, and an unmapped buffer with a completed
    // copy in it is not a hazard.
    //
    // ADR-385: EVERY slot, and the write cursor too. Clearing one of two would leave the ring
    // holding a stale reading that surfaces two frames later -- which is precisely the bug this
    // reset exists to prevent, arriving one frame further away from its cause.
    meterPending_.fill(false);
    meterSlot_ = 0;
}

Result<void> PostProcessor::init() {
    const auto& device = context_.device();
    {
        std::array<wgpu::BindGroupLayoutEntry, 8> entries{};
        entries[0].binding = 0;
        entries[0].visibility = wgpu::ShaderStage::Fragment;
        entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
        entries[0].buffer.hasDynamicOffset = true;
        entries[0].buffer.minBindingSize = sizeof(Uniforms);
        entries[1].binding = 1;
        entries[1].visibility = wgpu::ShaderStage::Fragment;
        entries[1].sampler.type = wgpu::SamplerBindingType::Filtering;
        entries[2].binding = 2;
        entries[2].visibility = wgpu::ShaderStage::Fragment;
        entries[2].texture.sampleType = wgpu::TextureSampleType::Float;
        entries[2].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[3] = entries[2];
        entries[3].binding = 3;
        entries[4].binding = 4;
        entries[4].visibility = wgpu::ShaderStage::Fragment;
        entries[4].texture.sampleType = wgpu::TextureSampleType::Depth;
        entries[4].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[5] = entries[2];
        entries[5].binding = 5;
        entries[6] = entries[2];
        entries[6].binding = 6;
        entries[7].binding = 7;
        entries[7].visibility = wgpu::ShaderStage::Fragment;
        entries[7].texture.sampleType = wgpu::TextureSampleType::Uint;
        entries[7].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label = "post-layout";
        desc.entryCount = entries.size();
        desc.entries = entries.data();
        layout_ = device.CreateBindGroupLayout(&desc);
        wgpu::PipelineLayoutDescriptor pl{};
        pl.bindGroupLayoutCount = 1;
        pl.bindGroupLayouts = &layout_;
        pipelineLayout_ = device.CreatePipelineLayout(&pl);
    }
    {
        wgpu::SamplerDescriptor desc{};
        desc.label = "post-sampler";
        desc.addressModeU = wgpu::AddressMode::ClampToEdge;
        desc.addressModeV = wgpu::AddressMode::ClampToEdge;
        desc.magFilter = wgpu::FilterMode::Linear;
        desc.minFilter = wgpu::FilterMode::Linear;
        sampler_ = device.CreateSampler(&desc);
    }
    {
        wgpu::BufferDescriptor desc{};
        desc.label = "post-uniforms";
        desc.size = static_cast<std::uint64_t>(kMaxSlots) * kSlotStride;
        desc.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
        uniforms_ = device.CreateBuffer(&desc);
        wgpu::BufferDescriptor mdesc{};
        mdesc.label = "post-meter-readback";
        mdesc.size = kMeterReadbackBytes;
        mdesc.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst;
        for (std::uint32_t i = 0; i < kMeterSlots; ++i) {
            meterReadback_[i] = device.CreateBuffer(&mdesc);
        }
    }
    {
        wgpu::TextureDescriptor desc{};
        desc.label = "post-black";
        desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {1, 1, 1};
        desc.format = kHdrFormat;
        black_ = device.CreateTexture(&desc);
        blackView_ = black_.CreateView();
        wgpu::TextureDescriptor ddesc{};
        ddesc.label = "post-depth-placeholder";
        ddesc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::RenderAttachment;
        ddesc.dimension = wgpu::TextureDimension::e2D;
        ddesc.size = {1, 1, 1};
        ddesc.format = wgpu::TextureFormat::Depth24Plus;
        depthPlaceholder_ = device.CreateTexture(&ddesc);
        depthPlaceholderView_ = depthPlaceholder_.CreateView();
        // Identifier placeholder: one zero texel, so an unmasked chain reads "no object here".
        wgpu::TextureDescriptor idesc{};
        idesc.label = "post-id-placeholder";
        idesc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        idesc.dimension = wgpu::TextureDimension::e2D;
        idesc.size = {1, 1, 1};
        idesc.format = wgpu::TextureFormat::R32Uint;
        idPlaceholder_ = device.CreateTexture(&idesc);
        idPlaceholderView_ = idPlaceholder_.CreateView();
    }
    auto module = shaders_.load("post.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    if (auto r = createPipelines(*module); !r) {
        return r;
    }
    initialised_ = true;
    return {};
}

Result<void> PostProcessor::reload() {
    auto module = shaders_.load("post.wgsl");
    if (!module) {
        return std::unexpected(module.error());
    }
    return createPipelines(*module);
}

Result<wgpu::RenderPipeline> PostProcessor::makePipeline(const wgpu::ShaderModule& module, const char* entry,
                                                        wgpu::TextureFormat format) {
    wgpu::ColorTargetState colorTarget{};
    colorTarget.format = format;
    colorTarget.writeMask = wgpu::ColorWriteMask::All;
    wgpu::FragmentState fragment{};
    fragment.module = module;
    fragment.entryPoint = entry;
    fragment.targetCount = 1;
    fragment.targets = &colorTarget;
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = entry;
    desc.layout = pipelineLayout_;
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs_fullscreen";
    desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    desc.primitive.cullMode = wgpu::CullMode::None;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &fragment;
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
        return fail("post pipeline '{}' failed: {}", entry, error);
    }
    return pipeline;
}

Result<void> PostProcessor::createPipelines(const wgpu::ShaderModule& module) {
    const std::array<std::pair<const char*, wgpu::RenderPipeline*>, 21> slots{{
        {"fs_exposure", &exposure_},
        {"fs_meter_prefilter", &meterPrefilter_},
        {"fs_meter_reduce", &meterReduce_},
        {"fs_prefilter", &prefilter_},
        {"fs_halation_prefilter", &halationPrefilter_},
        {"fs_downsample", &downsample_},
        {"fs_upsample", &upsample_},
        {"fs_wide", &wide_},
        {"fs_lens", &lens_},
        {"fs_composite", &composite_},
        {"fs_fxaa", &fxaa_},
        {"fs_sharpen", &sharpen_},
        {"fs_dof", &dof_},
        {"fs_motion_blur", &motionBlur_},
        // Cinematic integration (Image/Look §68). Appended, never inserted -- the ADR-345
        // precedent. These three pipelines are *built* unconditionally, because building them is
        // what proves the shader compiles; they are only *encoded* when an amount is non-zero,
        // which is where §60's guarantee lives.
        {"fs_look_atmos", &lookAtmos_},
        {"fs_look_blur", &lookBlur_},
        {"fs_look", &look_},
        {"fs_box_down", &boxDown_}, // ADR-917, appended
        {"fs_glitch", &glitch_},    // ADR-1065, appended
        {"fs_display", &display_},  // ADR-1065, appended
        {"fs_outline", &outline_},  // ADR-1072, appended
    }};
    // The velocity-tile passes write RG16F, not the HDR format (ADR-040). ADR-917 appends the two
    // halves of the tile maximum it takes separably past 40 px.
    const std::array<std::pair<const char*, wgpu::RenderPipeline*>, 4> tileSlots{{
        {"fs_velocity_tile_max", &velocityTileMax_},
        {"fs_velocity_neighbour_max", &velocityNeighbourMax_},
        {"fs_velocity_tile_max_rows", &velocityTileMaxRows_},
        {"fs_velocity_tile_max_columns", &velocityTileMaxColumns_},
    }};
    // Build every pipeline first, so a shader that fails to compile leaves the previous set intact.
    std::array<wgpu::RenderPipeline, slots.size()> built{};
    for (std::size_t i = 0; i < slots.size(); ++i) {
        auto pipeline = makePipeline(module, slots[i].first);
        if (!pipeline) {
            return std::unexpected(pipeline.error());
        }
        built[i] = *pipeline;
    }
    std::array<wgpu::RenderPipeline, tileSlots.size()> builtTiles{};
    for (std::size_t i = 0; i < tileSlots.size(); ++i) {
        auto pipeline = makePipeline(module, tileSlots[i].first, kVelocityFormat);
        if (!pipeline) {
            return std::unexpected(pipeline.error());
        }
        builtTiles[i] = *pipeline;
    }
    for (std::size_t i = 0; i < slots.size(); ++i) {
        *slots[i].second = built[i];
    }
    for (std::size_t i = 0; i < tileSlots.size(); ++i) {
        *tileSlots[i].second = builtTiles[i];
    }
    return {};
}

void PostProcessor::runPass(wgpu::CommandEncoder& encoder, const wgpu::RenderPipeline& pipeline,
                            const gpu::TransientTexture& target, const PassTextures& textures, const Uniforms& uniforms) {
    const std::uint32_t offset = (slot_ % kMaxSlots) * kSlotStride;
    ++slot_;
    gpu::writeBuffer(context_.queue(), uniforms_, offset, &uniforms, sizeof(uniforms));
    std::array<wgpu::BindGroupEntry, 8> entries{};
    entries[0].binding = 0;
    entries[0].buffer = uniforms_;
    entries[0].size = sizeof(Uniforms);
    entries[1].binding = 1;
    entries[1].sampler = sampler_;
    entries[2].binding = 2;
    entries[2].textureView = textures.source ? textures.source : blackView_;
    entries[3].binding = 3;
    entries[3].textureView = textures.second ? textures.second : blackView_;
    entries[4].binding = 4;
    entries[4].textureView = textures.depth ? textures.depth : depthPlaceholderView_;
    entries[5].binding = 5;
    entries[5].textureView = textures.third ? textures.third : blackView_;
    entries[6].binding = 6;
    entries[6].textureView = textures.emission ? textures.emission : blackView_;
    entries[7].binding = 7;
    entries[7].textureView = textures.identifier ? textures.identifier : idPlaceholderView_;
    wgpu::BindGroupDescriptor bdesc{};
    bdesc.label = "post-bind-group";
    bdesc.layout = layout_;
    bdesc.entryCount = entries.size();
    bdesc.entries = entries.data();
    wgpu::BindGroup group = context_.device().CreateBindGroup(&bdesc);

    wgpu::RenderPassColorAttachment color{};
    color.view = target.view;
    color.loadOp = wgpu::LoadOp::Clear;
    color.storeOp = wgpu::StoreOp::Store;
    wgpu::RenderPassDescriptor pass{};
    pass.colorAttachmentCount = 1;
    pass.colorAttachments = &color;
    // Every post pass marks the timeline under the stage that set `stage_`, so "post/bloom" and
    // "post/motionblur" are separable and the chain's total is the sum of the "post/" prefix.
    pass.timestampWrites = timeline_ != nullptr ? timeline_->mark(stage_) : nullptr;
    pass.label = stage_; // ADR-3274: a cost of its own per stage
    // ADR-3367: these two take their taps where something is out of focus or moves, and few elsewhere.
    const std::string_view stage = stage_;
    const gpu::RowCost cost = stage == "post/dof" || stage == "post/motionblur" ? gpu::RowCost::Uneven : gpu::RowCost::Even;
    gpu::encodePass(timeline_, encoder, pass, target.width, target.height, [&](wgpu::RenderPassEncoder& rp, bool) {
        rp.SetPipeline(pipeline);
        rp.SetBindGroup(0, group, 1, &offset);
        rp.Draw(3);
    }, cost);
    ++stats_.passes;
}

void PostProcessor::runPass(wgpu::CommandEncoder& encoder, const wgpu::RenderPipeline& pipeline,
                            const gpu::TransientTexture& target, const wgpu::TextureView& source,
                            const wgpu::TextureView& second, const wgpu::TextureView& depth, const Uniforms& uniforms) {
    PassTextures textures;
    textures.source = source;
    textures.second = second;
    textures.depth = depth;
    runPass(encoder, pipeline, target, textures, uniforms);
}

bool PostProcessor::takeMeasurement(float& luminance) {
    // ADR-385: read the slot `encodeMetering` is about to overwrite. With two slots that is the one
    // written TWO frames ago, so the copy has long since executed and this map does not drain the
    // pipeline. The map is still blocking and still ordered, so the loop stays a pure function of
    // the frames that came before it -- the determinism ADR-037 asserts is a property of *which*
    // frame's measurement is used, not of how long the CPU waited for it.
    wgpu::Buffer& slot = meterReadback_[meterSlot_];
    if (meterPending_[meterSlot_]) {
        bool ok = false;
        auto future = slot.MapAsync(wgpu::MapMode::Read, 0, kMeterReadbackBytes,
                                    wgpu::CallbackMode::WaitAnyOnly,
                                    [&](wgpu::MapAsyncStatus status, wgpu::StringView) {
                                        ok = status == wgpu::MapAsyncStatus::Success;
                                    });
        context_.waitFor(future);
        if (ok) {
            const auto* raw = static_cast<const std::uint16_t*>(slot.GetConstMappedRange(0, kMeterReadbackBytes));
            if (raw != nullptr) {
                const float weighted = halfToFloat(raw[0]);
                const float weight = halfToFloat(raw[1]);
                if (weight > 1e-6f && std::isfinite(weighted)) {
                    measuredLuminance_ = std::max(weighted / weight, 0.0f);
                    haveMeasurement_ = true;
                }
            }
            slot.Unmap();
        }
        meterPending_[meterSlot_] = false;
    }
    luminance = measuredLuminance_;
    return haveMeasurement_;
}

void PostProcessor::encodeMetering(wgpu::CommandEncoder& encoder, const PostFrameInputs& in, gpu::TransientPool& pool,
                                   const Uniforms& base) {
    const auto usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding |
                       wgpu::TextureUsage::CopySrc;
    std::uint32_t w = std::max(1u, in.width / kMeterFirstDivisor);
    std::uint32_t h = std::max(1u, in.height / kMeterFirstDivisor);
    auto current = pool.acquire(w, h, kHdrFormat, usage, "meter");
    {
        Uniforms u = base;
        u.texelSize = 1.0f / base.outputSize;
        u.params0 = glm::vec4(std::clamp(in.settings->exposure.meterCenterWeight, 0.0f, 1.0f),
                              base.outputSize.x / std::max(base.outputSize.y, 1.0f), 0.0f, 0.0f);
        stage_ = "post/meter";
        runPass(encoder, meterPrefilter_, current, in.sceneHdr, nullptr, nullptr, u);
    }
    while (w > 1 || h > 1) {
        const std::uint32_t nw = std::max(1u, (w + kMeterReduceFactor - 1) / kMeterReduceFactor);
        const std::uint32_t nh = std::max(1u, (h + kMeterReduceFactor - 1) / kMeterReduceFactor);
        auto next = pool.acquire(nw, nh, kHdrFormat, usage, "meter");
        Uniforms u = base;
        u.texelSize = 1.0f / glm::vec2(static_cast<float>(w), static_cast<float>(h));
        runPass(encoder, meterReduce_, next, current.view, nullptr, nullptr, u);
        current = next;
        w = nw;
        h = nh;
    }
    wgpu::TexelCopyTextureInfo src{};
    src.texture = current.texture;
    wgpu::TexelCopyBufferInfo dst{};
    dst.buffer = meterReadback_[meterSlot_];
    dst.layout.bytesPerRow = static_cast<std::uint32_t>(kMeterReadbackBytes);
    dst.layout.rowsPerImage = 1;
    const wgpu::Extent3D extent{1, 1, 1};
    encoder.CopyTextureToBuffer(&src, &dst, &extent);
    meterPending_[meterSlot_] = true;
    // Advance AFTER writing, so next frame reads the other slot and the frame after that comes
    // back to this one. Deterministic, and -- measured, not assumed -- it costs NO adaptation
    // latency on the synchronised path: the EV curve through a ten-fold step is byte-identical at
    // one slot and at two, because the loop already had a two-frame floor that a two-slot ring
    // fits inside. A four-slot control lags by exactly two frames and 0.100 EV, which is what
    // proves the mechanism is live rather than the comparison vacuous. See ADR-385.
    meterSlot_ = (meterSlot_ + 1) % kMeterSlots;
}

const gpu::TransientTexture* PostCapture::find(std::string_view name) const {
    for (const PostCaptureStage& stage : stages) {
        if (stage.name == name) {
            return &stage.texture;
        }
    }
    return nullptr;
}

void PostProcessor::armCapture() {
    capturing_ = true;
    capture_ = PostCapture{};
}

PostCapture PostProcessor::takeCapture() {
    capturing_ = false;
    return std::move(capture_);
}

void PostProcessor::captureStage(std::string name, const gpu::TransientTexture& texture) {
    if (!capturing_ || !texture.valid()) {
        return;
    }
    capture_.stages.push_back(PostCaptureStage{std::move(name), texture});
}

// The pyramid and the wide tier are the only targets the chain allocates without CopySrc -- the
// default the pool hands everything else already has it. Widening them only while a capture is
// armed keeps the production allocation exactly as it was.
wgpu::TextureUsage PostProcessor::pyramidUsage() const {
    const auto base = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
    return capturing_ ? (base | wgpu::TextureUsage::CopySrc) : base;
}

PostProcessor::PyramidResult PostProcessor::buildPyramid(wgpu::CommandEncoder& encoder, gpu::TransientPool& pool,
                                                         const Uniforms& base, std::vector<gpu::TransientTexture>& down,
                                                         float spread, const scene::PyramidPlan& plan,
                                                         const char* tier) {
    if (down.empty()) {
        return {};
    }
    // ADR-917: the finest level with any weight. The chain boxes whole octaves away before the
    // pyramid (run() above), so this is level 0 unless a frame was too small to box; a level finer
    // than it would be weightless, and an upsample step through it a tent of the result below with
    // nothing of its own added -- blur, and nothing else. So the chain stops there and the
    // consumers magnify that level bilinearly, as they magnify level 0.
    const std::size_t first = std::min<std::size_t>(firstWeightedLevel(plan), down.size() - 1);
    PyramidResult acc{.view = down.back().view, .width = down.back().width};
    for (int level = static_cast<int>(down.size()) - 2; level >= static_cast<int>(first); --level) {
        const auto& fine = down[static_cast<std::size_t>(level)];
        const auto& coarse = down[static_cast<std::size_t>(level) + 1];
        auto target = pool.acquire(fine.width, fine.height, kHdrFormat, pyramidUsage(), "bloom-up");
        Uniforms u = base;
        u.texelSize = 1.0f / glm::vec2(static_cast<float>(coarse.width), static_cast<float>(coarse.height));
        // ADR-917: each step's own blend. At the reference height every step carries the authored
        // one exactly.
        u.params0 = glm::vec4(spread, plan.blend[static_cast<std::size_t>(level)], 0.0f, 0.0f);
        // No stage of its own: the pyramid is shared by bloom and halation, and the caller has
        // already said which one this is.
        runPass(encoder, upsample_, target, acc.view, fine.view, nullptr, u);
        captureStage(std::string(tier) + "/up" + std::to_string(level), target);
        acc = {.view = target.view, .width = target.width};
    }
    return acc;
}

wgpu::TextureView PostProcessor::run(wgpu::CommandEncoder& encoder, const PostFrameInputs& in, gpu::TransientPool& pool) {
    stats_ = PostStats{};
    stats_.width = in.width; // ADR-1091
    stats_.height = in.height;
    stage_ = "post"; // each stage names itself below; nothing inherits the previous frame's label
    slot_ = 0;
    output_ = nullptr;
    if (!initialised_ || in.settings == nullptr || in.width == 0 || in.height == 0) {
        return in.sceneHdr;
    }
    const auto& s = *in.settings;
    if (s.exposureReset) {
        resetExposure();
    }
    Uniforms base{};
    base.outputSize = glm::vec2(static_cast<float>(in.width), static_cast<float>(in.height));
    base.texelSize = 1.0f / base.outputSize;
    base.cameraPos = glm::vec4(in.cameraPos, 1.0f);
    base.prevViewProj = in.prevViewProj;
    base.invViewProj = in.invViewProj;
    base.lift = glm::vec4(s.lift, 0.0f);
    base.gamma = glm::vec4(s.gamma, 1.0f);
    base.gain = glm::vec4(s.gain, 1.0f);

    wgpu::TextureView current = in.sceneHdr;
    // ADR-917: every pixel-sized value in the settings is a size at `referenceHeight`, and this is
    // how far this frame is from it. The defocus radii, the motion-blur radius and the local
    // contrast radius always scaled (by height / 720, the default reference); the two pyramids, the
    // streak and the motion-blur tiles did not, which is what made a final look unlike its preview.
    const float pixelScale = scene::postPixelScale(s, in.height);
    const float octaves = std::log2(pixelScale);
    stats_.pixelScale = pixelScale;
    if (in.height != loggedScaleHeight_ || s.referenceHeight != loggedScaleReference_) {
        loggedScaleHeight_ = in.height;
        loggedScaleReference_ = s.referenceHeight;
        // Debug, not info: the editor's canvas changes height on every splitter drag. A render says
        // it once at info from the job, where the number is a property of the deliverable.
        log::debug("{}", scene::describePostScale(s, in.height));
    }
    const bool autoExposure = s.exposure.mode == scene::ExposureSettings::Mode::Automatic;

    // ---- 1. exposure (ADR-039: before everything, so bloom thresholds are in exposed units) ----
    // Metering reads the *pre-exposure* image. The measurement it consumes is the previous frame's,
    // read back synchronously, so the loop is a pure function of the frames that came before it.
    float measured = 0.0f;
    const bool haveMeasured = takeMeasurement(measured);
    const float exposure =
        scene::updateExposure(exposureState_, measured, autoExposure && haveMeasured, s.exposureDeltaSeconds, s.exposure);
    stats_.exposureScale = exposure;
    stats_.exposureEv100 = exposureState_.ev100;
    stats_.meteredLuminance = haveMeasured ? measured : -1.0f;
    if (autoExposure) {
        encodeMetering(encoder, in, pool, base);
    } else {
        // Manual: nothing is metered, so nothing may be left in flight. ADR-385 -- every slot, not
        // just the current one, or switching automatic -> manual -> automatic would surface a
        // reading from before the switch two frames after it.
        meterPending_.fill(false);
    }
    if (std::abs(exposure - 1.0f) > 1e-3f) {
        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(exposure, 0.0f, 0.0f, 0.0f);
        stage_ = "post/exposure";
        runPass(encoder, exposure_, target, current, nullptr, nullptr, u);
        captureStage("exposure", target);
        current = target.view;
    }

    // ---- 1a. ADR-1072: the outline. After the exposure (its colour is in exposed units, like every
    // threshold below) and before everything that resamples the image without the depth buffer, so a
    // line hazes, defocuses, smears and blooms with the surface it is drawn round. Never encoded while
    // the amount is 0. -------------------------------------------------------------------------------
    if (s.outline.active() && in.depth) {
        const scene::PostOutlineSettings& o = s.outline;
        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(std::clamp(o.amount, 0.0f, 1.0f), std::max(o.width * pixelScale, 0.0f),
                              std::max(o.depthThreshold, 1e-4f), std::max(o.normalThreshold, 1e-4f));
        u.params1 = glm::vec4(glm::max(o.color, glm::vec3(0.0f)) * std::max(o.intensity, 0.0f),
                              o.silhouette >= 0.5f ? 1.0f : 0.0f);
        u.params2 = glm::vec4(std::max(o.fadeStart, 0.0f), std::max(o.fadeEnd, 0.0f),
                              o.objectEdges >= 0.5f && in.identifier ? 1.0f : 0.0f, in.normal ? 1.0f : 0.0f);
        // The camera's forward axis, for view depth (1 / view depth is linear across a plane on screen,
        // which is what makes the depth test silent on a floor).
        {
            const glm::vec4 far = in.invViewProj * glm::vec4(0.0f, 0.0f, 0.5f, 1.0f);
            const glm::vec3 ahead = glm::vec3(far) / far.w - in.cameraPos;
            const float len = glm::length(ahead);
            u.params3 = glm::vec4(len > 1e-6f ? ahead / len : glm::vec3(0.0f, 0.0f, -1.0f), 0.0f);
        }
        PassTextures textures;
        textures.source = current;
        textures.second = in.normal;
        textures.depth = in.depth;
        textures.identifier = in.identifier;
        stage_ = "post/outline";
        runPass(encoder, outline_, target, textures, u);
        captureStage("outline", target);
        current = target.view;
    }

    // ---- 1b. cinematic integration, atmospheric (Image/Look §68.1) -------------------------------
    // Here, and not later, for the reason depth of field is here: it reads depth, and everything
    // from the lens stage onward resamples the image without resampling the depth buffer. Ahead of
    // defocus rather than behind it, so a distant hazed object then defocuses as one thing.
    //
    // §60: not encoded at all unless the amount is off zero. That is the whole guarantee -- see the
    // comment on `scene::ImageLookIntegration` and docs/image-look-audit.md §5.
    if (s.look.atmosphericActive()) {
        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(std::clamp(s.look.atmospheric, 0.0f, 1.0f),
                              std::max(s.look.atmosphericDistance, 1e-3f), 0.0f, 0.0f);
        u.tintA = glm::vec4(s.look.atmosphericTint, 0.0f);
        stage_ = "post/look-atmos";
        runPass(encoder, lookAtmos_, target, current, nullptr, in.depth, u);
        captureStage("look-atmos", target);
        current = target.view;
    }

    // ---- 2. defocus: depth of field and the tilt-shift band (a lens effect, but it needs
    // undistorted depth) ---------------------------------------------------------------------
    // ADR-079: one pass serves both. They differ only in how the circle of confusion is decided -
    // by distance from a focus plane, or by distance from a band across the frame - and the shader
    // takes the larger of the two circles, so a scene may run either or both. The timeline stage
    // stays "post/dof" because it is still one pass and splitting the label would only make the
    // same microseconds harder to find.
    const bool dofOn = s.dofEnabled && s.dofMaxRadius > 0.0f;
    const bool tiltShiftOn = s.tiltShiftEnabled && s.tiltShiftMaxRadius > 0.0f;
    if (dofOn || tiltShiftOn) {
        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(s.focusDistance, s.focusRange, s.dofMaxRadius * pixelScale, s.dofPhysical ? 1.0f : 0.0f);
        u.params1 = glm::vec4(s.lens.focalLength, s.lens.aperture, s.lens.sensorHeight, static_cast<float>(in.height));
        const float rotation = glm::radians(s.tiltShiftRotation);
        u.params2 = glm::vec4(s.tiltShiftCentre, std::cos(rotation), std::sin(rotation));
        u.params3 = glm::vec4(std::max(s.tiltShiftBandWidth, 0.0f) * 0.5f, std::max(s.tiltShiftFalloff, 1e-4f),
                              s.tiltShiftMaxRadius * pixelScale, tiltShiftOn ? 1.0f : 0.0f);
        // ADR-1094: z = the physical defocus's tap cap (0 = the shader's own 192).
        const float tapCap = in.effectQuality < 0.999f ? std::max(24.0f, std::round(192.0f * in.effectQuality)) : 0.0f;
        u.params4 = glm::vec4(dofOn ? 1.0f : 0.0f, base.outputSize.x / std::max(base.outputSize.y, 1.0f), tapCap, 0.0f);
        stage_ = "post/dof";
        // The depth view is still bound when only the band is running: binding the placeholder
        // instead would cost a bind group rebuild for a texture the shader never reads.
        runPass(encoder, dof_, target, current, nullptr, in.depth, u);
        captureStage("dof", target);
        current = target.view;
    }
    // ---- 3. motion blur: tile-based reconstruction over the velocity target (ADR-035/040) -------
    // Blur length is the frame's screen motion times the shutter fraction (ADR-037), so a zero
    // shutter angle is exactly no blur. Without a velocity target the pass is skipped entirely -
    // the old depth-reprojection fallback is gone, and with it camera-only blur.
    const float shutterFraction = std::clamp(s.lens.shutterAngle, 0.0f, 360.0f) / 360.0f;
    const float blurScale = s.motionBlurAmount * shutterFraction;
    if (blurScale > 1e-4f && in.velocity != nullptr) {
        // ADR-917: the tile scales with the radius. The reconstruction gathers only from the 3x3
        // tiles around a pixel, so the smear a tile can carry is bounded by the tile's edge; the
        // radius already scaled with the frame and the tile did not, so at 4320 lines a 240 px smear
        // was being gathered through 20 px tiles and cut short at the neighbourhood's edge.
        const auto authoredTile = static_cast<float>(std::clamp<std::uint32_t>(s.motionBlurTileSize, 4, 40));
        const std::uint32_t tileSize = std::clamp<std::uint32_t>(
            static_cast<std::uint32_t>(std::lround(authoredTile * pixelScale)), 4, kMaxMotionBlurTile);
        const std::uint32_t tilesX = (in.width + tileSize - 1) / tileSize;
        const std::uint32_t tilesY = (in.height + tileSize - 1) / tileSize;
        const float maxRadius = std::max(1.0f, s.motionBlurMaxRadius * pixelScale);
        stats_.motionBlurTile = tileSize;
        stats_.motionBlurRadius = maxRadius;
        auto tiles = pool.acquire(tilesX, tilesY, kVelocityFormat);
        auto neighbours = pool.acquire(tilesX, tilesY, kVelocityFormat);
        Uniforms u = base;
        u.outputSize = glm::vec2(static_cast<float>(tilesX), static_cast<float>(tilesY));
        u.texelSize = 1.0f / u.outputSize;
        u.params0 = glm::vec4(blurScale, static_cast<float>(tileSize), maxRadius, 0.0f);
        u.params1 = glm::vec4(static_cast<float>(in.width), static_cast<float>(in.height), 0.0f, 0.0f);
        stage_ = "post/motionblur";
        if (tileSize <= kSinglePassMotionBlurTile) {
            runPass(encoder, velocityTileMax_, tiles, in.velocity, nullptr, nullptr, u);
        } else {
            // ADR-917: a tile past 40 px is taken in two passes, the longest velocity along each
            // tile-wide run of a row and then the longest of those down each tile-tall column --
            // the same maximum, found in O(tile) reads a texel instead of O(tile^2). Measured at
            // 7680x4320 with 80 px tiles, the single pass took the motion blur from 13.7 ms to
            // 47.7 ms. The runs are kept at RG16F, the tiles' own format, so the two can differ
            // from one pass only where two velocities tie to within a half float's precision.
            auto rows = pool.acquire(tilesX, in.height, kVelocityFormat);
            Uniforms r = u;
            r.outputSize = glm::vec2(static_cast<float>(tilesX), static_cast<float>(in.height));
            r.texelSize = 1.0f / r.outputSize;
            runPass(encoder, velocityTileMaxRows_, rows, in.velocity, nullptr, nullptr, r);
            runPass(encoder, velocityTileMaxColumns_, tiles, rows.view, nullptr, nullptr, u);
            pool.release(rows);
        }
        runPass(encoder, velocityNeighbourMax_, neighbours, tiles.view, nullptr, nullptr, u);

        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms b = base;
        b.params0 = glm::vec4(blurScale, static_cast<float>(std::clamp<std::uint32_t>(s.motionBlurSamples, 2, 32)),
                              maxRadius, static_cast<float>(tileSize));
        PassTextures textures;
        textures.source = current;
        textures.second = neighbours.view;
        textures.third = in.velocity;
        textures.depth = in.depth;
        runPass(encoder, motionBlur_, target, textures, b);
        captureStage("motionblur", target);
        current = target.view;
        pool.release(tiles);
        pool.release(neighbours);
    }
    // ---- 4. lens: distortion and chromatic aberration -------------------------------------------
    // ADR-1540: the fisheye remap rides the same pass (scene/lens_projection.hpp is its reference). The source's
    // half-angle tangents come from the frame's own inverse view-projection, so they follow any camera and lens.
    const float fisheye = std::clamp(s.fisheye, 0.0f, 1.0f);
    if (std::abs(s.distortion) > 1e-4f || s.chromaticAberration > 1e-4f || fisheye > 1e-4f) {
        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(s.chromaticAberration, s.distortion, fisheye,
                              static_cast<float>(static_cast<int>(scene::fisheyeModelFrom(s.fisheyeModel))));
        {
            const auto dirAt = [&](float x, float y) {
                const glm::vec4 w = in.invViewProj * glm::vec4(x, y, 0.5f, 1.0f);
                return glm::normalize(glm::vec3(w) / w.w - in.cameraPos);
            };
            const glm::vec3 c = dirAt(0.0f, 0.0f);
            const auto tanTo = [&](const glm::vec3& d) {
                const float along = glm::dot(d, c);
                return along > 1e-6f ? glm::length(d - c * along) / along : 0.0f;
            };
            u.params1 = glm::vec4(tanTo(dirAt(1.0f, 0.0f)), tanTo(dirAt(0.0f, 1.0f)), 0.0f, 0.0f);
        }
        stage_ = "post/lens";
        runPass(encoder, lens_, target, current, nullptr, nullptr, u);
        captureStage("lens", target);
        current = target.view;
    }

    // ---- 4b. ADR-1065: shock, tears, blocks, split, radial blur, sort -- one pass, never encoded while every
    // amount is 0. Beside the lens and before bloom, so the glow follows the damage. ----------------------------
    if (s.glitch.glitchPassActive()) {
        const scene::PostGlitchSettings& g = s.glitch;
        const float h = static_cast<float>(in.height);
        const float w = static_cast<float>(in.width);
        const auto taps = [&](float full) { return std::max(1.0f, std::round(full * std::clamp(in.tapScale, 0.1f, 1.0f))); };
        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(g.shockAmount * pixelScale / std::max(h, 1.0f), g.shockRadius, g.shockWidth,
                              std::clamp(g.shockChroma, 0.0f, 1.0f));
        u.params1 = glm::vec4(g.shockCenterX, g.shockCenterY, std::clamp(g.glitchAmount, 0.0f, 1.0f),
                              std::max(g.glitchBlock * pixelScale, 1.0f));
        const double epoch = std::floor(in.renderTime * static_cast<double>(std::max(g.glitchRate, 0.0f))) +
                             static_cast<double>(g.glitchSeed);
        u.params2 = glm::vec4(static_cast<float>(epoch), std::clamp(g.glitchTear, 0.0f, 1.0f),
                              g.glitchTearShift * pixelScale / std::max(w, 1.0f), std::clamp(g.glitchSwap, 0.0f, 1.0f));
        u.params3 = glm::vec4(g.glitchDrift * pixelScale, g.splitAmount * pixelScale, glm::radians(g.splitAngle),
                              std::clamp(g.splitSpectral, 0.0f, 1.0f));
        u.params4 = glm::vec4(std::clamp(g.sortAmount, 0.0f, 1.0f), g.sortThreshold, g.sortLength * pixelScale,
                              glm::radians(g.sortAngle));
        u.tintA = glm::vec4(g.sortInvert, std::clamp(g.radialAmount, 0.0f, 1.0f), g.radialCenterX, g.radialCenterY);
        u.tintB = glm::vec4(taps(32.0f), taps(12.0f), taps(8.0f), 0.0f);
        stage_ = "post/glitch";
        runPass(encoder, glitch_, target, current, nullptr, nullptr, u);
        captureStage("glitch", target);
        current = target.view;
    }

    // ---- 5. bloom, halation, anamorphic ----------------------------------------------------------
    const bool bloomOn = s.bloomEnabled && s.bloomIntensity > 0.0f;
    const bool anamorphicOn = s.anamorphicEnabled && s.anamorphicIntensity > 0.0f;
    const bool halationOn = s.halationEnabled && s.halationIntensity > 0.0f;
    const bool pyramidOn = bloomOn || anamorphicOn;
    // The tent's blend weight: 0.5 halves each coarser level's share, so the pyramid's mean equals
    // the prefiltered image's mean whatever the level count (energy-conserving upsample, ADR-039).
    const float blend = std::clamp(s.bloomRadius * 0.5f, 0.05f, 0.95f);

    // ---- ADR-917: the pyramids see the frame at the reference's size ------------------------------
    //
    // A frame whole octaves finer than the reference is box-filtered down by them before either
    // pyramid reads it, and its emission target with it -- which is exactly the relation between a
    // supersampled final and the preview it was tuned on. So both prefilters threshold the same
    // boxes of the picture the reference's do (bloom's a 2x2 of the frame, halation's a 4x4), and
    // every level after is the reference's own. Building the extra octaves as pyramid levels
    // instead -- thresholding boxes a quarter or a sixteenth of the size, and filtering the result
    // down -- measurably moved the look: a subtractive threshold takes a larger share from the edge
    // of a small source when its boxes are coarse, so the finer frame's halo carried 1.4x the
    // energy, and at 4x the reference the halation's core came out twice as wide. What is left,
    // less than an octave, the plan shares between the two levels that bracket it.
    wgpu::TextureView pyramidSource = current;
    wgpu::TextureView pyramidEmission = in.emission;
    std::uint32_t pyramidWidth = in.width;
    std::uint32_t pyramidHeight = in.height;
    std::vector<gpu::TransientTexture> boxed;
    if (pyramidOn || halationOn) {
        const auto whole = static_cast<std::uint32_t>(std::max(0.0f, std::floor(octaves + 1e-4f)));
        for (std::uint32_t k = 0; k < whole && pyramidWidth >= 4 && pyramidHeight >= 4; ++k) {
            pyramidWidth /= 2;
            pyramidHeight /= 2;
            stage_ = pyramidOn ? "post/bloom" : "post/halation";
            auto colour = pool.acquire(pyramidWidth, pyramidHeight, kHdrFormat, pyramidUsage(), "pyramid-box");
            runPass(encoder, boxDown_, colour, pyramidSource, nullptr, nullptr, base);
            captureStage("pyramid/box" + std::to_string(k + 1), colour);
            pyramidSource = colour.view;
            boxed.push_back(colour);
            if (pyramidOn && pyramidEmission) {
                auto emission =
                    pool.acquire(pyramidWidth, pyramidHeight, kHdrFormat, pyramidUsage(), "pyramid-box-emission");
                runPass(encoder, boxDown_, emission, pyramidEmission, nullptr, nullptr, base);
                pyramidEmission = emission.view;
                boxed.push_back(emission);
            }
            ++stats_.pyramidBoxOctaves;
        }
    }
    const float pyramidOctaves = octaves - static_cast<float>(stats_.pyramidBoxOctaves);
    const glm::vec2 pyramidTexel =
        1.0f / glm::vec2(static_cast<float>(pyramidWidth), static_cast<float>(pyramidHeight));

    wgpu::TextureView bloom;
    std::uint32_t bloomWidth = 0; // the assembled bloom's own width, for the streak's source choice
    std::vector<gpu::TransientTexture> down;
    if (pyramidOn) {
        // ADR-917: the authored depth is the depth at the reference height, and the plan shares
        // the fraction of an octave left after the box between the levels that bracket it, so the
        // coarsest level -- the glow's reach -- is the same fraction of the frame at every size
        // (scene::planPyramid).
        std::uint32_t w = std::max(1u, pyramidWidth / 2);
        std::uint32_t h = std::max(1u, pyramidHeight / 2);
        const scene::PyramidPlan plan = scene::planPyramid(s.bloomLevels, blend, pyramidOctaves, w, h);
        for (std::uint32_t level = 0; level < plan.levels; ++level) {
            auto target = pool.acquire(w, h, kHdrFormat, pyramidUsage(), "bloom-down");
            Uniforms u = base;
            if (level == 0) {
                u.texelSize = pyramidTexel;
                u.params0 = glm::vec4(s.bloomThreshold, s.bloomKnee, std::clamp(s.bloomEmissionWeight, 0.0f, 1.0f),
                                      pyramidEmission ? 1.0f : 0.0f);
                // The exposure the scene has already been scaled by. The emission target is written
                // by the scene pass, *before* exposure; `source` here is after it. Without this the
                // ratio of the two is off by the exposure factor -- which at ev-2 suppresses the
                // glow on the very lights the mask exists to keep.
                u.params1 = glm::vec4(exposure, 0.0f, 0.0f, 0.0f);
                PassTextures textures;
                textures.source = pyramidSource;
                textures.emission = pyramidEmission;
                stage_ = "post/bloom";
                runPass(encoder, prefilter_, target, textures, u);
            } else {
                u.texelSize =
                    1.0f / glm::vec2(static_cast<float>(down.back().width), static_cast<float>(down.back().height));
                runPass(encoder, downsample_, target, down.back().view, nullptr, nullptr, u);
            }
            captureStage(level == 0 ? std::string("bloom/prefilter") : "bloom/down" + std::to_string(level), target);
            down.push_back(target);
            w = std::max(1u, w / 2);
            h = std::max(1u, h / 2);
        }
        stats_.bloomLevels = static_cast<std::uint32_t>(down.size());
        const PyramidResult assembled = buildPyramid(encoder, pool, base, down, s.bloomRadius, plan, "bloom");
        bloom = assembled.view;
        bloomWidth = assembled.width;
    }

    // Halation: its own, coarser pyramid over a warm-weighted threshold (ADR-039), reading the same
    // boxed frame and planned the same way as bloom's, so its halo holds its size too (ADR-917).
    wgpu::TextureView halation;
    if (halationOn) {
        std::vector<gpu::TransientTexture> hdown;
        std::uint32_t w = std::max(1u, pyramidWidth / 4);
        std::uint32_t h = std::max(1u, pyramidHeight / 4);
        const scene::PyramidPlan plan = scene::planPyramid(s.bloomLevels, blend, pyramidOctaves, w, h);
        for (std::uint32_t level = 0; level < plan.levels; ++level) {
            auto target = pool.acquire(w, h, kHdrFormat, pyramidUsage(), "halation-down");
            Uniforms u = base;
            if (level == 0) {
                u.texelSize = pyramidTexel;
                u.params0 = glm::vec4(s.halationThreshold, s.bloomKnee, std::clamp(s.halationWarmth, 0.0f, 1.0f), 0.0f);
                stage_ = "post/halation";
                runPass(encoder, halationPrefilter_, target, pyramidSource, nullptr, nullptr, u);
            } else {
                u.texelSize =
                    1.0f / glm::vec2(static_cast<float>(hdown.back().width), static_cast<float>(hdown.back().height));
                runPass(encoder, downsample_, target, hdown.back().view, nullptr, nullptr, u);
            }
            captureStage(level == 0 ? std::string("halation/prefilter") : "halation/down" + std::to_string(level),
                         target);
            hdown.push_back(target);
            w = std::max(1u, w / 2);
            h = std::max(1u, h / 2);
        }
        stats_.halationLevels = static_cast<std::uint32_t>(hdown.size());
        halation = buildPyramid(encoder, pool, base, hdown, s.bloomRadius * s.halationRadius, plan, "halation").view;
    }
    for (const gpu::TransientTexture& t : boxed) {
        pool.release(t); // both prefilters have read them
    }

    // The wide tier: halation tinted and the anamorphic streak, in one texture the composite adds.
    wgpu::TextureView wide;
    if (halationOn || (anamorphicOn && bloom)) {
        // Quarter resolution: both tiers are low-frequency by construction.
        const std::uint32_t w = std::max(1u, in.width / 4);
        const std::uint32_t h = std::max(1u, in.height / 4);
        auto target = pool.acquire(w, h, kHdrFormat, pyramidUsage(), "wide");
        Uniforms u = base;
        u.texelSize = 1.0f / glm::vec2(static_cast<float>(w), static_cast<float>(h));

        // ---- the streak's sampling rate and its source (docs/post-artifact-forensics.md) --------
        //
        // The streak is a gaussian reaching `8 * stretch` texels of *this* target. Which tells you
        // nothing about how often to sample it, and the pass used to sample it eight times a side
        // whatever the reach -- one tap every `stretch` texels. At Glowmere's authored stretch of
        // 10.386 that is a sigma-33 gaussian sampled every ten texels, undersampled twentyfold, and
        // an undersampled filter is not a blur: it is a comb. Measured on an impulse, the pass
        // returned a row of copies whose period equalled `stretch` exactly across a fivefold sweep,
        // and that comb over the water's field of discrete sparkles is the reported lattice.
        //
        // Two numbers fix it, and both follow from one rule -- *no tap may step further than the
        // texel of the texture it reads*:
        //
        //   taps    enough of them that the spacing is a texel of the level below, bounded by a
        //           budget so a large stretch costs samples linearly rather than quadratically;
        //   source  the finest pyramid level whose texel is at least the tap spacing, so whatever
        //           the budget leaves unresolved has already been filtered away rather than
        //           aliased. The level is chosen from the reach, not fixed, so a short streak reads
        //           a fine level and only a long one reaches for a coarse one -- which is the real
        //           trade here: the coarser the level, the softer the streak is *vertically*, and
        //           an anamorphic streak that has gone soft in both axes is a blob. The budget is
        //           what buys the anisotropy back, and it is why it is as high as it is.
        //
        // Nothing about the streak's *shape* changes: the reach stays `8 * stretch` texels and the
        // gaussian's sigma stays `3.2 * stretch` texels, expressed below in the new tap units.
        //
        // ADR-917: texels AT THE REFERENCE HEIGHT. This target is a quarter of the frame, so its
        // texel is a fixed fraction of the picture only if the reach follows the frame; unscaled, a
        // 4320-line final drew the streak a quarter as long, across the picture, as its 1080-line
        // preview. Scaled, the tap count and the source level below are chosen from the scaled
        // reach exactly as before, so a long streak at 4K reads the same pyramid level -- the same
        // fraction of the frame -- its preview did, and the comb rule is kept at every size.
        const float stretch = std::max(s.anamorphicStretch, 1e-3f);
        const float reach = 8.0f * stretch * pixelScale; // in this target's texels
        stats_.anamorphicReach = (anamorphicOn && bloom) ? reach : 0.0f;
        const auto taps = static_cast<std::uint32_t>(
            std::clamp(std::ceil(reach), 1.0f, static_cast<float>(kAnamorphicTapBudget)));
        const float spacing = reach / static_cast<float>(taps); // texels of this target
        // The finest level whose texel is at least `spacing`. `down` runs fine to coarse and its
        // level 0 is half the frame, so that level's texel is half a texel of this quarter-
        // resolution target. `bloom` -- the assembled pyramid, which is what this pass has always
        // read -- sits at that same finest resolution, so it is tried first and kept whenever the
        // sampling can support it. In practice a streak long enough to be worth switching on always
        // moves off it: spacing lands near one texel of this target and `bloom`'s is half that.
        // The margin is Nyquist's, stated plainly: reconstructing a texel needs two samples across
        // it, so the tap spacing has to be *half* a source texel and not a whole one. Sampling at
        // exactly one tap per texel still aliases, and measurably so -- at stretch 4 and 6 the
        // one-texel rule left 28 and 43 isolated peaks in the streak where the half-texel rule
        // leaves none.
        const float required = 2.0f * spacing;
        wgpu::TextureView streakSource = bloom;
        // ADR-917: `bloom` is the finest level that carries weight, which in a frame finer than the
        // reference is coarser than `down.front()`; its own width is what its texel is.
        if (!down.empty() && static_cast<float>(w) / static_cast<float>(std::max(bloomWidth, 1u)) < required) {
            streakSource = down.back().view; // nothing coarse enough: the coarsest is the best there is
            for (const gpu::TransientTexture& level : down) {
                if (static_cast<float>(w) / static_cast<float>(level.width) >= required) {
                    streakSource = level.view;
                    break;
                }
            }
        }
        stats_.anamorphicTaps = taps;

        u.params0 = glm::vec4(spacing, std::clamp(s.anamorphicGhosts, 0.0f, 1.0f),
                              (anamorphicOn && bloom) ? 1.0f : 0.0f, halationOn ? 1.0f : 0.0f);
        // Tap count, and the gaussian's sigma expressed in taps: `3.2 * stretch` texels over
        // `spacing` texels per tap, which is 0.4 * taps and so is exactly 3.2 at the old eight.
        u.params1 = glm::vec4(static_cast<float>(taps), 0.4f * static_cast<float>(taps), 0.0f, 0.0f);
        u.tintA = glm::vec4(s.halationTint * s.halationIntensity, 0.0f);
        u.tintB = glm::vec4(s.anamorphicTint * s.anamorphicIntensity, 0.0f);
        PassTextures textures;
        textures.source = streakSource;
        textures.second = halation;
        stage_ = "post/anamorphic";
        runPass(encoder, wide_, target, textures, u);
        captureStage("wide", target);
        wide = target.view;
    }

    // ---- 6. composite: bloom + wide tier + colour grade -------------------------------------------
    {
        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(s.bloomIntensity, (bloomOn && bloom) ? 1.0f : 0.0f, wide ? 1.0f : 0.0f, 0.0f);
        u.params1 = glm::vec4(s.contrast, s.saturation, s.temperature, s.tint);
        // ADR-038: the scene's depth bands grade contrast and saturation by distance. Without
        // them the count is zero and the grade is exactly the uniform one it has always been.
        std::uint32_t layerCount = 0;
        if (in.composition != nullptr) {
            for (const scene::DepthLayer& layer : in.composition->layers) {
                if (layerCount >= kMaxDepthLayers) {
                    break;
                }
                u.depthLayers[layerCount++] = glm::vec4(layer.start, layer.end, layer.contrast, layer.saturation);
            }
        }
        u.params2 = glm::vec4(s.hueShift, static_cast<float>(layerCount), 0.0f, 0.0f);
        // ADR-1050: the spectrum sweep rides the composite (HDR, before the tone map, so it blooms
        // through nothing but still clips like light). params3 and params4 are the depth-of-field
        // passes' in their own uniforms; here they are free.
        const bool sweep = s.sweepIntensity > 0.0f || s.sweepWash > 0.0f;
        u.params3 = glm::vec4(s.sweepProgress, std::max(s.sweepWidth, 1e-3f), s.sweepIntensity, s.sweepWash);
        u.params4 = glm::vec4(glm::radians(s.sweepAngle), s.sweepSpan, sweep ? 1.0f : 0.0f, s.sweepHue);
        u.tintA = glm::vec4(s.sweepTrail, 0.0f, 0.0f, 0.0f);
        PassTextures textures;
        textures.source = current;
        textures.second = bloom;
        textures.third = wide;
        textures.depth = in.depth; // the depth grade needs the real depth, not the placeholder
        stage_ = "post/composite";
        runPass(encoder, composite_, target, textures, u);
        captureStage("composite", target);
        current = target.view;
        output_ = target.texture;
    }

    // ---- 6b. cinematic integration: colour, local contrast, light wrap (Image/Look §68.2-4) -------
    // After the composite because all three are statements about the *graded* image -- the point of
    // colour integration is that the elements share the look they will be shown in, and grading
    // afterwards would undo it. Before FXAA because FXAA is an edge filter and light wrap
    // deliberately creates a soft edge that FXAA should then treat as one.
    //
    // All three read the same wide local mean, so it is computed once: quarter-resolution
    // downsample (the existing 13-tap `fs_downsample`, a real prefilter) then a separable gaussian.
    // Not a single wide gather -- docs/post-artifact-forensics.md is the record of what a gaussian
    // sampled more coarsely than its source's texel actually is, and the water lattice it printed.
    //
    // §60: none of these four passes is encoded when every amount is zero.
    if (s.look.lookActive()) {
        std::uint32_t lw = std::max(1u, in.width / 4);
        std::uint32_t lh = std::max(1u, in.height / 4);
        stage_ = "post/look";

        // Quarter-resolution prefilter. Reusing `fs_downsample` rather than a plain bilinear tap:
        // it is the Jimenez 13-tap, which is what makes the spacing below Nyquist-safe.
        auto small = pool.acquire(lw, lh, kHdrFormat);
        {
            Uniforms u = base;
            u.texelSize = 1.0f / base.outputSize;
            runPass(encoder, downsample_, small, current, nullptr, nullptr, u);
        }
        // The author's radius is in pixels at the reference height, as every other radius in
        // `PostSettings` is; at quarter resolution that is a quarter of the pixels. The tap count
        // covers +-3 sigma, which is where a gaussian has 99.7% of its weight, and is bounded so a
        // large radius costs samples linearly rather than making the pass unbounded.
        float sigma = std::max(s.look.localContrastRadius * pixelScale * 0.25f, 0.5f);
        // ADR-917: when +-3 sigma is more than the budget -- which a frame four times the reference
        // height reaches with the default radius -- take the low-pass down an octave (the same
        // 13-tap, a real prefilter) and halve sigma, rather than cutting the gaussian off. At the
        // reference nothing here runs, so the stage is unchanged there.
        while (sigma * 3.0f > static_cast<float>(kLookBlurTapBudget) && lw >= 16 && lh >= 16) {
            const std::uint32_t nw = std::max(1u, lw / 2);
            const std::uint32_t nh = std::max(1u, lh / 2);
            auto next = pool.acquire(nw, nh, kHdrFormat);
            Uniforms u = base;
            u.texelSize = 1.0f / glm::vec2(static_cast<float>(lw), static_cast<float>(lh));
            runPass(encoder, downsample_, next, small.view, nullptr, nullptr, u);
            pool.release(small);
            small = next;
            lw = nw;
            lh = nh;
            sigma *= 0.5f;
            ++stats_.lookOctaves;
        }
        const auto taps = static_cast<float>(
            std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::ceil(3.0f * sigma)), 1, kLookBlurTapBudget));
        auto blurH = pool.acquire(lw, lh, kHdrFormat);
        auto blurV = pool.acquire(lw, lh, kHdrFormat);
        {
            Uniforms u = base;
            u.outputSize = glm::vec2(static_cast<float>(lw), static_cast<float>(lh));
            u.texelSize = 1.0f / u.outputSize;
            u.params0 = glm::vec4(sigma, taps, 1.0f, 0.0f);
            runPass(encoder, lookBlur_, blurH, small.view, nullptr, nullptr, u);
            u.params0 = glm::vec4(sigma, taps, 0.0f, 1.0f);
            runPass(encoder, lookBlur_, blurV, blurH.view, nullptr, nullptr, u);
        }
        captureStage("look/mean", blurV);
        pool.release(small);
        pool.release(blurH);

        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(std::clamp(s.look.colour, 0.0f, 1.0f), std::clamp(s.look.localContrast, 0.0f, 1.0f),
                              std::clamp(s.look.lightWrap, 0.0f, 1.0f), 0.0f);
        PassTextures textures;
        textures.source = current;
        textures.second = blurV.view;
        runPass(encoder, look_, target, textures, u);
        captureStage("look", target);
        pool.release(blurV);
        current = target.view;
        output_ = target.texture;
    }

    // ---- 6c. ADR-1065: the display -- mosaic, posterise and dither, scanlines. After the grade and the look (it is
    // about the picture as shown), before FXAA. Never encoded while every amount is 0. ---------------------------
    if (s.glitch.displayPassActive()) {
        const scene::PostGlitchSettings& g = s.glitch;
        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(std::clamp(g.displayScanlines, 0.0f, 1.0f), std::max(g.displayLines, 1.0f),
                              g.displayPixelate >= 1.0f ? std::max(g.displayPixelate * pixelScale, 1.0f) : 0.0f,
                              g.displayPosterize >= 2.0f ? std::round(g.displayPosterize) : 0.0f);
        u.params1 = glm::vec4(std::clamp(g.displayDither, 0.0f, 1.0f), std::max(g.displayLetterbox, 0.0f),
                              std::clamp(g.displayLetterboxAmount, 0.0f, 1.0f), 0.0f);
        PassTextures textures;
        textures.source = current;
        stage_ = "post/display";
        runPass(encoder, display_, target, textures, u);
        captureStage("display", target);
        current = target.view;
        output_ = target.texture;
    }

    // ---- 7. output: edge antialiasing (ADR-059) ---------------------------------------------------
    // Before sharpening, because sharpening an aliased edge fixes the contrast and keeps the stair
    // step; and inside the HDR chain, where the pass can still be skipped without a target copy.
    if (in.antialias && s.antialias > 1e-4f) {
        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(std::clamp(s.antialias, 0.0f, 1.0f), 0.0f, 0.0f, 0.0f);
        PassTextures textures;
        textures.source = current;
        stage_ = "post/fxaa";
        runPass(encoder, fxaa_, target, textures, u);
        captureStage("fxaa", target);
        current = target.view;
        output_ = target.texture;
    }

    // ---- 8. output: sharpening (the tone map, vignette and grain follow in tonemap.wgsl) ----------
    if (s.sharpen > 1e-4f) {
        auto target = pool.acquire(in.width, in.height, kHdrFormat);
        Uniforms u = base;
        u.params0 = glm::vec4(s.sharpen, static_cast<float>(s.sharpenId), in.identifier ? 1.0f : 0.0f, 0.0f);
        PassTextures textures;
        textures.source = current;
        textures.identifier = in.identifier;
        stage_ = "post/sharpen";
        runPass(encoder, sharpen_, target, textures, u);
        captureStage("sharpen", target);
        current = target.view;
        output_ = target.texture;
    }
    return current;
}

} // namespace avgen::rendering
