#include "platform/system_quit.hpp"

#include <SDL3/SDL.h>

#import <Carbon/Carbon.h>
#import <Foundation/Foundation.h>

#include <atomic>

namespace avgen::platform {
namespace {

std::atomic<bool> g_systemQuit{false};

// macOS puts the reason on the quit event of a log-out, restart or shut-down, and on no other (Apple QA1340).
bool currentEventIsSystemQuit() {
    @autoreleasepool {
        NSAppleEventDescriptor* event = [[NSAppleEventManager sharedAppleEventManager] currentAppleEvent];
        switch ([[event attributeDescriptorForKeyword:kAEQuitReason] enumCodeValue]) {
        case kAELogOut:
        case kAEReallyLogOut:
        case kAEShowRestartDialog:
        case kAEShowShutdownDialog:
        case kAERestart:
        case kAEShutDown:
        case kAEQuitAll:
            return true;
        default:
            return false;
        }
    }
}

// Runs where the event is raised, inside the Apple event's handler: by the time it is polled the reason is gone.
bool watch(void* /*user*/, SDL_Event* event) {
    if (event->type == SDL_EVENT_QUIT && currentEventIsSystemQuit()) {
        g_systemQuit.store(true);
    }
    return true;
}

} // namespace

void watchSystemQuit() {
    SDL_RemoveEventWatch(watch, nullptr); // once, however often asked
    if (!SDL_AddEventWatch(watch, nullptr)) {
        g_systemQuit.store(false);
    }
}

bool takeSystemQuit() { return g_systemQuit.exchange(false); }

} // namespace avgen::platform
