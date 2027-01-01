#include "platform/opening_layer.hpp"

#include "core/log.hpp"
#include "core/opening_art.hpp"

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <chrono>
#include <cstring>
#include <optional>
#include <thread>

namespace avgen::platform {

namespace {

constexpr double kNever = std::numeric_limits<double>::infinity();
constexpr std::size_t kInFlight = 3; // one on the display, two on their way

// What the main thread, the drawing thread and the display's handlers share; the last of them to let go frees it.
struct Shared {
    std::mutex mutex;
    std::condition_variable wake;
    bool stop = false;
    bool ended = false; // the thread is out
    std::uint32_t width = 0, height = 0;
    double logoGoesAt = kNever;
    double sceneComesAt = kNever;
    OpeningLayer::Counts counts;
    // The newest picture the display has reported: which, and when it was seen.
    std::uint64_t seen = 0;
    double seenAt = 0.0;
};

void runInRealTime(double periodMs) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    const auto ticks = [&](double ms) { return static_cast<std::uint32_t>(ms * 1e6 * base.denom / base.numer); };
    thread_time_constraint_policy_data_t policy{};
    policy.period = ticks(periodMs);
    policy.computation = ticks(OpeningLayer::kMostWorkMs);
    policy.constraint = ticks(std::max(OpeningLayer::kMostWorkMs, periodMs * 0.85));
    policy.preemptible = 1;
    const thread_port_t self = mach_thread_self();
    if (thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&policy),
                          THREAD_TIME_CONSTRAINT_POLICY_COUNT) != KERN_SUCCESS) {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        log::info("the projection's opening runs without real time");
    }
    mach_port_deallocate(mach_task_self(), self);
}

// The thread: one picture after another until told to stop.
class Painter {
public:
    Painter(std::shared_ptr<Shared> shared, CAMetalLayer* layer, id<MTLDevice> device, bool logo, double beganAt,
            double period)
        : shared_(std::move(shared)), layer_(layer), device_(device), queue_([device newCommandQueue]), logo_(logo),
          beganAt_(beganAt), period_(period) {}

    void run() {
        pthread_setname_np("projection opening");
        runInRealTime(period_ * 1000.0);
        double next = CACurrentMediaTime();
        for (;;) {
            {
                std::unique_lock lock(shared_->mutex);
                const double wait = next - CACurrentMediaTime();
                if (wait > 0.0) {
                    shared_->wake.wait_for(lock, std::chrono::duration<double>(wait), [&] { return shared_->stop; });
                }
                if (shared_->stop) {
                    return;
                }
                width_ = shared_->width;
                height_ = shared_->height;
                logoGoesAt_ = shared_->logoGoesAt;
                sceneComesAt_ = shared_->sceneComesAt;
            }
            @autoreleasepool {
                paint();
            }
            // The display's own pace holds the thread back (nextDrawable waits for one to come free); this only keeps
            // a display that does not from being flooded.
            next = std::max(next + period_ * every_ * 0.5, CACurrentMediaTime());
        }
    }

private:
    void prepare() {
        if (width_ == builtWidth_ && height_ == builtHeight_) {
            return;
        }
        builtWidth_ = width_;
        builtHeight_ = height_;
        // Above 5K a block is drawn at half its size and shown twice as large, hard-edged: the same whole blocks.
        const std::uint32_t half = width_ > 5120 || height_ > 2880 ? 2 : 1;
        drawnWidth_ = std::max(1u, width_ / half);
        drawnHeight_ = std::max(1u, height_ / half);
        layer_.drawableSize = CGSizeMake(drawnWidth_, drawnHeight_);
        art_.emplace(static_cast<int>(drawnWidth_), static_cast<int>(drawnHeight_));
        const NSUInteger bytes = std::max<NSUInteger>(
            4, static_cast<NSUInteger>(art_->box().width) * static_cast<NSUInteger>(art_->box().height) * 4);
        for (__strong id<MTLBuffer>& b : buffers_) {
            b = [device_ newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            std::memset(b.contents, 0, bytes); // the system's first touch of the memory is not paid mid-show
        }
    }

    // When the picture about to be drawn will be seen: counted on from the last the display reported.
    double seenNext() {
        std::uint64_t seen = 0;
        double at = 0.0;
        {
            const std::lock_guard lock(shared_->mutex);
            seen = shared_->seen;
            at = shared_->seenAt;
        }
        const double now = CACurrentMediaTime();
        double when = seen > 0 ? at + static_cast<double>(number_ + 1 - seen) * period_ * every_ : now + 2.0 * period_;
        if (when < now || when > now + 8.0 * period_ * every_) {
            when = now + 2.0 * period_; // the display fell behind, or says nothing
        }
        return last_ = std::max(when, last_);
    }

    void paint() {
        if (width_ == 0 || height_ == 0) {
            usleep(2000);
            return;
        }
        prepare();
        id<CAMetalDrawable> drawable = [layer_ nextDrawable];
        if (drawable == nil || drawable.texture.width != drawnWidth_ || drawable.texture.height != drawnHeight_) {
            return; // covered, or a picture of the size before
        }
        const double when = seenNext();
        const double shown = core::openingSceneShown(when - sceneComesAt_);
        const double keep = logo_ ? core::openingLogoKeep(when - logoGoesAt_) : 0.0;
        const core::OpeningArt::Box& box = art_->box();
        const bool art = keep > 0.0 && box.width > 0;
        id<MTLBuffer> buffer = buffers_[number_ % buffers_.size()];
        const double before = CACurrentMediaTime();
        if (art) {
            auto* pixels = static_cast<std::uint32_t*>(buffer.contents);
            art_->draw(when - beganAt_, keep, pixels, box.width);
            if (shown > 0.0) { // the layer's alpha is what it hides of the scene
                const auto alpha = static_cast<std::uint32_t>(std::lround((1.0 - shown) * 255.0)) << 24;
                const std::size_t n = static_cast<std::size_t>(box.width) * static_cast<std::size_t>(box.height);
                for (std::size_t i = 0; i < n; ++i) {
                    pixels[i] = (pixels[i] & 0xffffffu) | alpha;
                }
            }
        }
        pace((CACurrentMediaTime() - before) * 1000.0);

        id<MTLCommandBuffer> commands = [queue_ commandBuffer];
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0 - shown);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
        if (art) {
            id<MTLBlitCommandEncoder> copy = [commands blitCommandEncoder];
            [copy copyFromBuffer:buffer
                       sourceOffset:0
                  sourceBytesPerRow:static_cast<NSUInteger>(box.width) * 4
                sourceBytesPerImage:static_cast<NSUInteger>(box.width) * static_cast<NSUInteger>(box.height) * 4
                         sourceSize:MTLSizeMake(static_cast<NSUInteger>(box.width), static_cast<NSUInteger>(box.height), 1)
                          toTexture:drawable.texture
                   destinationSlice:0
                   destinationLevel:0
                  destinationOrigin:MTLOriginMake(static_cast<NSUInteger>(box.x), static_cast<NSUInteger>(box.y), 0)];
            [copy endEncoding];
        }
        const std::uint64_t number = ++number_;
        const double due = period_ * every_;
        const std::shared_ptr<Shared> shared = shared_; // the handler may outlive this thread
        [drawable addPresentedHandler:^(id<MTLDrawable> picture) {
            const double at = picture.presentedTime;
            if (at <= 0.0) {
                return; // never shown
            }
            const std::lock_guard lock(shared->mutex);
            if (shared->seen != 0 && number > shared->seen) {
                const double gap = at - shared->seenAt;
                shared->counts.longestGapMs = std::max(shared->counts.longestGapMs, gap * 1000.0);
                shared->counts.late += gap > due * 1.5 ? 1 : 0;
            }
            shared->seen = number;
            shared->seenAt = at;
        }];
        [commands presentDrawable:drawable afterMinimumDuration:due * 0.98];
        [commands commit];
    }

    // The machine cannot draw this in the time allowed: every second picture, from then on.
    void pace(double ms) {
        slow_ = ms > OpeningLayer::kMostWorkMs ? slow_ + 1 : 0;
        if (slow_ >= 5 && every_ == 1) {
            every_ = 2;
            log::info("projection opening: {:.1f} ms a picture, every second one from here", ms);
        }
        const std::lock_guard lock(shared_->mutex);
        ++shared_->counts.drawn;
        shared_->counts.longestDrawMs = std::max(shared_->counts.longestDrawMs, ms);
    }

    std::shared_ptr<Shared> shared_;
    CAMetalLayer* layer_;
    id<MTLDevice> device_;
    id<MTLCommandQueue> queue_;
    bool logo_;
    double beganAt_;
    double period_;
    int every_ = 1;
    int slow_ = 0;
    std::uint32_t width_ = 0, height_ = 0;
    std::uint32_t builtWidth_ = 0, builtHeight_ = 0;
    std::uint32_t drawnWidth_ = 0, drawnHeight_ = 0;
    double logoGoesAt_ = kNever, sceneComesAt_ = kNever;
    std::optional<core::OpeningArt> art_;
    std::array<id<MTLBuffer>, kInFlight + 1> buffers_;
    std::uint64_t number_ = 0;
    double last_ = 0.0;
};

} // namespace

struct OpeningLayer::Impl {
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
    CAMetalLayer* layer = nil;
};

double OpeningLayer::now() { return CACurrentMediaTime(); }

std::unique_ptr<OpeningLayer> OpeningLayer::create(void* metalLayer, bool logo, double beganAt) {
    @autoreleasepool {
        CAMetalLayer* under = (__bridge CAMetalLayer*)metalLayer;
        id<MTLDevice> device = under != nil && under.device != nil ? under.device : MTLCreateSystemDefaultDevice();
        if (under == nil || device == nil) {
            return nullptr;
        }
        auto impl = std::make_unique<Impl>();
        CAMetalLayer* layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO; // the logo is copied in
        layer.maximumDrawableCount = kInFlight;
        layer.opaque = NO;
        layer.colorspace = under.colorspace;
        layer.contentsScale = under.contentsScale;
        layer.magnificationFilter = kCAFilterNearest;
        layer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        layer.zPosition = 1.0;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        layer.frame = under.bounds;
        // Black until the first picture is there; `arrive` takes it away from under the pictures again.
        CGColorRef black = CGColorCreateSRGB(0.0, 0.0, 0.0, 1.0);
        layer.backgroundColor = black;
        CGColorRelease(black);
        [under addSublayer:layer];
        [CATransaction commit];

        // A picture takes a whole number of the display's refreshes, and there are at most sixty a second.
        double refresh = 60.0;
        if (id view = under.delegate; [view isKindOfClass:[NSView class]]) {
            NSView* of = view;
            refresh = static_cast<double>(of.window.screen.maximumFramesPerSecond);
        }
        refresh = refresh > 0.0 ? refresh : 60.0;
        const double period = std::max(1.0, std::ceil(refresh / 60.5)) / refresh;

        impl->layer = layer;
        Painter painter(impl->shared, layer, device, logo, beganAt, period);
        std::thread([painter = std::move(painter), shared = impl->shared]() mutable {
            painter.run();
            const std::lock_guard lock(shared->mutex);
            shared->ended = true;
            shared->wake.notify_all();
        }).detach();
        return std::unique_ptr<OpeningLayer>(new OpeningLayer(std::move(impl)));
    }
}

OpeningLayer::OpeningLayer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

OpeningLayer::~OpeningLayer() {
    @autoreleasepool {
        {
            std::unique_lock lock(impl_->shared->mutex);
            impl_->shared->stop = true;
            impl_->shared->wake.notify_all();
            // Out within a picture, as a rule. Not waited for longer: a covered window's next picture can take a second.
            impl_->shared->wake.wait_for(lock, std::chrono::milliseconds(20), [&] { return impl_->shared->ended; });
        }
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [impl_->layer removeFromSuperlayer];
        [CATransaction commit];
    }
}

void OpeningLayer::resize(std::uint32_t width, std::uint32_t height) {
    const std::lock_guard lock(impl_->shared->mutex);
    impl_->shared->width = width;
    impl_->shared->height = height;
}

void OpeningLayer::arrive(double logoGoesAt, double sceneComesAt) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    impl_->layer.backgroundColor = nil;
    [CATransaction commit];
    const std::lock_guard lock(impl_->shared->mutex);
    impl_->shared->logoGoesAt = logoGoesAt;
    impl_->shared->sceneComesAt = sceneComesAt;
}

OpeningLayer::Counts OpeningLayer::counts() const {
    const std::lock_guard lock(impl_->shared->mutex);
    return impl_->shared->counts;
}

} // namespace avgen::platform
