#include "rendering/shader_probe.hpp"

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "gpu/texture.hpp"
#include "rendering/shader_layer.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <limits>

namespace avgen::rendering {

using nlohmann::json;

json ShaderProbeResult::toJson() const {
    json d = json::array();
    for (const auto& x : diagnostics) {
        d.push_back(x.toJson());
    }
    json j{{"passed", passed},
                {"compiled", compiled},
                {"timedOut", timedOut},
                {"deviceLost", deviceLost},
                {"overBudget", overBudget},
                {"msAt64x36", smallMs},
                {"msAt640x360", largeMs},
                {"estimatedMsAt1080p", estimatedMsAt1080p},
                {"diagnostics", d},
                {"summary", summary}};
    if (readsDepth) {
        j["estimatedDepthMsAt1080p"] = estimatedDepthMsAt1080p;
    }
    return j;
}

namespace {

constexpr std::uint32_t kProbeLayerId = 0xFFFF0001u;

struct Frame {
    bool ok = false;
    bool timedOut = false;
    double ms = 0.0;
    std::string error;
};

// A depth picture for a layer that reads one: a flat surface 50 m from the default camera.
wgpu::TextureView standInDepth(gpu::Context& context, std::uint32_t w, std::uint32_t h) {
    wgpu::TextureDescriptor desc{};
    desc.label = "shader-probe-depth";
    desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
    desc.dimension = wgpu::TextureDimension::e2D;
    desc.size = {w, h, 1};
    desc.format = wgpu::TextureFormat::Depth24Plus;
    const wgpu::TextureView view = context.device().CreateTexture(&desc).CreateView();
    wgpu::RenderPassDepthStencilAttachment depth{};
    depth.view = view;
    depth.depthLoadOp = wgpu::LoadOp::Clear;
    depth.depthStoreOp = wgpu::StoreOp::Store;
    depth.depthClearValue = 0.98f;
    wgpu::RenderPassDescriptor rp{};
    rp.label = "shader-probe-depth-clear";
    rp.colorAttachmentCount = 0;
    rp.depthStencilAttachment = &depth;
    wgpu::CommandEncoder encoder = context.device().CreateCommandEncoder();
    encoder.BeginRenderPass(&rp).End();
    wgpu::CommandBuffer commands = encoder.Finish();
    context.queue().Submit(1, &commands);
    return view;
}

// One frame of the layer alone into a `w` x `h` RGBA16F target, submitted and waited for (with a timeout).
Frame drawOnce(gpu::Context& context, ShaderLayerGpu& gpuLayer, const shaders::ShaderLayer& layer,
               const wgpu::TextureView& input, const wgpu::TextureView& sceneDepth, std::uint32_t w, std::uint32_t h,
               std::uint64_t frameIndex, double timeoutSeconds) {
    Frame f;
    wgpu::TextureDescriptor desc{};
    desc.label = "shader-probe-target";
    desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
    desc.dimension = wgpu::TextureDimension::e2D;
    desc.size = {w, h, 1};
    desc.format = wgpu::TextureFormat::RGBA16Float;
    wgpu::Texture target = context.device().CreateTexture(&desc);
    wgpu::TextureView view = target.CreateView();

    ShaderFrameContext ctx;
    ctx.width = w;
    ctx.height = h;
    ctx.inputImage = layer.stage == shaders::LayerStage::Background ? wgpu::TextureView{} : input;
    ctx.layerImage = input; // ADR-3394: read by a layer of the stage over only
    ctx.sceneDepth = sceneDepth;
    ctx.frameIndex = frameIndex;

    context.device().PushErrorScope(wgpu::ErrorFilter::Validation);
    wgpu::CommandEncoder encoder = context.device().CreateCommandEncoder();
    gpuLayer.renderPasses(encoder, layer, ctx);
    wgpu::RenderPassColorAttachment color{};
    color.view = view;
    color.loadOp = wgpu::LoadOp::Clear;
    color.storeOp = wgpu::StoreOp::Store;
    color.clearValue = {0, 0, 0, 1};
    wgpu::RenderPassDescriptor rp{};
    rp.label = "shader-probe-output";
    rp.colorAttachmentCount = 1;
    rp.colorAttachments = &color;
    wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&rp);
    gpuLayer.drawOutput(pass, wgpu::TextureFormat::RGBA16Float, false, layer, ctx);
    pass.End();
    wgpu::CommandBuffer commands = encoder.Finish();
    std::string scopeError;
    auto scope = context.device().PopErrorScope(
        wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
            if (type != wgpu::ErrorType::NoError) {
                scopeError = gpu::Context::toString(msg);
            }
        });
    context.waitFor(scope, 2'000'000'000ull);
    if (!scopeError.empty() || !gpuLayer.error().empty()) {
        f.error = !gpuLayer.error().empty() ? gpuLayer.error() : scopeError;
        return f;
    }
    const auto began = std::chrono::steady_clock::now();
    context.queue().Submit(1, &commands);
    bool done = false;
    auto work = context.queue().OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
                                                    [&done](wgpu::QueueWorkDoneStatus, wgpu::StringView) { done = true; });
    const bool finished = context.waitFor(work, static_cast<std::uint64_t>(timeoutSeconds * 1e9));
    f.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    if (!finished || !done) {
        f.timedOut = true;
        return f;
    }
    f.ok = true;
    return f;
}

} // namespace

std::optional<ShaderCost> shaderCost(const std::function<bool(std::uint32_t, std::uint32_t, double&)>& time,
                                     const ShaderProbeOptions& options) {
    ShaderCost c{.smallMs = std::numeric_limits<double>::infinity(), .largeMs = std::numeric_limits<double>::infinity()};
    double spent = 0.0;
    do {
        double small = 0.0;
        double large = 0.0;
        if (!time(64, 36, small) || !time(640, 360, large)) {
            return std::nullopt;
        }
        c.smallMs = std::min(c.smallMs, small);
        c.largeMs = std::min(c.largeMs, large);
        c.msAt1080p = std::max(0.0, (c.largeMs - c.smallMs) / (640.0 * 360.0 - 64.0 * 36.0)) * 1920.0 * 1080.0;
        spent += std::max(1.0, (small + large) * options.frames); // a clock that stands still does not go on for ever
        c.tooSlow = c.msAt1080p > options.refuseMsAt1080p;
    } while (c.tooSlow && spent < options.againMs);
    return c;
}

ShaderProbeResult probeShaderLayer(gpu::Context& context, gpu::ShaderLibrary& shaders, const shaders::ShaderLayer& layerIn,
                                   const ShaderProbeOptions& options) {
    ShaderProbeResult r;
    const auto verdict = [&](std::string message) {
        shaders::ShaderDiagnostic d;
        d.where = "limits";
        d.message = std::move(message);
        r.diagnostics.push_back(std::move(d));
    };
    // 1. The compile, alone, so its messages are this layer's and can be mapped.
    auto module = shaders.compile(layerIn.moduleSource, "user:" + layerIn.name);
    if (!module) {
        r.diagnostics = shaders::mapCompilerMessages(module.error().message, layerIn.moduleSource, layerIn.parsed);
        // The library's text is "shader '<label>' failed to compile:" then the messages; anything else is the scope's.
        r.summary = r.diagnostics.empty() ? "the shader did not compile" : [&] {
            const auto& d = r.diagnostics.front();
            return d.line == 0 ? fmt::format("the shader did not compile: {}", d.message)
                               : fmt::format("the shader did not compile: line {}: {}", d.line, d.message);
        }();
        return r;
    }
    r.compiled = true;

    // The layer as the renderer will draw it, with this frame's inputs packed (the defaults, when nothing has run yet).
    shaders::ShaderLayer layer = layerIn;
    if (layer.packedInputs.empty()) {
        std::vector<std::vector<float>> values;
        for (const auto& input : layer.parsed.description.inputs) {
            std::vector<float> v = input.defaultValue;
            v.resize(input.componentCount(), 0.0f);
            values.push_back(std::move(v));
        }
        shaders::packInputs(layer.parsed.description, layer.layout, values, layer.packedInputs);
    }
    layer.std.audio[0] = 0.5f;
    layer.std.audio[1] = 0.5f;
    layer.std.audio[2] = 0.5f;
    layer.std.audio[3] = 0.5f;
    layer.std.beat[0] = 120.0f;

    ShaderLayerGpu gpuLayer(context, shaders, kProbeLayerId);
    if (auto c = gpuLayer.compile(layer); !c) {
        verdict(c.error().message);
        r.summary = "the shader compiled but its pipeline did not build";
        return r;
    }
    gpu::GpuTexture input = gpu::solidTexture(context, 128, 128, 128, 255, false, "shader-probe-input");

    // 2. A tiny frame first: the canary for a layer that never finishes.
    r.readsDepth = layer.parsed.description.depth && layer.stage != shaders::LayerStage::Background;
    const auto timedRun = [&](std::uint32_t w, std::uint32_t h, std::uint64_t& frameIndex, double& best,
                              bool withDepth = true) -> bool {
        best = std::numeric_limits<double>::infinity();
        const wgpu::TextureView sceneDepth = r.readsDepth && withDepth ? standInDepth(context, w, h) : wgpu::TextureView{};
        for (std::uint32_t i = 0; i < std::max<std::uint32_t>(1, options.frames); ++i) {
            const Frame f = drawOnce(context, gpuLayer, layer, input.view, sceneDepth, w, h, frameIndex++,
                                     options.timeoutSeconds);
            if (context.deviceLost()) {
                r.deviceLost = true;
                verdict("the GPU device was lost while the layer drew; the layer is refused");
                return false;
            }
            if (!f.error.empty()) {
                verdict(f.error);
                return false;
            }
            if (f.timedOut) {
                r.timedOut = true;
                verdict(fmt::format("the layer did not finish one {}x{} frame in {:.0f} s; make its loops shorter",
                                    w, h, options.timeoutSeconds));
                return false;
            }
            best = std::min(best, f.ms);
        }
        return true;
    };
    std::uint64_t frameIndex = 0;
    double warm = 0.0;
    if (!timedRun(64, 36, frameIndex, warm)) { // the warm-up and the canary
        r.summary = r.diagnostics.back().message;
        return r;
    }
    // 3. Cost per pixel from the difference; the submit-and-wait overhead is in both and cancels.
    const auto cost = shaderCost([&](std::uint32_t w, std::uint32_t h, double& best) { return timedRun(w, h, frameIndex, best); }, options);
    if (!cost) {
        r.summary = r.diagnostics.back().message;
        return r;
    }
    r.smallMs = cost->smallMs;
    r.largeMs = cost->largeMs;
    r.estimatedMsAt1080p = cost->msAt1080p;
    if (cost->tooSlow) {
        r.overBudget = true;
        verdict(fmt::format("the layer would cost about {:.1f} ms a frame at 1920x1080, more than the {:.0f} ms a layer may; "
                            "use fewer loop trips or texture reads, or draw it in a smaller pass target",
                            r.estimatedMsAt1080p, options.refuseMsAt1080p));
        r.summary = r.diagnostics.back().message;
        return r;
    }
    if (r.estimatedMsAt1080p > options.warnMsAt1080p) {
        shaders::ShaderDiagnostic d;
        d.severity = "warning";
        d.where = "limits";
        d.message = fmt::format("the layer costs about {:.1f} ms a frame at 1920x1080; a live show has about 16 ms in all",
                                r.estimatedMsAt1080p);
        r.diagnostics.push_back(std::move(d));
    }
    r.summary = fmt::format("compiled and drew; about {:.2f} ms a frame at 1920x1080", r.estimatedMsAt1080p);
    if (r.readsDepth) {
        double without = 0.0;
        if (!timedRun(640, 360, frameIndex, without, false)) {
            r.summary = r.diagnostics.back().message;
            return r;
        }
        r.estimatedDepthMsAt1080p = std::clamp((r.largeMs - without) * (1920.0 * 1080.0) / (640.0 * 360.0), 0.0, r.estimatedMsAt1080p);
        r.summary += fmt::format(", about {:.2f} ms of it for reading the scene's depth", r.estimatedDepthMsAt1080p);
    }
    r.passed = true;
    log::info("shader probe '{}': {}", layer.name, r.summary);
    return r;
}

} // namespace avgen::rendering
