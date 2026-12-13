#pragma once

// WebGPU device context (ADR-001). This is the only module that includes webgpu headers, and
// context.cpp is the only file allowed to know it is talking to Dawn. Everything the engine
// needs from the API is reachable through the wgpu:: handles returned here; the facade adds
// nothing WebGPU does not have.

#include "core/error.hpp"

#include <webgpu/webgpu_cpp.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace avgen::gpu {

class Surface;

class BlobCache; // ADR-1811, gpu/blob_cache.hpp

struct ContextDesc {
    void* metalLayer = nullptr;      // CAMetalLayer*; nullptr = headless (offscreen only)
    bool requestTimestamps = true;   // ask for the timestamp-query feature if available
    // Ask for IOSurface shared-texture import + MTLSharedEvent fences (texture sharing, 1.2).
    bool requestSharedTextures = true;
    bool preferHighPerformance = true;
    std::string label = "avgen";
    // ADR-1811: where Dawn's persistent blob cache lives across processes (compiled shader artefacts). Empty: no
    // persistent cache, as before -- the tests' contexts, so a test never depends on what an earlier run left. The
    // cache uses a subdirectory keyed by the Dawn commit, the adapter and the OS build.
    std::filesystem::path pipelineCacheDir;
};

struct Capabilities {
    std::string adapterName;
    std::string backendName;
    std::string adapterType;
    std::string vendor;
    bool timestampQuery = false;
    // ADR-410: RG11B10Ufloat as a RENDER TARGET, which is an optional feature rather than a given
    // -- sampling it is always allowed, drawing into it is not. The temporal history ring wants it
    // because it halves the ring's memory against RGBA16Float; it falls back to RGBA16Float where
    // the adapter says no, so this cap changes a cost and never a picture.
    bool rg11b10Renderable = false;
    bool sharedTextureIOSurface = false;   // SharedTextureMemoryIOSurface + SharedFenceMTLSharedEvent
    wgpu::Limits limits{};
};

class Context {
public:
    static Result<std::unique_ptr<Context>> create(const ContextDesc& desc);
    ~Context();
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    [[nodiscard]] const wgpu::Instance& instance() const { return instance_; }
    [[nodiscard]] const wgpu::Adapter& adapter() const { return adapter_; }
    [[nodiscard]] const wgpu::Device& device() const { return device_; }
    [[nodiscard]] const wgpu::Queue& queue() const { return queue_; }
    [[nodiscard]] const Capabilities& capabilities() const { return caps_; }

    // ---- primary surface (absent in headless mode) ----
    // The window given at creation owns the primary Surface; these forward to it. Further output
    // windows create their own gpu::Surface on this device (see gpu/surface.hpp).
    [[nodiscard]] bool hasSurface() const { return primarySurface_ != nullptr; }
    [[nodiscard]] Surface* primarySurface() const { return primarySurface_.get(); }
    [[nodiscard]] wgpu::TextureFormat surfaceFormat() const;
    [[nodiscard]] std::uint32_t surfaceWidth() const;
    [[nodiscard]] std::uint32_t surfaceHeight() const;
    // (Re)configures the swapchain to the given pixel size. No-op when headless or size is zero.
    void configureSurface(std::uint32_t width, std::uint32_t height);
    // Acquires the current swapchain texture view. Fails on lost/outdated surfaces after one
    // reconfigure attempt.
    [[nodiscard]] Result<wgpu::TextureView> acquireSurfaceView();
    void present();

    // ---- synchronisation ----
    void processEvents();     // pumps callbacks (errors, map-async, compilation info)
    void waitForQueue();      // blocks until all submitted work has completed
    // Queue::Submit of one command buffer. With AVGEN_SUBMIT_WAIT set (ADR-2640, a diagnostic) it also waits for the
    // queue to drain, so no two submissions are ever in flight together; unset it is exactly Queue::Submit.
    void submit(wgpu::CommandBuffer& commands);
    // Waits for a future with a timeout, pumping events. Returns false on timeout.
    bool waitFor(wgpu::Future future, std::uint64_t timeoutNs = 10'000'000'000ull);

    // ---- diagnostics ----
    [[nodiscard]] std::uint64_t errorCount() const { return errorCount_; }
    [[nodiscard]] const std::string& lastError() const { return lastError_; }
    void clearErrors() { errorCount_ = 0; lastError_.clear(); }

    // ---- ADR-2131: did the GPU run it? ----
    // macOS aborts a command buffer that runs past its GPU watchdog (kIOGPUCommandBufferCallbackErrorTimeout) and then
    // IGNORES the process's later submissions; Dawn surfaces neither -- no validation error, no device loss -- so the
    // frames read back as zeros with "GPU errors: 0". A stamp is the evidence a command buffer executed: it copies a
    // fresh token into `dst` at `dstOffset` (8 bytes, 8-aligned; `dst` needs CopyDst) as part of `encoder`'s work, and
    // the reader compares what lands there with the returned token once the work is done. A mismatch is
    // `reportNotExecuted`, which counts as a GPU error.
    [[nodiscard]] std::uint64_t encodeExecutionStamp(wgpu::CommandEncoder& encoder, const wgpu::Buffer& dst,
                                                     std::uint64_t dstOffset);
    void reportNotExecuted(std::string_view what);
    static constexpr std::uint64_t kExecutionStampBytes = 8;
    [[nodiscard]] bool deviceLost() const { return deviceLost_; }

    static std::string toString(wgpu::StringView view);

    // ADR-1811: the persistent blob cache, or nullptr when none was asked for (or it could not be opened).
    [[nodiscard]] const BlobCache* blobCache() const { return blobCache_.get(); }

private:
    Context() = default;
    void onError(wgpu::ErrorType type, wgpu::StringView message);

    // First, so it is destroyed last: Dawn's workers may still store into it while the device goes.
    std::unique_ptr<BlobCache> blobCache_;
    wgpu::Instance instance_;
    wgpu::Adapter adapter_;
    wgpu::Device device_;
    wgpu::Queue queue_;
    std::unique_ptr<Surface> primarySurface_;
    Capabilities caps_;
    std::uint64_t errorCount_ = 0;
    std::string lastError_;
    bool deviceLost_ = false;
    // ADR-2131: the stamps' source, a ring of 8-byte slots so an encoder still unsubmitted keeps its own token
    wgpu::Buffer stampSource_;
    std::uint64_t nextStamp_ = 0;
};

} // namespace avgen::gpu
