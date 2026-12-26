#include "platform/power.hpp"

#include "core/log.hpp"

#include <SDL3/SDL.h>

#import <Foundation/Foundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

namespace avgen::platform {
namespace {

class MacPowerHost final : public PowerHost {
public:
    ~MacPowerHost() override { keepSystemAwake(false); }

    void blockScreenSaver(bool block) override {
        if (!(block ? SDL_DisableScreenSaver() : SDL_EnableScreenSaver())) {
            log::warn("power: the screen saver could not be {}: {}", block ? "blocked" : "allowed", SDL_GetError());
        }
    }

    void personActive() override {
        // One id, kept: macOS renews the same declaration.
        IOPMAssertionDeclareUserActivity(CFSTR("AV Gen: MIDI is being played"), kIOPMUserActiveLocal, &person_);
    }

    void keepSystemAwake(bool keep) override {
        if (keep && activity_ == nil) {
            activity_ = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiated
                                                                     reason:@"AV Gen is working"];
        } else if (!keep && activity_ != nil) {
            [NSProcessInfo.processInfo endActivity:activity_];
            activity_ = nil;
        }
    }

private:
    IOPMAssertionID person_ = kIOPMNullAssertionID;
    id<NSObject> activity_ = nil;
};

} // namespace

std::unique_ptr<PowerHost> makePowerHost() { return std::make_unique<MacPowerHost>(); }

} // namespace avgen::platform
