#pragma once

// The Perform output preview, GPU half (ADR-2424; plan Phase F, piece F-4).
//
// A small texture (at most 640x360, the live target's aspect) that Perform's body shows with ImGui::Image. Each refresh is
// one render pass through the output mapper's plain-blit fast path, from the live target into the small texture, encoded
// into its own command buffer and submitted after the frame's own. So:
//   * it is a GPU-side downscale: nothing is read back to the CPU, and ImGui samples the small texture, not the target;
//   * the picture is one frame behind the show (this frame's copy is drawn on the next frame), which a monitor does not
//     show;
//   * its cost is measured at every refresh: the CPU time to encode and submit, plus the pass's GPU time when timing is on
//     (`gpuTiming`: off in the show, because timing the pass reads a timestamp buffer back; on in the tests and in the
//     measurement run, AVGEN_PERFORM_PREVIEW_TIMING=1).
// `ui::studio::PreviewBudget` takes those costs and switches the preview off for the show when its median goes over 0.2 ms.

#include "core/error.hpp"
#include "gpu/frame_timeline.hpp"
#include "rendering/output_mapper.hpp"

#include <webgpu/webgpu_cpp.h>

#include <cstdint>
#include <memory>

namespace avgen::gpu {
class Context;
}

namespace avgen::app {

class PerformPreview {
public:
    PerformPreview(gpu::Context& context, rendering::OutputMapper& mapper, bool gpuTiming = false);
    ~PerformPreview();
    PerformPreview(const PerformPreview&) = delete;
    PerformPreview& operator=(const PerformPreview&) = delete;

    struct Refresh {
        bool encoded = false;
        bool resized = false; // the texture is new: ImGui must forget the old one's cached bind group
        double cpuMs = 0.0;  // encode, finish and submit
    };
    // Copies `source` (width x height, TextureBinding) into the small texture. Its own command buffer, submitted here.
    [[nodiscard]] Refresh refresh(const wgpu::TextureView& source, std::uint32_t width, std::uint32_t height);
    // After the frame's submit: lets the timestamp readback (when timing is on) land. Never blocks.
    void collect();

    // The small texture's view as the ImGui texture id; 0 before the first refresh or after `release`.
    [[nodiscard]] std::uint64_t textureId() const;
    // For the tests, which read it back (CopySrc); the show never does.
    [[nodiscard]] const wgpu::Texture& texture() const;
    [[nodiscard]] std::uint32_t width() const { return width_; }
    [[nodiscard]] std::uint32_t height() const { return height_; }
    [[nodiscard]] bool hasFrame() const { return refreshes_ > 0; }
    [[nodiscard]] std::uint64_t refreshes() const { return refreshes_; }
    // The newest landed GPU time of the pass in ms; negative when timing is off or nothing has landed.
    [[nodiscard]] double gpuMs() const { return gpuMs_; }
    // True once for each new GPU time (the readback lags a frame or two and refreshes are every other frame).
    [[nodiscard]] bool takeGpuMs(double& ms);
    // Drops the texture (the show ended); the next refresh makes a new one.
    void release();

private:
    gpu::Context& context_;
    rendering::OutputMapper& mapper_;
    std::unique_ptr<gpu::FrameTimeline> timeline_;
    wgpu::Texture texture_;
    wgpu::TextureView view_;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::uint64_t refreshes_ = 0;
    double gpuMs_ = -1.0;
    bool gpuFresh_ = false;
    std::uint64_t gpuSeen_ = 0;
};

} // namespace avgen::app
