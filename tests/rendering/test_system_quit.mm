// ADR-3455: a quit that is macOS logging out, restarting or shutting down is told apart from the person's own. A real
// quit Apple event is dispatched here, carrying the reason macOS puts on it; its handler raises SDL_EVENT_QUIT, as
// SDL's terminate: does.

#include "platform/system_quit.hpp"

#include <catch2/catch_test_macros.hpp>

#include <SDL3/SDL.h>

#import <Carbon/Carbon.h>
#import <Foundation/Foundation.h>

@interface AvgenQuitProbe : NSObject
- (void)quit:(NSAppleEventDescriptor*)event reply:(NSAppleEventDescriptor*)reply;
@end

@implementation AvgenQuitProbe
- (void)quit:(NSAppleEventDescriptor*)event reply:(NSAppleEventDescriptor*)reply {
    (void)event;
    (void)reply;
    SDL_Event quit{};
    quit.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&quit);
}
@end

namespace {

// `reason` 0: a quit with none, as Cmd-Q and the Dock send.
void deliverQuit(OSType reason) {
    NSAppleEventDescriptor* event = [NSAppleEventDescriptor appleEventWithEventClass:kCoreEventClass
                                                                             eventID:kAEQuitApplication
                                                                    targetDescriptor:nil
                                                                            returnID:kAutoGenerateReturnID
                                                                       transactionID:kAnyTransactionID];
    if (reason != 0) {
        [event setAttributeDescriptor:[NSAppleEventDescriptor descriptorWithEnumCode:reason] forKeyword:kAEQuitReason];
    }
    AppleEvent reply{typeNull, nullptr};
    [[NSAppleEventManager sharedAppleEventManager] dispatchRawAppleEvent:[event aeDesc]
                                                            withRawReply:&reply
                                                           handlerRefCon:static_cast<SRefCon>(&reply)];
}

} // namespace

TEST_CASE("Quit: macOS logging out, restarting or shutting down is known for what it is", "[ui][quit][real-input]") {
    REQUIRE(SDL_InitSubSystem(SDL_INIT_EVENTS));
    avgen::platform::watchSystemQuit();
    AvgenQuitProbe* probe = [[AvgenQuitProbe alloc] init];
    [[NSAppleEventManager sharedAppleEventManager] setEventHandler:probe
                                                       andSelector:@selector(quit:reply:)
                                                     forEventClass:kCoreEventClass
                                                        andEventID:kAEQuitApplication];
    (void)avgen::platform::takeSystemQuit();
    deliverQuit(0);
    CHECK_FALSE(avgen::platform::takeSystemQuit());
    for (const OSType reason : {OSType{kAELogOut}, OSType{kAEReallyLogOut}, OSType{kAEShowRestartDialog},
                                OSType{kAEShowShutdownDialog}, OSType{kAERestart}, OSType{kAEShutDown},
                                OSType{kAEQuitAll}}) {
        INFO("reason " << reason);
        deliverQuit(reason);
        CHECK(avgen::platform::takeSystemQuit());
        CHECK_FALSE(avgen::platform::takeSystemQuit()); // once
    }
    [[NSAppleEventManager sharedAppleEventManager] removeEventHandlerForEventClass:kCoreEventClass
                                                                       andEventID:kAEQuitApplication];
    SDL_FlushEvent(SDL_EVENT_QUIT);
    SDL_QuitSubSystem(SDL_INIT_EVENTS);
}
