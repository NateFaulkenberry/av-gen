// ADR-3353: the screen saver is blocked only during a show; work keeps the system, not the display, awake.

#include "app/engine.hpp"
#include "control/midi.hpp"
#include "core/time.hpp"
#include "platform/power_policy.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

using namespace avgen;

namespace {

struct Recorder final : platform::PowerHost {
    std::vector<std::string> calls;
    void blockScreenSaver(bool block) override { calls.push_back(block ? "block" : "allow"); }
    void personActive() override { calls.push_back("person"); }
    void keepSystemAwake(bool keep) override { calls.push_back(keep ? "awake" : "rest"); }
};
using Calls = std::vector<std::string>;

} // namespace

TEST_CASE("The screen saver is blocked for a show and allowed again when it ends", "[power][adr3353]") {
    Recorder mac;
    platform::PowerPolicy policy(mac);
    policy.update({});
    CHECK(mac.calls.empty()); // Studio open and idle holds nothing
    policy.update({.show = true});
    policy.update({.show = true});
    CHECK(mac.calls == Calls{"block", "awake"});
    mac.calls.clear();
    policy.update({});
    CHECK(mac.calls == Calls{"allow", "rest"});
}

TEST_CASE("Work keeps the system awake and leaves the screen saver alone", "[power][adr3353]") {
    Recorder mac;
    platform::PowerPolicy policy(mac);
    policy.update({.working = true});
    CHECK(mac.calls == Calls{"awake"});
    mac.calls.clear();
    policy.update({});
    CHECK(mac.calls == Calls{"rest"});
}

TEST_CASE("Whatever is held is released when the app goes", "[power][adr3353]") {
    Recorder mac;
    {
        platform::PowerPolicy policy(mac);
        policy.update({.show = true, .working = true});
        mac.calls.clear();
    }
    CHECK(mac.calls == Calls{"allow", "rest"});
}

TEST_CASE("Playing counts as being there, at most every half minute", "[power][adr3353]") {
    Recorder mac;
    platform::PowerPolicy policy(mac);
    policy.update({.played = 1, .seconds = 100.0});
    policy.update({.played = 5, .seconds = 110.0});
    policy.update({.played = 5, .seconds = 200.0}); // nothing new was played
    CHECK(mac.calls == Calls{"person"});
    policy.update({.played = 6, .seconds = 201.0});
    CHECK(mac.calls == Calls{"person", "person"});
}

TEST_CASE("Only a device's playing is a person: not the clock, and not injected MIDI", "[power][adr3353]") {
    const control::MidiDeviceSlot keyboard{.id = "123456", .name = "Keys", .connected = true};
    const control::MidiDeviceSlot injected{.id = "inject:inject", .name = "inject", .connected = true};
    for (const auto kind : {control::MidiKind::NoteOn, control::MidiKind::NoteOff, control::MidiKind::ControlChange,
                            control::MidiKind::ChannelPressure, control::MidiKind::ProgramChange}) {
        CHECK(control::isPersonPlaying(keyboard, kind));
        CHECK_FALSE(control::isPersonPlaying(injected, kind));
    }
    CHECK_FALSE(control::isPersonPlaying(keyboard, control::MidiKind::Clock));
    CHECK_FALSE(control::isPersonPlaying(keyboard, control::MidiKind::Start));

    app::Engine engine(app::EngineMode::Live);
    auto map = engine.control().map();
    map.midiEnabled = false; // no device is opened
    map.oscEnabled = false;
    engine.control().setMap(map);
    engine.control().injectMidi(std::array<std::uint8_t, 3>{0x90, 60, 90});
    FixedStepClock clock(60.0);
    engine.update(engine.tick(clock));
    CHECK(engine.control().status().midi.messages > 0);
    CHECK(engine.control().personMessages() == 0);
}
