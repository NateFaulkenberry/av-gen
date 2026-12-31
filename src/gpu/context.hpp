#pragma once

// WebGPU device context (ADR-001). This is the only module that includes webgpu headers, and
// context.cpp is the only file allowed to know it is talking to Dawn. Everything the engine
// needs from the API is reachable through the wgpu:: handles returned here; the facade adds
// nothing WebGPU does not have.

#include "gpu/error_tally.hpp"
#include "core/error.hpp"

#include <webgpu/webgpu_cpp.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <atomic>
#include <functional>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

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
    // ADR-3124: the block-compressed texture families the adapter exposes. Only ASTC is requested on the device (the
    // texture cache encodes nothing else), so `textureCompressionAstc` is the one a caller may create a texture in;
    // the other two are recorded for the log and the probe test. This Dawn pin has no ASTC HDR feature at all.
    bool textureCompressionAstc = false;
    bool textureCompressionBc = false;      // reported, not requested
    bool textureCompressionEtc2 = false;    // reported, not requested
    wgpu::Limits limits{};
};

// ADR-3274: whose work is being encoded and checked. Studio's window and the renders beside it share one device and one
// queue; each answers for its own buffers, so neither fails for what the other lost.
enum class WorkDomain : std::uint8_t { Window, Render };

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
    // The lifetime total: a verdict on the process (its exit code). Work that asks whether IT raised an error opens a
    // `gpu::ErrorWindow` over `errors()` instead (ADR-3274).
    [[nodiscard]] std::uint64_t errorCount() const { return errors_.total; }
    [[nodiscard]] const ErrorTally& errors() const { return errors_; }
    [[nodiscard]] const std::string& lastError() const { return lastError_; }
    void clearErrors() { errors_ = {}; renderAborts_ = 0; lastError_.clear(); }

    // ---- ADR-2131: did the GPU run it? ----
    // macOS aborts a command buffer that runs past its GPU watchdog (kIOGPUCommandBufferCallbackErrorTimeout) and then
    // IGNORES the process's later submissions; Dawn surfaces neither -- no validation error, no device loss -- so the
    // frames read back as zeros with "GPU errors: 0". A stamp is the evidence a command buffer executed: it copies a
    // fresh token into `dst` at `dstOffset` (8 bytes, 8-aligned; `dst` needs CopyDst) as part of `encoder`'s work, and
    // the reader compares what lands there with the returned token once the work is done. A mismatch is
    // `reportNotExecuted`, which counts as a GPU error.
    [[nodiscard]] std::uint64_t encodeExecutionStamp(wgpu::CommandEncoder& encoder, const wgpu::Buffer& dst,
                                                     std::uint64_t dstOffset);
    void reportNotExecuted(std::string_view what); // for the current domain
    // The same for a frame of the live window, which no render beside it answers for (ADR-3274).
    void reportWindowFrameNotExecuted(std::string_view what);

    // ---- ADR-3274: whose work, and whether the GPU still takes it ----
    // Window when the context has a surface, Render when it has none; a render job sets Render for as long as it works
    // (`WorkScope`). The ledger below is kept apart for each.
    [[nodiscard]] WorkDomain domain() const { return domain_; }
    void setDomain(WorkDomain domain) { domain_ = domain; }
    // The buffers macOS did not run since the process started: the window's, and the renders'.
    [[nodiscard]] std::uint64_t windowAborts() const { return errors_.windowAborts; }
    [[nodiscard]] std::uint64_t renderAborts() const { return renderAborts_; }
    // Any was lost: work is cut into smaller pieces for the rest of the session.
    [[nodiscard]] bool underPressure() const { return windowAborts() + renderAborts() > 0; }
    // Submits one empty, stamped buffer and waits for it: false when macOS is ignoring this process's work (ADR-2701).
    [[nodiscard]] bool stillRuns();

    // Finishes and submits what `encoder` holds, waits for the GPU to run it, and says whether it did and how long it
    // took. The stamp is read back through the map that is the wait, so a discarded buffer is known before anything else
    // is submitted. A buffer that did not run is reported under `label`. `encoder` is spent.
    struct CheckedRun {
        bool ran = false;
        double ms = 0.0;
    };
    [[nodiscard]] CheckedRun runChecked(wgpu::CommandEncoder& encoder, std::string_view label);
    // Called, at most every 30 ms, between the waited pieces of a render's frame: the window's host keeps its events
    // moving there. Never called for the window's own frames.
    void setPieceHook(std::function<void()> hook) { pieceHook_ = std::move(hook); }
    // Tests: a waited piece this says true to counts as one macOS did not run. It is given the piece's label.
    void setLosePieceForTest(std::function<bool(std::string_view)> lose) { losePiece_ = std::move(lose); }
    // The buffers `submit` and `runChecked` sent.
    [[nodiscard]] std::uint64_t submissions() const { return submissions_; }
    static constexpr std::uint64_t kExecutionStampBytes = 8;
    [[nodiscard]] bool deviceLost() const { return deviceLost_; }

    // ---- ADR-2700: the ledger -- did EVERY command buffer of the frame run? ----
    // The stamp above proves the buffer it ends. A frame is several buffers (ADR-2445), and a GPU hang
    // (kIOGPUCommandBufferCallbackErrorHang, a GPU restart) discards the one that was running -- often a middle one -- while
    // the frame's last buffer still runs, stamps and reads back: a half-drawn frame written with no error.
    // `finishStamped` is `encoder.Finish()` with a stamp as the buffer's last command, recorded in the ledger under
    // `label`. `claimLedger` is called once, when the frame's final buffer is encoded: it copies every stamp recorded since
    // the last claim into `dst` at `dstOffset` (at most kLedgerClaimMax, 8 bytes each) and returns what to expect there.
    // `checkLedger` compares the copies; a mismatch names the buffer and is `reportNotExecuted`.
    struct LedgerClaim {
        std::vector<std::uint64_t> tokens;
        std::vector<std::string> labels;
    };
    static constexpr std::uint32_t kLedgerClaimMax = 256;
    static constexpr std::uint64_t kLedgerClaimBytes = kLedgerClaimMax * kExecutionStampBytes;
    [[nodiscard]] wgpu::CommandBuffer finishStamped(wgpu::CommandEncoder& encoder, std::string_view label);
    [[nodiscard]] LedgerClaim claimLedger(wgpu::CommandEncoder& encoder, const wgpu::Buffer& dst, std::uint64_t dstOffset);
    // The first buffer that did not run, or empty. `landed` holds what was read back at the claim's offset.
    [[nodiscard]] static std::string checkLedger(const LedgerClaim& claim, const std::uint8_t* landed);
    // Claims and reads back everything outstanding now (waits for the queue). The one-frame paths use it.
    [[nodiscard]] std::string verifyLedgerNow();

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
    ErrorTally errors_;
    std::string lastError_;
    bool deviceLost_ = false;
    // ADR-2131: the stamps' source, a ring of 8-byte slots so an encoder still unsubmitted keeps its own token
    wgpu::Buffer stampSource_;
    std::uint64_t nextStamp_ = 0;
    // ADR-2700: the ledger's slots, one per buffer since the last claim. ADR-3274: one ledger per domain, so a window
    // frame never claims (and answers for) a render's buffers, nor the other way round.
    static constexpr std::uint32_t kLedgerSlots = 4096;
    struct Ledger {
        wgpu::Buffer buffer;
        std::uint32_t claimed = 0; // slots [claimed, next) are recorded and not yet claimed
        std::uint32_t next = 0;
        std::vector<std::uint64_t> tokens;
        std::vector<std::string> labels;
    };
    std::mutex ledgerMutex_;
    std::array<Ledger, 2> ledgers_;
    [[nodiscard]] Ledger& ledger() { return ledgers_[static_cast<std::size_t>(domain_)]; }
    std::uint64_t ledgerUnverified_ = 0; // buffers submitted with no room in the ledger
    // ADR-3274
    WorkDomain domain_ = WorkDomain::Render;
    std::uint64_t renderAborts_ = 0;
    wgpu::Buffer pieceStamp_; // runChecked's read-back, one at a time
    std::function<void()> pieceHook_;
    std::function<bool(std::string_view)> losePiece_; // setLosePieceForTest
    std::atomic<std::uint64_t> submissions_{0};
    std::chrono::steady_clock::time_point pieceHookAt_{};
};

// The current domain for a scope.
class WorkScope {
public:
    WorkScope(Context& context, WorkDomain domain) : context_(context), before_(context.domain()) {
        context_.setDomain(domain);
    }
    ~WorkScope() { context_.setDomain(before_); }
    WorkScope(const WorkScope&) = delete;
    WorkScope& operator=(const WorkScope&) = delete;

private:
    Context& context_;
    WorkDomain before_;
};

} // namespace avgen::gpu
