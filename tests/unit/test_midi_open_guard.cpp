// The unit and integration tests leave this computer's MIDI alone. A case that runs without the GPU lock runs
// while somebody may be playing: it must not open their devices, or publish a source their apps can see. The
// listener below refuses both, and fails the case that tried, unless that case is tagged [needs-lock].
// inject() is the way to feed MIDI to an ordinary case: it opens nothing.

#include "control/midi_backend.hpp"

#include <catch2/catch_test_case_info.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#include <string>

namespace {

bool gCaseMayUseMidi = false;
int* gExpectedRefusals = nullptr; // set by the guard's own test, which counts refusals instead of failing

std::string refuseRealMidi(const std::string& what) {
    if (gCaseMayUseMidi) {
        return {};
    }
    const std::string why = "a test tried to open real MIDI (" + what +
                            "). Feed it with inject(), or set the control map's midiEnabled to false before turning "
                            "live control on; a case that needs the system's MIDI is tagged [needs-lock].";
    if (gExpectedRefusals != nullptr) {
        ++*gExpectedRefusals;
    } else {
        FAIL_CHECK(why);
    }
    return why;
}

class MidiOpenListener : public Catch::EventListenerBase {
public:
    using Catch::EventListenerBase::EventListenerBase;

    void testRunStarting(const Catch::TestRunInfo&) override {
        avgen::control::detail::setMidiOpenGuard(&refuseRealMidi);
    }
    void testCaseStarting(const Catch::TestCaseInfo& info) override {
        gCaseMayUseMidi = false;
        for (const Catch::Tag& tag : info.tags) {
            gCaseMayUseMidi = gCaseMayUseMidi || tag.original == Catch::StringRef("needs-lock");
        }
    }
    void testCaseEnded(const Catch::TestCaseStats&) override { gCaseMayUseMidi = false; }
};

} // namespace

CATCH_REGISTER_LISTENER(MidiOpenListener)

TEST_CASE("A case without the lock cannot open a real MIDI input or publish a source", "[control][midi]") {
    if (!avgen::control::hasMidiBackend()) {
        SKIP("no MIDI backend on this platform");
    }
    int refusals = 0;
    gExpectedRefusals = &refusals;
    avgen::control::MidiInput input;
    const auto opened = input.open("*");
    avgen::control::MidiVirtualSource source;
    const auto published = source.open("avgen-test-refused");
    gExpectedRefusals = nullptr;
    CHECK(refusals == 2);
    CHECK_FALSE(opened.has_value());
    CHECK_FALSE(input.isOpen());
    CHECK(input.connectedSources().empty());
    CHECK_FALSE(published.has_value());
    CHECK_FALSE(source.isOpen());
}
