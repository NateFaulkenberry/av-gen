#include "platform/present_times.hpp"

#include "core/log.hpp"

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/runtime.h>

#include <functional>
#include <mutex>

namespace avgen::platform {

struct PresentTimes::State {
    static constexpr std::size_t kMost = 512;
    std::mutex mutex;
    std::vector<Shown> times;
    Counts counts;

    std::uint64_t give() {
        const std::lock_guard lock(mutex);
        return ++counts.given;
    }
    void push(std::uint64_t number, double seconds) {
        const std::lock_guard lock(mutex);
        ++counts.reported;
        counts.neverShown += seconds > 0.0 ? 0 : 1;
        if (times.size() >= kMost) {
            times.erase(times.begin());
        }
        times.push_back({number, seconds});
    }
};

} // namespace avgen::platform

namespace {
const char kStateKey = 0;
} // namespace

// Holds the shared state on the layer, so a handler that runs after the window has gone still has somewhere to write.
@interface AVGenPresentState : NSObject {
@public
    std::function<void(std::uint64_t, double)> push;
    std::function<std::uint64_t()> give;
}
@end
@implementation AVGenPresentState
@end

// The class a watched layer is given. It must add no storage: the object was allocated as a CAMetalLayer.
@interface AVGenWatchedMetalLayer : CAMetalLayer
@end
@implementation AVGenWatchedMetalLayer
- (id<CAMetalDrawable>)nextDrawable {
    id<CAMetalDrawable> drawable = [super nextDrawable];
    AVGenPresentState* state = objc_getAssociatedObject(self, &kStateKey);
    if (drawable != nil && state != nil) {
        const std::uint64_t number = state->give();
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            state->push(number, shown.presentedTime);
        }];
    }
    return drawable;
}
@end

namespace avgen::platform {

std::unique_ptr<PresentTimes> PresentTimes::watch(void* metalLayer) {
    CAMetalLayer* layer = (__bridge CAMetalLayer*)metalLayer;
    if (layer == nil || object_getClass(layer) != [CAMetalLayer class] ||
        class_getInstanceSize([AVGenWatchedMetalLayer class]) != class_getInstanceSize([CAMetalLayer class])) {
        log::info("this window's pictures cannot be timed on the display");
        return nullptr;
    }
    std::unique_ptr<PresentTimes> self(new PresentTimes());
    self->state_ = std::make_shared<State>();
    self->layer_ = metalLayer;
    AVGenPresentState* holder = [[AVGenPresentState alloc] init];
    holder->push = [state = self->state_](std::uint64_t number, double seconds) { state->push(number, seconds); };
    holder->give = [state = self->state_] { return state->give(); };
    objc_setAssociatedObject(layer, &kStateKey, holder, OBJC_ASSOCIATION_RETAIN);
    object_setClass(layer, [AVGenWatchedMetalLayer class]);
    return self;
}

PresentTimes::~PresentTimes() {
    if (layer_ != nullptr) {
        objc_setAssociatedObject((__bridge CAMetalLayer*)layer_, &kStateKey, nil, OBJC_ASSOCIATION_RETAIN);
    }
}

PresentTimes::Counts PresentTimes::counts() const {
    const std::lock_guard lock(state_->mutex);
    return state_->counts;
}

std::vector<PresentTimes::Shown> PresentTimes::take() {
    std::vector<Shown> out;
    const std::lock_guard lock(state_->mutex);
    out.swap(state_->times);
    return out;
}

} // namespace avgen::platform
