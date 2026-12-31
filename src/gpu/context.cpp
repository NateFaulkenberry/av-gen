#include "gpu/context.hpp"

#include "core/log.hpp"
#include "gpu/blob_cache.hpp"
#include "gpu/pipeline_compile.hpp"
#include "gpu/readback.hpp"
#include "gpu/surface.hpp"

#include <fmt/format.h>

#include <sys/sysctl.h>

#include <algorithm>
#include <chrono>
#include <array>
#include <cstdlib>
#include <string>
#include <cstring>
#include <vector>

namespace avgen::gpu {

namespace {

std::string osBuild() {
    char buf[64] = {};
    std::size_t size = sizeof(buf);
    if (::sysctlbyname("kern.osversion", buf, &size, nullptr, 0) != 0) {
        return "unknown";
    }
    return std::string(buf);
}

const char* backendName(wgpu::BackendType type) {
    switch (type) {
    case wgpu::BackendType::Metal: return "Metal";
    case wgpu::BackendType::Vulkan: return "Vulkan";
    case wgpu::BackendType::D3D12: return "D3D12";
    case wgpu::BackendType::D3D11: return "D3D11";
    case wgpu::BackendType::OpenGL: return "OpenGL";
    case wgpu::BackendType::OpenGLES: return "OpenGLES";
    case wgpu::BackendType::WebGPU: return "WebGPU";
    case wgpu::BackendType::Null: return "Null";
    default: return "Unknown";
    }
}

const char* adapterTypeName(wgpu::AdapterType type) {
    switch (type) {
    case wgpu::AdapterType::DiscreteGPU: return "discrete";
    case wgpu::AdapterType::IntegratedGPU: return "integrated";
    case wgpu::AdapterType::CPU: return "cpu";
    default: return "unknown";
    }
}

const char* errorTypeName(wgpu::ErrorType type) {
    switch (type) {
    case wgpu::ErrorType::Validation: return "validation";
    case wgpu::ErrorType::OutOfMemory: return "out-of-memory";
    case wgpu::ErrorType::Internal: return "internal";
    case wgpu::ErrorType::Unknown: return "unknown";
    default: return "error";
    }
}

} // namespace

std::string Context::toString(wgpu::StringView view) {
    if (view.data == nullptr) {
        return {};
    }
    if (view.length == WGPU_STRLEN) {
        return std::string(view.data);
    }
    return std::string(view.data, view.length);
}

Context::~Context() {
    primarySurface_.reset(); // unconfigures before the device goes away
    releaseRetainedPipelines(device_); // the capture-freeze fix's kept variants must not keep the device alive
    if (blobCache_) {
        const BlobCacheStats s = blobCache_->stats();
        log::info("pipeline cache: {} hit(s) ({:.1f} MB), {} miss(es), {} stored ({:.1f} MB), {} discarded as damaged, "
                  "{} store failure(s)",
                  s.loadHits, static_cast<double>(s.bytesLoaded) / 1.0e6, s.loadMisses, s.stores,
                  static_cast<double>(s.bytesStored) / 1.0e6, s.corrupt, s.storeFailures);
    }
}

Result<std::unique_ptr<Context>> Context::create(const ContextDesc& desc) {
    std::unique_ptr<Context> ctx(new Context());

    // ---- instance ----
    const std::array<wgpu::InstanceFeatureName, 1> instanceFeatures = {wgpu::InstanceFeatureName::TimedWaitAny};
    wgpu::InstanceDescriptor instanceDesc{};
    instanceDesc.requiredFeatureCount = instanceFeatures.size();
    instanceDesc.requiredFeatures = instanceFeatures.data();
    ctx->instance_ = wgpu::CreateInstance(&instanceDesc);
    if (!ctx->instance_) {
        return fail("wgpuCreateInstance failed (TimedWaitAny unsupported?)");
    }

    // ---- primary surface (optional); created before the adapter so it can be compatible ----
    wgpu::Surface rawSurface;
    if (desc.metalLayer != nullptr) {
        wgpu::SurfaceSourceMetalLayer metalSource{};
        metalSource.layer = desc.metalLayer;
        wgpu::SurfaceDescriptor surfaceDesc{};
        surfaceDesc.nextInChain = &metalSource;
        surfaceDesc.label = "avgen-surface";
        rawSurface = ctx->instance_.CreateSurface(&surfaceDesc);
        if (!rawSurface) {
            return fail("failed to create a WebGPU surface from the Metal layer");
        }
    }

    // ---- adapter ----
    wgpu::RequestAdapterOptions adapterOptions{};
    adapterOptions.powerPreference =
        desc.preferHighPerformance ? wgpu::PowerPreference::HighPerformance : wgpu::PowerPreference::LowPower;
    adapterOptions.compatibleSurface = rawSurface;
#if defined(__APPLE__)
    adapterOptions.backendType = wgpu::BackendType::Metal;
#endif
    std::string adapterError;
    auto adapterFuture = ctx->instance_.RequestAdapter(
        &adapterOptions, wgpu::CallbackMode::WaitAnyOnly,
        [&](wgpu::RequestAdapterStatus status, wgpu::Adapter adapter, wgpu::StringView message) {
            if (status == wgpu::RequestAdapterStatus::Success) {
                ctx->adapter_ = std::move(adapter);
            } else {
                adapterError = toString(message);
            }
        });
    if (ctx->instance_.WaitAny(adapterFuture, 5'000'000'000ull) != wgpu::WaitStatus::Success || !ctx->adapter_) {
        return fail("no suitable GPU adapter: {}", adapterError.empty() ? "timeout" : adapterError);
    }

    wgpu::AdapterInfo info{};
    ctx->adapter_.GetInfo(&info);
    ctx->caps_.adapterName = toString(info.device);
    ctx->caps_.vendor = toString(info.vendor);
    ctx->caps_.backendName = backendName(info.backendType);
    ctx->caps_.adapterType = adapterTypeName(info.adapterType);
    ctx->caps_.timestampQuery = desc.requestTimestamps && ctx->adapter_.HasFeature(wgpu::FeatureName::TimestampQuery);
    // Dawn's Metal backend needs both for a wrapped IOSurface: the import itself and the shared
    // event it hands back from EndAccess (share/syphon_share.mm waits on it GPU-side).
    ctx->caps_.sharedTextureIOSurface = desc.requestSharedTextures &&
        ctx->adapter_.HasFeature(wgpu::FeatureName::SharedTextureMemoryIOSurface) &&
        ctx->adapter_.HasFeature(wgpu::FeatureName::SharedFenceMTLSharedEvent);

    // What the adapter will admit to, for the record rather than for the renderer. Three of these
    // decide whether a whole class of per-pixel optimisation is even expressible here, and the
    // question has been answered from documentation twice and from the driver zero times:
    // `TransientAttachments` is Metal's memoryless storage mode (an attachment that never reaches
    // system memory), `FramebufferFetch` and the `PixelLocalStorage` pair are the two ways a
    // fragment shader can read what is already in the tile. Debug level: it is a condition of a
    // measurement, not news.
    {
        struct NamedFeature {
            wgpu::FeatureName feature;
            const char* name;
        };
        static constexpr NamedFeature kInteresting[] = {
            {wgpu::FeatureName::TransientAttachments, "TransientAttachments"},
            {wgpu::FeatureName::FramebufferFetch, "FramebufferFetch"},
            {wgpu::FeatureName::PixelLocalStorageCoherent, "PixelLocalStorageCoherent"},
            {wgpu::FeatureName::PixelLocalStorageNonCoherent, "PixelLocalStorageNonCoherent"},
            {wgpu::FeatureName::MSAARenderToSingleSampled, "MSAARenderToSingleSampled"},
            {wgpu::FeatureName::DualSourceBlending, "DualSourceBlending"},
            {wgpu::FeatureName::Subgroups, "Subgroups"},
            {wgpu::FeatureName::ShaderF16, "ShaderF16"},
        };
        std::string present;
        std::string absent;
        for (const auto& f : kInteresting) {
            std::string& into = ctx->adapter_.HasFeature(f.feature) ? present : absent;
            into += into.empty() ? f.name : std::string(", ") + f.name;
        }
        log::debug("adapter tile/bandwidth features present: {}", present.empty() ? "(none)" : present);
        log::debug("adapter tile/bandwidth features absent:  {}", absent.empty() ? "(none)" : absent);
    }

    // Request the adapter's full limits so nothing is capped at WebGPU defaults (ADR-001).
    wgpu::Limits adapterLimits{};
    ctx->adapter_.GetLimits(&adapterLimits);
    adapterLimits.nextInChain = nullptr;

    // ---- device ----
    ctx->caps_.rg11b10Renderable = ctx->adapter_.HasFeature(wgpu::FeatureName::RG11B10UfloatRenderable);

    // ADR-3124: compressed texture families. ASTC is requested when present (texture maps upload as ASTC 4x4); the rest
    // are recorded, once, at info level -- the answer decides what a texture cache can be on this machine.
    ctx->caps_.textureCompressionAstc = ctx->adapter_.HasFeature(wgpu::FeatureName::TextureCompressionASTC);
    ctx->caps_.textureCompressionBc = ctx->adapter_.HasFeature(wgpu::FeatureName::TextureCompressionBC);
    ctx->caps_.textureCompressionEtc2 = ctx->adapter_.HasFeature(wgpu::FeatureName::TextureCompressionETC2);
    log::info("adapter compressed textures: ASTC {}, BC {}, ETC2 {}", ctx->caps_.textureCompressionAstc ? "yes" : "no",
              ctx->caps_.textureCompressionBc ? "yes" : "no", ctx->caps_.textureCompressionEtc2 ? "yes" : "no");

    std::vector<wgpu::FeatureName> features;
    if (ctx->caps_.textureCompressionAstc) {
        features.push_back(wgpu::FeatureName::TextureCompressionASTC);
    }
    if (ctx->caps_.rg11b10Renderable) {
        features.push_back(wgpu::FeatureName::RG11B10UfloatRenderable);
    }
    if (ctx->caps_.timestampQuery) {
        features.push_back(wgpu::FeatureName::TimestampQuery);
    }
    if (ctx->caps_.sharedTextureIOSurface) {
        features.push_back(wgpu::FeatureName::SharedTextureMemoryIOSurface);
        features.push_back(wgpu::FeatureName::SharedFenceMTLSharedEvent);
    }
    wgpu::DeviceDescriptor deviceDesc{};
    deviceDesc.label = desc.label.c_str();
    // AVGEN_DAWN_TOGGLES=a,b,...: Dawn device toggles to enable, for investigation only (e.g. dump_shaders, which
    // logs the MSL each pipeline compiles at debug level). Unset, only the always-disabled toggles below apply.
    std::vector<std::string> toggleNames;
    std::vector<const char*> toggles;
    wgpu::DawnTogglesDescriptor togglesDesc{};
    // ADR-1600: Dawn quantises timestamp queries to 2^16 ns by default (`timestamp_quantization`, a browser
    // anti-fingerprinting measure), which put every pass time on a 65.5 us grid and made any pass under one
    // quantum read 0 or 0.066 ms. A native application has nothing to hide from itself, so it is always off.
    static constexpr const char* kDisabledToggles[] = {"timestamp_quantization"};
    togglesDesc.disabledToggleCount = std::size(kDisabledToggles);
    togglesDesc.disabledToggles = kDisabledToggles;
    deviceDesc.nextInChain = &togglesDesc;
    if (const char* env = std::getenv("AVGEN_DAWN_TOGGLES"); env != nullptr && env[0] != '\0') {
        std::string list = env;
        std::size_t start = 0;
        while (start <= list.size()) {
            const std::size_t comma = std::min(list.find(',', start), list.size());
            if (comma > start) {
                toggleNames.push_back(list.substr(start, comma - start));
            }
            start = comma + 1;
        }
        for (const std::string& t : toggleNames) {
            toggles.push_back(t.c_str());
        }
        togglesDesc.enabledToggleCount = toggles.size();
        togglesDesc.enabledToggles = toggles.data();
        log::info("Dawn toggles enabled from AVGEN_DAWN_TOGGLES: {}", list);
    }
    // ADR-1811: Dawn's persistent blob cache, so a new build does not start its shader warm-up from nothing.
    wgpu::DawnCacheDeviceDescriptor cacheDesc{};
    std::string cacheIsolation;
    if (!desc.pipelineCacheDir.empty() && ctx->caps_.backendName != std::string("Null")) {
        const std::string adapterKey = toString(info.vendor) + " " + toString(info.architecture) + " " +
                                       toString(info.device) + " " + toString(info.description) + " " +
                                       ctx->caps_.backendName;
        const auto dir = desc.pipelineCacheDir /
                         BlobCache::directoryKey(AVGEN_DAWN_COMMIT, ctx->caps_.adapterName, osBuild());
        ctx->blobCache_ = std::make_unique<BlobCache>(dir);
        cacheIsolation = adapterKey;
        cacheDesc.isolationKey = wgpu::StringView(cacheIsolation.data(), cacheIsolation.size());
        // The C++ wrapper's Set*Callback helpers do not compile for these two callbacks in this Dawn pin (no
        // CArgConverter for them), so the C fields are filled through the wrapper's own layout-identical view of
        // itself (Dawn static_asserts the layouts match). The cache travels as userdata; it outlives the device.
        auto& c = const_cast<WGPUDawnCacheDeviceDescriptor&>(static_cast<const WGPUDawnCacheDeviceDescriptor&>(cacheDesc));
        c.dawnLoadCacheDataCallbackInfo.callback = [](size_t keySize, const uint8_t* key, size_t valueSize,
                                                      uint8_t* value, void* self, void*) -> size_t {
            return static_cast<BlobCache*>(self)->load(key, keySize, value, valueSize);
        };
        c.dawnLoadCacheDataCallbackInfo.userdata1 = ctx->blobCache_.get();
        c.dawnStoreCacheDataCallbackInfo.callback = [](size_t keySize, const uint8_t* key, size_t valueSize,
                                                       const uint8_t* value, void* self, void*) {
            static_cast<BlobCache*>(self)->store(key, keySize, value, valueSize);
        };
        c.dawnStoreCacheDataCallbackInfo.userdata1 = ctx->blobCache_.get();
        togglesDesc.nextInChain = &cacheDesc;
        log::info("pipeline cache: {}", dir.string());
    }
    deviceDesc.requiredFeatureCount = features.size();
    deviceDesc.requiredFeatures = features.data();
    deviceDesc.requiredLimits = &adapterLimits;
    // Repeatable callbacks must be capture-less; the context pointer travels as userdata. The
    // Context lives on the heap behind the unique_ptr, so its address is stable.
    Context* raw = ctx.get();
    deviceDesc.SetUncapturedErrorCallback(
        [](const wgpu::Device&, wgpu::ErrorType type, wgpu::StringView message, Context* self) {
            self->onError(type, message);
        },
        raw);
    deviceDesc.SetDeviceLostCallback(
        wgpu::CallbackMode::AllowSpontaneous,
        [](const wgpu::Device&, wgpu::DeviceLostReason reason, wgpu::StringView message, Context* self) {
            if (reason != wgpu::DeviceLostReason::Destroyed) {
                self->deviceLost_ = true;
                log::error("GPU device lost: {}", toString(message));
            }
        },
        raw);

    std::string deviceError;
    auto deviceFuture = ctx->adapter_.RequestDevice(
        &deviceDesc, wgpu::CallbackMode::WaitAnyOnly,
        [&](wgpu::RequestDeviceStatus status, wgpu::Device device, wgpu::StringView message) {
            if (status == wgpu::RequestDeviceStatus::Success) {
                ctx->device_ = std::move(device);
            } else {
                deviceError = toString(message);
            }
        });
    if (ctx->instance_.WaitAny(deviceFuture, 5'000'000'000ull) != wgpu::WaitStatus::Success || !ctx->device_) {
        return fail("failed to create GPU device: {}", deviceError.empty() ? "timeout" : deviceError);
    }
    ctx->queue_ = ctx->device_.GetQueue();
    ctx->device_.GetLimits(&ctx->caps_.limits);
    ctx->caps_.limits.nextInChain = nullptr;

    ctx->device_.SetLoggingCallback([](wgpu::LoggingType type, wgpu::StringView message) {
        const auto text = toString(message);
        switch (type) {
        case wgpu::LoggingType::Error: log::error("[wgpu] {}", text); break;
        case wgpu::LoggingType::Warning: log::warn("[wgpu] {}", text); break;
        default: log::debug("[wgpu] {}", text); break;
        }
    });

    // ---- primary surface format ----
    if (rawSurface) {
        ctx->primarySurface_ = std::unique_ptr<Surface>(new Surface(*ctx, std::move(rawSurface)));
        if (auto r = ctx->primarySurface_->chooseFormat(); !r) {
            return std::unexpected(r.error());
        }
    }

    ctx->domain_ = ctx->primarySurface_ ? WorkDomain::Window : WorkDomain::Render; // ADR-3274
    log::info("GPU: {} ({}, {}) via {}; timestamps={}; sharedTextures={}; maxColorAttachments={}, maxBufferSize={} MB",
              ctx->caps_.adapterName, ctx->caps_.vendor, ctx->caps_.adapterType, ctx->caps_.backendName,
              ctx->caps_.timestampQuery, ctx->caps_.sharedTextureIOSurface, ctx->caps_.limits.maxColorAttachments,
              ctx->caps_.limits.maxBufferSize / (1024 * 1024));
    return ctx;
}

void Context::onError(wgpu::ErrorType type, wgpu::StringView message) {
    ++errors_.total;
    lastError_ = toString(message);
    log::error("[wgpu {}] {}", errorTypeName(type), lastError_);
}

wgpu::TextureFormat Context::surfaceFormat() const {
    return primarySurface_ ? primarySurface_->format() : wgpu::TextureFormat::Undefined;
}

std::uint32_t Context::surfaceWidth() const { return primarySurface_ ? primarySurface_->width() : 0; }

std::uint32_t Context::surfaceHeight() const { return primarySurface_ ? primarySurface_->height() : 0; }

void Context::configureSurface(std::uint32_t width, std::uint32_t height) {
    if (primarySurface_) {
        primarySurface_->configure(width, height);
    }
}

Result<wgpu::TextureView> Context::acquireSurfaceView() {
    if (!primarySurface_) {
        return fail("no configured surface");
    }
    return primarySurface_->acquire();
}

void Context::present() {
    if (primarySurface_) {
        primarySurface_->present();
    }
}

void Context::processEvents() { instance_.ProcessEvents(); }

bool Context::waitFor(wgpu::Future future, std::uint64_t timeoutNs) {
    return instance_.WaitAny(future, timeoutNs) == wgpu::WaitStatus::Success;
}

namespace {
constexpr std::uint64_t kStampSlots = 256;
} // namespace

std::uint64_t Context::encodeExecutionStamp(wgpu::CommandEncoder& encoder, const wgpu::Buffer& dst,
                                            std::uint64_t dstOffset) {
    if (!stampSource_) {
        wgpu::BufferDescriptor bd{};
        bd.label = "execution-stamps";
        bd.size = kStampSlots * kExecutionStampBytes;
        bd.usage = wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst;
        stampSource_ = device_.CreateBuffer(&bd);
    }
    // Never 0: a fresh MapRead buffer reads 0, and an unrun copy must not be able to match.
    const std::uint64_t token = 0xA5C0'0000'0000'0000ull | ++nextStamp_;
    const std::uint64_t slot = (nextStamp_ % kStampSlots) * kExecutionStampBytes;
    // The write is on the queue timeline before this encoder's submission, so the copy reads this token.
    queue_.WriteBuffer(stampSource_, slot, &token, sizeof token);
    encoder.CopyBufferToBuffer(stampSource_, slot, dst, dstOffset, kExecutionStampBytes);
    return token;
}

void Context::reportNotExecuted(std::string_view what) {
    ++errors_.total;
    const bool first = !underPressure();
    if (domain_ == WorkDomain::Window) {
        ++errors_.windowAborts;
    } else {
        ++renderAborts_;
    }
    lastError_ = fmt::format(
        "{}: the GPU did not run the commands (a GPU hang or a watchdog abort: macOS discards the command buffer, and "
        "after a second one ignores the process's later submissions; Console shows kIOGPUCommandBufferCallbackErrorHang "
        "or ...Timeout)",
        what);
    log::error("[gpu] {}", lastError_);
    if (first) {
        log::warn("[gpu] from here on this process cuts its GPU work into smaller pieces");
    }
}

void Context::reportWindowFrameNotExecuted(std::string_view what) {
    const WorkScope scope(*this, WorkDomain::Window);
    reportNotExecuted(what);
}

namespace {
constexpr std::uint64_t kPieceTimeoutNs = 60'000'000'000ull; // far past where macOS itself stops a buffer
} // namespace

Context::CheckedRun Context::runChecked(wgpu::CommandEncoder& encoder, std::string_view label) {
    if (!pieceStamp_) {
        wgpu::BufferDescriptor bd{};
        bd.label = "piece-stamp";
        bd.size = kExecutionStampBytes;
        bd.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst;
        pieceStamp_ = device_.CreateBuffer(&bd);
    }
    CheckedRun run;
    const std::uint64_t token = encodeExecutionStamp(encoder, pieceStamp_, 0);
    wgpu::CommandBuffer commands = encoder.Finish();
    const auto began = std::chrono::steady_clock::now();
    queue_.Submit(1, &commands);
    ++submissions_;
    bool mapped = false;
    const wgpu::Future future =
        pieceStamp_.MapAsync(wgpu::MapMode::Read, 0, kExecutionStampBytes, wgpu::CallbackMode::WaitAnyOnly,
                             [&mapped](wgpu::MapAsyncStatus status, wgpu::StringView) {
                                 mapped = status == wgpu::MapAsyncStatus::Success;
                             });
    const bool ended = waitFor(future, kPieceTimeoutNs);
    run.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    if (ended && mapped) {
        std::uint64_t landed = 0;
        if (const void* data = pieceStamp_.GetConstMappedRange(0, kExecutionStampBytes); data != nullptr) {
            std::memcpy(&landed, data, sizeof landed);
        }
        run.ran = landed == token;
    }
    if (ended) {
        pieceStamp_.Unmap();
    } else {
        pieceStamp_.Destroy(); // the pending map completes as aborted, here, while `mapped` is still in scope
        (void)waitFor(future, 1'000'000'000ull);
        pieceStamp_ = nullptr;
    }
    if (losePiece_ && losePiece_(label)) {
        run.ran = false;
    }
    if (!run.ran) {
        reportNotExecuted(fmt::format("{}, after {:.0f} ms", label, run.ms));
    }
    if (pieceHook_ && domain_ == WorkDomain::Render) {
        const auto now = std::chrono::steady_clock::now();
        if (now - pieceHookAt_ >= std::chrono::milliseconds(30)) {
            pieceHookAt_ = now;
            pieceHook_();
        }
    }
    return run;
}

bool Context::stillRuns() {
    if (deviceLost_) {
        return false;
    }
    wgpu::BufferDescriptor bd{};
    bd.label = "still-runs";
    bd.size = kExecutionStampBytes;
    bd.usage = wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst;
    wgpu::Buffer dst = device_.CreateBuffer(&bd);
    wgpu::CommandEncoder encoder = device_.CreateCommandEncoder();
    const std::uint64_t token = encodeExecutionStamp(encoder, dst, 0);
    wgpu::CommandBuffer commands = encoder.Finish();
    queue_.Submit(1, &commands);
    waitForQueue();
    auto landed = readBuffer(*this, dst, 0, kExecutionStampBytes);
    std::uint64_t value = 0;
    if (landed && landed->size() >= sizeof value) {
        std::memcpy(&value, landed->data(), sizeof value);
    }
    return value == token;
}

wgpu::CommandBuffer Context::finishStamped(wgpu::CommandEncoder& encoder, std::string_view label) {
    static const bool off = std::getenv("AVGEN_NO_LEDGER") != nullptr; // the measurement arm: what the frames were before
    if (off) {
        return encoder.Finish();
    }
    std::lock_guard lock(ledgerMutex_);
    Ledger& led = ledger();
    if (led.next >= kLedgerSlots) {
        ++ledgerUnverified_; // never in practice: a frame is a dozen buffers and a claim empties the ledger
        return encoder.Finish();
    }
    if (!led.buffer) {
        wgpu::BufferDescriptor bd{};
        bd.label = "execution-ledger";
        bd.size = static_cast<std::uint64_t>(kLedgerSlots) * kExecutionStampBytes;
        bd.usage = wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst;
        led.buffer = device_.CreateBuffer(&bd);
    }
    const std::uint64_t token =
        encodeExecutionStamp(encoder, led.buffer, static_cast<std::uint64_t>(led.next) * kExecutionStampBytes);
    led.tokens.push_back(token);
    led.labels.emplace_back(label);
    ++led.next;
    return encoder.Finish();
}

Context::LedgerClaim Context::claimLedger(wgpu::CommandEncoder& encoder, const wgpu::Buffer& dst,
                                          std::uint64_t dstOffset) {
    std::lock_guard lock(ledgerMutex_);
    Ledger& led = ledger();
    LedgerClaim claim;
    const std::uint32_t outstanding = led.next - led.claimed;
    const std::uint32_t n = std::min(outstanding, kLedgerClaimMax);
    if (n == 0) {
        return claim;
    }
    // The stamps were written by earlier buffers of this queue, which run before the one this copy is in.
    encoder.CopyBufferToBuffer(led.buffer, static_cast<std::uint64_t>(led.claimed) * kExecutionStampBytes, dst, dstOffset,
                               static_cast<std::uint64_t>(n) * kExecutionStampBytes);
    claim.tokens.assign(led.tokens.begin() + led.claimed, led.tokens.begin() + led.claimed + n);
    claim.labels.assign(led.labels.begin() + led.claimed, led.labels.begin() + led.claimed + n);
    led.claimed += n;
    if (led.claimed == led.next) { // all claimed: the slots are free again (queue order protects the copy above)
        led.claimed = led.next = 0;
        led.tokens.clear();
        led.labels.clear();
    }
    return claim;
}

std::string Context::checkLedger(const LedgerClaim& claim, const std::uint8_t* landed) {
    std::string missing;
    for (std::size_t i = 0; i < claim.tokens.size(); ++i) {
        std::uint64_t value = 0;
        std::memcpy(&value, landed + i * kExecutionStampBytes, sizeof value);
        if (value != claim.tokens[i]) {
            missing += (missing.empty() ? "" : ", ") + claim.labels[i];
        }
    }
    return missing;
}

std::string Context::verifyLedgerNow() {
    wgpu::BufferDescriptor bd{};
    bd.label = "execution-ledger-check";
    bd.size = kLedgerClaimBytes;
    bd.usage = wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst;
    wgpu::Buffer scratch = device_.CreateBuffer(&bd);
    wgpu::CommandEncoder encoder = device_.CreateCommandEncoder();
    LedgerClaim claim = claimLedger(encoder, scratch, 0);
    if (claim.tokens.empty()) {
        return {};
    }
    wgpu::CommandBuffer commands = encoder.Finish();
    queue_.Submit(1, &commands);
    waitForQueue();
    auto landed = readBuffer(*this, scratch, 0, claim.tokens.size() * kExecutionStampBytes);
    if (!landed) {
        return "ledger read-back failed: " + landed.error().message;
    }
    return checkLedger(claim, landed->data());
}

void Context::submit(wgpu::CommandBuffer& commands) {
    static const bool waitEach = std::getenv("AVGEN_SUBMIT_WAIT") != nullptr;
    // ADR-2700, a diagnostic: wait for every buffer and read ITS stamp straight away, so the first buffer the GPU
    // discards is named with how long it ran (a later check only sees that something did not run, and after one discard
    // macOS ignores everything behind it).
    static const bool eager = std::getenv("AVGEN_LEDGER_EAGER") != nullptr;
    const auto began = std::chrono::steady_clock::now();
    queue_.Submit(1, &commands);
    ++submissions_;
    if (eager) {
        waitForQueue();
        std::string label;
        std::uint64_t token = 0, slot = 0;
        {
            std::lock_guard lock(ledgerMutex_);
            const Ledger& led = ledger();
            if (!led.tokens.empty() && led.next > 0) {
                label = led.labels.back();
                token = led.tokens.back();
                slot = led.next - 1;
            }
        }
        if (token != 0) {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
            auto landed = readBuffer(*this, ledger().buffer, slot * kExecutionStampBytes, kExecutionStampBytes);
            std::uint64_t value = 0;
            if (landed) {
                std::memcpy(&value, landed->data(), sizeof value);
            }
            if (value != token) {
                log::error("[ledger] buffer '{}' did NOT run ({:.0f} ms from submit to drain)", label, ms);
            } else if (ms > 400.0) {
                log::warn("[ledger] buffer '{}' ran, {:.0f} ms from submit to drain", label, ms);
            }
        }
    } else if (waitEach) {
        waitForQueue();
    }
}

void Context::waitForQueue() {
    auto future = queue_.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
                                             [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {});
    waitFor(future);
}

} // namespace avgen::gpu
