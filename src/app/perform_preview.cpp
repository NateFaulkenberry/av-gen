#include "app/perform_preview.hpp"

#include "gpu/context.hpp"
#include "ui/studio/perform_preview.hpp"

#include <chrono>

namespace avgen::app {

PerformPreview::PerformPreview(gpu::Context& context, rendering::OutputMapper& mapper, bool gpuTiming)
    : context_(context), mapper_(mapper) {
    if (gpuTiming) {
        timeline_ = std::make_unique<gpu::FrameTimeline>(context);
    }
}

PerformPreview::~PerformPreview() = default;

PerformPreview::Refresh PerformPreview::refresh(const wgpu::TextureView& source, std::uint32_t width,
                                                std::uint32_t height) {
    Refresh out;
    const auto start = std::chrono::steady_clock::now();
    const ui::studio::PreviewSize size = ui::studio::previewSizeFor(width, height);
    if (size.width == 0 || size.height == 0 || !source) {
        return out;
    }
    if (!texture_ || width_ != size.width || height_ != size.height) {
        wgpu::TextureDescriptor desc{};
        desc.label = "perform-preview";
        desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {size.width, size.height, 1};
        desc.format = wgpu::TextureFormat::BGRA8Unorm;
        texture_ = context_.device().CreateTexture(&desc);
        if (!texture_) {
            return out;
        }
        view_ = texture_.CreateView();
        width_ = size.width;
        height_ = size.height;
        out.resized = true;
    }
    wgpu::CommandEncoder encoder = context_.device().CreateCommandEncoder();
    const wgpu::PassTimestampWrites* stamps = nullptr;
    if (timeline_ != nullptr) {
        timeline_->beginFrame();
        stamps = timeline_->mark("perform-preview", gpu::FrameTimeline::PassKind::Render);
    }
    if (auto r = mapper_.draw(encoder, source, view_, width_, height_, rendering::OutputMapping::identity(),
                              wgpu::TextureFormat::BGRA8Unorm, stamps);
        !r) {
        return out;
    }
    if (timeline_ != nullptr) {
        timeline_->resolve(encoder);
    }
    wgpu::CommandBuffer commands = encoder.Finish();
    context_.queue().Submit(1, &commands);
    out.cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    out.encoded = true;
    ++refreshes_;
    return out;
}

void PerformPreview::collect() {
    if (timeline_ == nullptr) {
        return;
    }
    timeline_->collect();
    if (timeline_->completedFrames() == gpuSeen_) {
        return;
    }
    gpuSeen_ = timeline_->completedFrames();
    const double ms = timeline_->msFor("perform-preview");
    if (ms >= 0.0) {
        gpuMs_ = ms;
        gpuFresh_ = true;
    }
}

bool PerformPreview::takeGpuMs(double& ms) {
    if (!gpuFresh_) {
        return false;
    }
    gpuFresh_ = false;
    ms = gpuMs_;
    return true;
}

const wgpu::Texture& PerformPreview::texture() const {
    return texture_;
}

std::uint64_t PerformPreview::textureId() const {
    return refreshes_ > 0 ? reinterpret_cast<std::uint64_t>(view_.Get()) : 0;
}

void PerformPreview::release() {
    view_ = nullptr;
    texture_ = nullptr;
    width_ = height_ = 0;
    refreshes_ = 0;
    gpuMs_ = -1.0;
    gpuFresh_ = false;
}

} // namespace avgen::app
