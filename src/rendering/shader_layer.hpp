#pragma once

// GPU side of user shader layers (milestone 0.4): compiles the generated module, owns pass
// targets (ping-pong for persistent feedback targets), builds bind groups per pass, and draws.
// Mirrors shaders::ShaderLayerSet by (id, version); on compile failure the last good pipelines
// stay in use, or an error shader (magenta stripes) if there were none.

#include "core/error.hpp"
#include "gpu/pipeline_compile.hpp"
#include "gpu/texture.hpp"
#include "shaders/shader_format.hpp"
#include "shaders/shader_layers.hpp"

#include <webgpu/webgpu_cpp.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace avgen::gpu {
class Context;
class FrameTimeline;
class ShaderLibrary;
} // namespace avgen::gpu

namespace avgen::rendering {

// Per-frame inputs shared by every layer.
struct ShaderFrameContext {
    std::uint32_t width = 0;  // layer output size (the HDR target)
    std::uint32_t height = 0;
    wgpu::TextureView inputImage;    // post stage: the current HDR scene; else null (1x1 black used)
    wgpu::TextureView layerImage;    // ADR-3394, stage over: the composition layer it reads; else null (1x1 black)
    wgpu::TextureView audioSpectrum; // binCount x 1 RGBA16F; null = 1x1 black
    wgpu::TextureView audioWaveform; // ADR-3395: 2048 x 1 RGBA16F; null = 1x1 black, which is silence
    // ADR-3330: what a layer with "DEPTH" reads: the scene's depth buffer (whole and no longer written: post and late
    // stages) and the camera it was drawn with. Null: the layer sees sky everywhere (a background layer).
    wgpu::TextureView sceneDepth;
    shaders::SceneCameraUniforms sceneCamera;
    std::uint64_t frameIndex = 0;
    // The frame timeline a layer's intermediate passes mark themselves on (gpu/frame_timeline.hpp);
    // null leaves them untimed, in which case their cost lands on the next marked pass.
    gpu::FrameTimeline* timeline = nullptr;
};

class ShaderLayerGpu {
public:
    ShaderLayerGpu(gpu::Context& context, gpu::ShaderLibrary& shaders, std::uint32_t id);

    // (Re)compiles from the layer's generated module. Returns the compile error (also kept in
    // error()) but leaves the previous pipelines in place.
    Result<void> compile(const shaders::ShaderLayer& layer);
    [[nodiscard]] std::uint64_t version() const { return version_; }
    [[nodiscard]] const std::string& error() const { return error_; }
    [[nodiscard]] bool usable() const { return module_ != nullptr; }
    // It never compiled, and draws the error pattern.
    [[nodiscard]] bool drawsError() const { return drawsError_; }

    // Runs every non-output pass into its target (own render passes on the encoder).
    void renderPasses(wgpu::CommandEncoder& encoder, const shaders::ShaderLayer& layer, const ShaderFrameContext& ctx);
    // Draws the output pass into the caller's render pass (fullscreen triangle). ADR-3390: at the layer's opacity, over
    // what the pass already holds; at 1 it replaces it, with the pipeline it always had.
    void drawOutput(wgpu::RenderPassEncoder& pass, wgpu::TextureFormat targetFormat, bool withDepth,
                    const shaders::ShaderLayer& layer, const ShaderFrameContext& ctx);
    // ADR-3390: this frame does not draw the layer because its opacity is 0. A layer with a persistent target starts over
    // when it is drawn again: its history is black and its sys.frameIndex counts from 0, so one that seeds itself on its
    // first frame seeds again, and what it shows does not depend on how long it was away.
    void noteFadedOut() { fadedOut_ = true; }
    // ADR-3390: begins compiling, on Dawn's workers, every pipeline a frame of this layer can need, so that a layer that
    // starts at 0, or fades for the first time, is not compiled in the frame that shows it.
    void prepare(wgpu::TextureFormat outputFormat);
    [[nodiscard]] std::size_t pipelinesPending() const;

private:
    enum PipelineFlags : std::uint32_t { kWithDepth = 1u << 16, kBlended = 1u << 17 };
    struct Target {
        std::string name;
        bool persistent = false;
        wgpu::TextureFormat format = wgpu::TextureFormat::RGBA8Unorm;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        wgpu::Texture textures[2];
        wgpu::TextureView views[2];
        int current = 0; // write index for persistent targets
        bool cleared = false;
        [[nodiscard]] const wgpu::TextureView& readView() const { return persistent ? views[1 - current] : views[0]; }
        [[nodiscard]] const wgpu::TextureView& writeView() const { return persistent ? views[current] : views[0]; }
    };

    Result<wgpu::RenderPipeline> pipelineFor(wgpu::TextureFormat format, bool withDepth, bool blended = false);
    // Calls `use` with the descriptor of the pipeline `key` (format | flags) names.
    void describePipeline(std::uint32_t key, const std::function<void(const wgpu::RenderPipelineDescriptor&)>& use) const;
    void startOver(wgpu::CommandEncoder& encoder, float frameIndex);
    // Makes the targets for this shader at this size. ADR-3399: a persistent target keeps what it holds when only the
    // size changed: one whose own size did not change is kept as it is, one that did is scaled on `encoder`. Without an
    // encoder (inside a render pass) targets already made for this shader are left as they are.
    void ensureTargets(const ShaderFrameContext& ctx, wgpu::CommandEncoder* encoder);
    // Draws `from`'s last frame into `to`'s, each texel taken whole from the nearest one.
    void scaleInto(wgpu::CommandEncoder& encoder, const Target& from, const Target& to);
    // The pipelines `scaleInto` draws with, made when the layer compiles and not in the frame that resizes it.
    void makeScalePipelines();
    // `writing` is the target the pass draws into, null for the output pass.
    wgpu::BindGroup makeBindGroup(std::size_t passIndex, const ShaderFrameContext& ctx, const Target* writing);
    void writeUniforms(std::size_t passIndex, const shaders::ShaderLayer& layer, const ShaderFrameContext& ctx,
                       std::uint32_t passWidth, std::uint32_t passHeight);
    void writeSceneCamera(const ShaderFrameContext& ctx);
    Result<wgpu::ShaderModule> compileModule(const std::string& source, const std::string& label);

    gpu::Context& context_;
    gpu::ShaderLibrary& shaders_;
    std::uint32_t id_;
    std::uint64_t version_ = 0;
    std::string error_;
    shaders::ShaderDescription description_; // of the compiled module
    wgpu::ShaderModule module_;
    wgpu::BindGroupLayout layout_;
    wgpu::PipelineLayout pipelineLayout_;
    std::map<std::uint32_t, wgpu::RenderPipeline> pipelines_; // key: format | PipelineFlags
    std::map<std::uint32_t, std::shared_ptr<gpu::BackgroundPipeline>> preparing_; // the same keys, on their way
    bool drawsError_ = false;
    bool fadedOut_ = false;
    float firstFrame_ = 0.0f; // the sys.frameIndex it last started over at
    std::map<wgpu::TextureFormat, wgpu::RenderPipeline> scalePipelines_;
    std::vector<wgpu::Buffer> stdBuffers_;                    // one per pass
    wgpu::Buffer inputsBuffer_;
    std::size_t inputsBufferSize_ = 0;
    wgpu::Sampler sampler_;
    gpu::GpuTexture black_;
    wgpu::Buffer sceneCameraBuffer_; // ADR-3330: these two only for a layer with "DEPTH"
    wgpu::TextureView noDepth_;      // 1x1, bound where there is no scene depth; the generated code never reads it then
    std::vector<Target> targets_; // named targets in pass order (output pass has none)
    std::uint32_t targetsWidth_ = 0;
    std::uint32_t targetsHeight_ = 0;
    std::uint64_t targetsVersion_ = 0;
};

class ShaderStack {
public:
    ShaderStack(gpu::Context& context, gpu::ShaderLibrary& shaders);
    // Creates/recompiles GPU layers to match the set; drops removed ones.
    void sync(const shaders::ShaderLayerSet& layers);
    // ADR-3390: with it on (the live editor), the pipelines of a layer are begun in the background one `sync` after it
    // compiled.
    void setPrepares(bool on, wgpu::TextureFormat outputFormat) {
        prepares_ = on;
        outputFormat_ = outputFormat;
    }
    [[nodiscard]] std::size_t pipelinesPending() const;
    // ADR-3390: draws `input` into the pass as it is, for a post or late layer that is then drawn over it at its opacity.
    Result<void> drawInput(wgpu::RenderPassEncoder& pass, wgpu::TextureFormat targetFormat, const wgpu::TextureView& input);
    [[nodiscard]] ShaderLayerGpu* find(std::uint32_t id);
    [[nodiscard]] std::string errorFor(std::uint32_t id) const;
    [[nodiscard]] std::size_t size() const { return layers_.size(); }

private:
    gpu::Context& context_;
    gpu::ShaderLibrary& shaders_;
    std::map<std::uint32_t, std::unique_ptr<ShaderLayerGpu>> layers_;
    Result<void> ensureInputPipeline(wgpu::TextureFormat targetFormat);
    std::vector<std::uint32_t> toPrepare_; // compiled in the last sync
    bool prepares_ = false;
    wgpu::TextureFormat outputFormat_ = wgpu::TextureFormat::RGBA16Float;
    wgpu::RenderPipeline inputPipeline_;
    wgpu::TextureFormat inputPipelineFormat_ = wgpu::TextureFormat::Undefined;
};

} // namespace avgen::rendering
