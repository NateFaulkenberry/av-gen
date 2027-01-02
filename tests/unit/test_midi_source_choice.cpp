// ADR-3419: the chosen MIDI device is switched off. The decision as a pure function, and the hub over a stand-in rack
// of devices: no port on this Mac is opened.

#include "audio/audio_file.hpp"
#include "support/temp_dir.hpp"
#include "app/control_hub.hpp"
#include "app/engine.hpp"
#include "control/midi_backend.hpp"
#include "control/midi_source_choice.hpp"
#include "core/time.hpp"
#include "support/fake_midi_backend.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <vector>

using namespace avgen;

namespace {

const std::string kKeys = "SE49 USB MIDI";
const std::string kPads = "Zildjian Pads";

struct Show {
    testsupport::FakeMidiRack rack; // before the engine: its hub closes the backend as it goes
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};

    Show(std::vector<std::string> present, const std::string& chosen, const char* strict = nullptr) {
        rack.present = std::move(present);
        engine.setLiveControl(false);
        REQUIRE(engine.applyProjectBlocks({{"sonic", {{"live", true}}}}).has_value());
        auto& hub = engine.control();
        hub.setMidiBackend(rack.factory());
        if (strict != nullptr) {
            hub.setStrictMidiFilter(strict);
        }
        hub.map().midiEnabled = true;
        hub.map().midiFilter = chosen;
        hub.setLiveMidi(true);
        frames();
    }
    app::ControlHub& hub() { return engine.control(); }
    void frames(int n = 3) {
        for (int i = 0; i < n; ++i) {
            engine.update(engine.tick(clock));
        }
    }
    [[nodiscard]] int held() { return engine.liveSonicStatus().held; }
    [[nodiscard]] std::vector<std::string> sources() { return hub().status().midiSources; }
};

} // namespace

TEST_CASE("Which MIDI sources to listen to, for a chosen name", "[control][midi][adr3419]") {
    using control::chooseMidiSources;
    CHECK(chooseMidiSources("*", {}).listenTo == "*");
    CHECK_FALSE(chooseMidiSources("", {kKeys}).chosenAbsent);
    CHECK(chooseMidiSources(kPads, {kKeys}).listenTo == "*");
    CHECK(chooseMidiSources(kPads, {kKeys}).chosenAbsent);
    CHECK(chooseMidiSources(kPads, {}).chosenAbsent);
    CHECK(chooseMidiSources(kPads, {kKeys, kPads}).listenTo == kPads);
    CHECK(chooseMidiSources("se49", {kKeys}).listenTo == "se49"); // a part of a name, any case
    CHECK(chooseMidiSources(kPads, {kKeys}, true).listenTo == kPads); // --midi is taken as it is
    CHECK_FALSE(chooseMidiSources(kPads, {kKeys}, true).chosenAbsent);
}

TEST_CASE("The MIDI input box always shows what is chosen", "[ui][midi][adr3419]") {
    using control::midiInputBox;
    const auto shown = [](const control::MidiInputBox& box) {
        return box.items.at(static_cast<std::size_t>(box.current)).label;
    };
    CHECK(shown(midiInputBox("*", {kKeys})) == "All MIDI inputs");
    CHECK(shown(midiInputBox(kKeys, {kKeys})) == kKeys);
    const auto away = midiInputBox(kPads, {kKeys});
    CHECK(shown(away) == kPads + " (not connected)");
    CHECK(away.chosenAbsent);
    CHECK(away.items.back().filter == kPads);
    CHECK(away.items.front().filter == "*");
    CHECK(away.current != 0);
    const auto part = midiInputBox("SE49", {kKeys});
    CHECK(shown(part) == "Inputs matching \"SE49\"");
    CHECK_FALSE(part.chosenAbsent);
}

TEST_CASE("While the chosen device is away every input is listened to, and only it when it is back",
          "[control][midi][adr3419]") {
    Show show({kKeys}, kPads);
    auto status = show.hub().status();
    CHECK(status.midiOpen);
    CHECK(status.midiChosenAbsent);
    CHECK(show.sources() == std::vector<std::string>{kKeys});
    CHECK(show.hub().map().midiFilter == kPads); // the choice is kept
    REQUIRE(show.rack.noteOn(kKeys, 60));
    show.frames();
    CHECK(show.held() == 1);

    show.rack.plug(kPads);
    show.frames();
    CHECK(show.sources() == std::vector<std::string>{kPads});
    CHECK_FALSE(show.hub().status().midiChosenAbsent);
    CHECK(show.held() == 0); // the keyboard is no longer heard, so its key cannot stay down
    CHECK_FALSE(show.rack.noteOn(kKeys, 61));

    REQUIRE(show.rack.noteOn(kPads, 36));
    show.frames();
    CHECK(show.held() == 1);
    show.rack.unplug(kPads);
    show.frames();
    CHECK(show.held() == 0);
    CHECK(show.sources() == std::vector<std::string>{kKeys});
    CHECK(show.hub().status().midiChosenAbsent);
}

TEST_CASE("A --midi filter that matches nothing stays as it was", "[control][midi][adr3419]") {
    Show show({kKeys}, kPads, kPads.c_str());
    const auto status = show.hub().status();
    CHECK_FALSE(status.midiOpen);
    CHECK_FALSE(status.midiChosenAbsent);
    CHECK(status.midiError.find("no MIDI source matches") != std::string::npos);
}

TEST_CASE("A device switched off stays off, and switching it off lets go of its keys",
          "[control][midi][adr3419]") {
    Show show({kKeys, kPads}, "*");
    REQUIRE(show.rack.noteOn(kKeys, 60));
    REQUIRE(show.rack.noteOn(kPads, 36));
    show.frames();
    CHECK(show.held() == 2);
    show.hub().setDisabledDevices({"fake:" + kPads});
    show.frames();
    CHECK(show.held() == 1); // the keyboard's stays
    REQUIRE(show.rack.noteOn(kPads, 37));
    show.frames();
    CHECK(show.held() == 1);

    // Still off when it is what is listened to because another choice is away.
    show.hub().map().midiFilter = "Launchpad";
    show.hub().applyIo();
    show.frames();
    CHECK(show.held() == 0); // the reopen let go of the keyboard's
    REQUIRE(show.rack.noteOn(kPads, 38));
    show.frames();
    CHECK(show.held() == 0);
}

TEST_CASE("A device that goes lets go of its own keys and pedal, not another's", "[control][midi][adr3419]") {
    Show show({kKeys, kPads}, "*");
    REQUIRE(show.rack.backend->send(kPads, control::MidiKind::ControlChange, 64, 127));
    REQUIRE(show.rack.noteOn(kPads, 36));
    REQUIRE(show.rack.noteOn(kKeys, 60));
    show.frames();
    REQUIRE(show.rack.backend->send(kPads, control::MidiKind::NoteOff, 36, 0));
    show.frames();
    CHECK(show.held() == 2); // one of them by the pedal
    show.rack.unplug(kPads);
    show.frames();
    CHECK(show.held() == 1);
}

TEST_CASE("The hub says what it hears from the chosen device with live input off", "[control][midi][adr3419]") {
    testsupport::FakeMidiRack rack;
    rack.present = {kKeys, kPads};
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};
    engine.setLiveControl(false);
    auto& hub = engine.control();
    hub.setMidiBackend(rack.factory());
    hub.map().midiEnabled = true;
    hub.map().midiFilter = "*";
    hub.setLiveMidi(true);
    const auto wav = testsupport::processTempDir() / "midi-source-choice-song.wav";
    REQUIRE(audio::AudioFile::fromInterleaved(std::vector<float>(4800, 0.0f), 1, 48000).writeWav(wav).has_value());
    REQUIRE(engine.loadAudio(wav).has_value()); // ADR-3444: live signals are off only while a song drives the scene
    engine.update(engine.tick(clock));
    REQUIRE_FALSE(engine.liveSonic());
    CHECK_FALSE(hub.heard(kKeys).receiving);
    REQUIRE(rack.noteOn(kPads, 36));
    engine.update(engine.tick(clock));
    CHECK_FALSE(hub.heard(kKeys).receiving); // not the chosen one
    CHECK(hub.heard(kPads).receiving);
    CHECK(hub.heard("*").lastKey == 36);
    CHECK(hub.heard("Launchpad").receiving); // away: every input counts
    hub.setDisabledDevices({"fake:" + kKeys});
    REQUIRE(rack.noteOn(kKeys, 60));
    engine.update(engine.tick(clock));
    CHECK(hub.heard(kKeys).lastKey == -1); // switched off
    const std::string saved = kPads;
    CHECK(hub.chosenMidiFilter(false, &saved) == kPads);
    CHECK(hub.chosenMidiFilter(true, &saved) == "*");
}

TEST_CASE("An open input takes a matching source that appears later", "[control][midi][adr3419]") {
    using control::detail::midiTakesLateSource;
    CHECK(midiTakesLateSource(true, false, "*", "Made Up Keys Port 2"));
    CHECK(midiTakesLateSource(true, false, "made up keys", "Made Up Keys Port 2")); // the second port, under a name
    CHECK_FALSE(midiTakesLateSource(true, false, "Made Up Keys", "Invented Pads"));
    CHECK_FALSE(midiTakesLateSource(true, true, "*", "Made Up Keys Port 1"));
    CHECK_FALSE(midiTakesLateSource(false, false, "*", "Made Up Keys Port 1"));
}
