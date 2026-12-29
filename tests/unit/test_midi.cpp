#include "control/midi.hpp"
#include "control/midi_backend.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>

#include <unistd.h>
#include <vector>

using namespace avgen;
using namespace avgen::control;

namespace {

using Bytes = std::vector<std::uint8_t>;

std::vector<MidiMessage> parse(const Bytes& bytes, MidiParserState& state, std::uint16_t device = 7) {
    std::vector<MidiMessage> out;
    parseMidiBytes(bytes, state, out, 42, device);
    return out;
}

// ADR-1701: a message carries its device's slot; the name is in the input's device table.
std::string nameOf(const MidiInput& input, const MidiMessage& m) {
    const auto devices = input.devices();
    return m.device < devices.size() ? devices[m.device].name : std::string("?");
}

std::vector<MidiMessage> parse(const Bytes& bytes) {
    MidiParserState state;
    return parse(bytes, state);
}

// Virtual sources are system-wide, and several avgen_tests processes (other worktrees, CI) may run
// the device cases at once. A per-process name keeps one process from connecting to another's.
std::string testSourceName(const char* base) {
    return std::string(base) + "-" + std::to_string(::getpid());
}

// How many 5 ms polls a CoreMIDI round trip may take: 10 s. Notifications arrive in milliseconds on an idle machine
// and in seconds under a parallel suite; every wait exits as soon as it is satisfied.
constexpr int kMidiWaitSteps = 2000;

// The hosted macOS runner's CoreMIDI sometimes refuses a client or a port (the MIDI server is not up).
// That is the machine, not the code: the device cases SKIP on it. Any other open() failure (a bad
// filter, say) is still ours and still fails the case.
bool midiServerUnavailable(const Result<void>& opened) {
    if (opened.has_value()) {
        return false;
    }
    const std::string& m = opened.error().message;
    return m.find("CoreMIDI client unavailable") != std::string::npos ||
           m.find("cannot create CoreMIDI input port") != std::string::npos;
}

// Opens `filter` on `input`, or SKIPs when the OS MIDI server cannot provide a client or port.
#define OPEN_OR_SKIP(input, filter)                                                          \
    do {                                                                                     \
        const auto openResult_ = (input).open(filter);                                       \
        if (midiServerUnavailable(openResult_)) {                                            \
            SKIP("the OS MIDI server is unavailable here: " << openResult_.error().message); \
        }                                                                                    \
        REQUIRE(openResult_.has_value());                                                    \
    } while (false)

void sleepMs(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

} // namespace

TEST_CASE("parseMidiBytes decodes every channel voice message", "[control][midi]") {
    SECTION("note on") {
        auto m = parse({0x91, 60, 100});
        REQUIRE(m.size() == 1);
        CHECK(m[0].kind == MidiKind::NoteOn);
        CHECK(m[0].channel == 1);
        CHECK(m[0].data1 == 60);
        CHECK(m[0].data2 == 100);
        CHECK(m[0].timestampNs == 42);
        CHECK(m[0].device == 7);
    }
    SECTION("note off") {
        auto m = parse({0x80, 60, 64});
        REQUIRE(m.size() == 1);
        CHECK(m[0].kind == MidiKind::NoteOff);
        CHECK(m[0].channel == 0);
        CHECK(m[0].data1 == 60);
        CHECK(m[0].data2 == 64);
    }
    SECTION("note on with velocity 0 is a note off") {
        auto m = parse({0x9F, 61, 0});
        REQUIRE(m.size() == 1);
        CHECK(m[0].kind == MidiKind::NoteOff);
        CHECK(m[0].channel == 15);
        CHECK(m[0].data1 == 61);
        CHECK(m[0].data2 == 0);
    }
    SECTION("control change") {
        auto m = parse({0xB2, 7, 100});
        REQUIRE(m.size() == 1);
        CHECK(m[0].kind == MidiKind::ControlChange);
        CHECK(m[0].channel == 2);
        CHECK(m[0].data1 == 7);
        CHECK(m[0].data2 == 100);
    }
    SECTION("program change carries one data byte") {
        auto m = parse({0xC3, 12});
        REQUIRE(m.size() == 1);
        CHECK(m[0].kind == MidiKind::ProgramChange);
        CHECK(m[0].channel == 3);
        CHECK(m[0].data1 == 12);
    }
    SECTION("channel pressure carries one data byte as the value") {
        auto m = parse({0xD4, 99});
        REQUIRE(m.size() == 1);
        CHECK(m[0].kind == MidiKind::ChannelPressure);
        CHECK(m[0].channel == 4);
        CHECK(m[0].data2 == 99);
    }
    SECTION("poly pressure") {
        auto m = parse({0xA5, 60, 77});
        REQUIRE(m.size() == 1);
        CHECK(m[0].kind == MidiKind::PolyPressure);
        CHECK(m[0].channel == 5);
        CHECK(m[0].data1 == 60);
        CHECK(m[0].data2 == 77);
    }
    SECTION("pitch bend centre") {
        auto m = parse({0xE0, 0x00, 0x40});
        REQUIRE(m.size() == 1);
        CHECK(m[0].kind == MidiKind::PitchBend);
        CHECK(m[0].value14 == 8192);
    }
    SECTION("pitch bend max and min") {
        auto m = parse({0xE6, 0x7F, 0x7F, 0x00, 0x00});
        REQUIRE(m.size() == 2);
        CHECK(m[0].value14 == 16383);
        CHECK(m[0].channel == 6);
        CHECK(m[1].value14 == 0);
    }
}

TEST_CASE("parseMidiBytes handles running status across calls and split bytes", "[control][midi]") {
    MidiParserState state;
    auto a = parse({0x90, 60}, state);
    CHECK(a.empty());
    auto b = parse({100, 62}, state); // completes the first note, starts the second
    REQUIRE(b.size() == 1);
    CHECK(b[0].kind == MidiKind::NoteOn);
    CHECK(b[0].data1 == 60);
    CHECK(b[0].data2 == 100);
    auto c = parse({0x00}, state); // velocity 0 -> note off for 62 via running status
    REQUIRE(c.size() == 1);
    CHECK(c[0].kind == MidiKind::NoteOff);
    CHECK(c[0].data1 == 62);
    auto d = parse({64, 127, 65, 127}, state); // two more notes, still running status
    REQUIRE(d.size() == 2);
    CHECK(d[0].data1 == 64);
    CHECK(d[1].data1 == 65);
    CHECK(d[1].kind == MidiKind::NoteOn);
    CHECK(state.runningStatus == 0x90);
}

TEST_CASE("parseMidiBytes lets real-time bytes interleave inside a message", "[control][midi]") {
    auto m = parse({0xB0, 0xF8, 1, 0xFA, 0xF8, 64});
    REQUIRE(m.size() == 4);
    CHECK(m[0].kind == MidiKind::Clock);
    CHECK(m[1].kind == MidiKind::Start);
    CHECK(m[2].kind == MidiKind::Clock);
    CHECK(m[3].kind == MidiKind::ControlChange);
    CHECK(m[3].data1 == 1);
    CHECK(m[3].data2 == 64);

    auto rt = parse({0xFB, 0xFC});
    REQUIRE(rt.size() == 2);
    CHECK(rt[0].kind == MidiKind::Continue);
    CHECK(rt[1].kind == MidiKind::Stop);

    auto sensing = parse({0xFE});
    REQUIRE(sensing.size() == 1);
    CHECK(sensing[0].kind == MidiKind::Other);
    CHECK(sensing[0].data1 == 0xFE);
}

TEST_CASE("parseMidiBytes drops sysex but keeps real-time inside it", "[control][midi]") {
    auto m = parse({0xF0, 0x7E, 0x7F, 0x09, 0xF8, 0x01, 0xF7, 0x90, 60, 100});
    REQUIRE(m.size() == 2);
    CHECK(m[0].kind == MidiKind::Clock);
    CHECK(m[1].kind == MidiKind::NoteOn);
    CHECK(m[1].data1 == 60);

    SECTION("sysex split across calls") {
        MidiParserState state;
        CHECK(parse({0xF0, 0x41, 0x10}, state).empty());
        CHECK(state.inSysex);
        CHECK(parse({0x42, 0x12}, state).empty());
        auto after = parse({0xF7, 0xB0, 1, 2}, state);
        REQUIRE(after.size() == 1);
        CHECK(after[0].kind == MidiKind::ControlChange);
        CHECK_FALSE(state.inSysex);
    }
    SECTION("a status byte terminates an unterminated sysex") {
        auto n = parse({0xF0, 0x41, 0x90, 60, 100});
        REQUIRE(n.size() == 1);
        CHECK(n[0].kind == MidiKind::NoteOn);
    }
    SECTION("sysex clears running status") {
        auto n = parse({0x90, 60, 100, 0xF0, 0x01, 0xF7, 61, 100});
        REQUIRE(n.size() == 1);
        CHECK(n[0].data1 == 60);
    }
}

TEST_CASE("parseMidiBytes ignores data bytes without a status and reports system common as Other",
          "[control][midi]") {
    CHECK(parse({1, 2, 3, 0x7F}).empty());
    auto m = parse({0x7F, 0xB0, 1, 2});
    REQUIRE(m.size() == 1);
    CHECK(m[0].kind == MidiKind::ControlChange);

    // Song position pointer (F2 + 2 data bytes, ADR-3359), tune request (F6); their data does not leak.
    auto sc = parse({0xF2, 0x10, 0x20, 0xF6, 0x90, 60, 1});
    REQUIRE(sc.size() == 3);
    CHECK(sc[0].kind == MidiKind::SongPosition);
    CHECK(sc[0].value14 == 0x10 + (0x20 << 7));
    CHECK(sc[1].kind == MidiKind::Other);
    CHECK(sc[1].data1 == 0xF6);
    CHECK(sc[2].kind == MidiKind::NoteOn);

    // System common cancels running status: the following data bytes are garbage.
    CHECK(parse({0x90, 60, 100, 0xF6, 61, 100}).size() == 2);
}

TEST_CASE("MidiMessage::normalized and midiKindName", "[control][midi]") {
    auto cc = parse({0xB0, 7, 127});
    CHECK_THAT(cc[0].normalized(), Catch::Matchers::WithinAbs(1.0, 1e-6));
    auto half = parse({0xB0, 7, 64});
    CHECK_THAT(half.at(0).normalized(), Catch::Matchers::WithinAbs(64.0 / 127.0, 1e-6));
    auto bend = parse({0xE0, 0x7F, 0x7F});
    CHECK_THAT(bend[0].normalized(), Catch::Matchers::WithinAbs(1.0, 1e-6));
    auto centre = parse({0xE0, 0x00, 0x40});
    CHECK(centre[0].normalized() == 0.5f); // ADR-1703: the centre is exactly the middle
    auto bottom = parse({0xE0, 0x00, 0x00});
    CHECK(bottom[0].normalized() == 0.0f);
    auto off = parse({0x90, 60, 0});
    CHECK(off[0].normalized() == 0.0f);

    CHECK(std::string(midiKindName(MidiKind::NoteOn)) == "NoteOn");
    CHECK(std::string(midiKindName(MidiKind::PitchBend)) == "PitchBend");
    CHECK(std::string(midiKindName(MidiKind::Clock)) == "Clock");
    CHECK(std::string(midiKindName(MidiKind::Other)) == "Other");
}

TEST_CASE("MidiInput inbox: inject, drain order, stats and queue limit", "[control][midi]") {
    MidiInput input;
    CHECK_FALSE(input.isOpen());
    CHECK(input.connectedSources().empty());
    CHECK(input.stats().messages == 0);

    const Bytes notes = {0x90, 60, 100, 61, 100, 62, 100};
    input.inject(notes, "unit");
    std::vector<MidiMessage> out;
    CHECK(input.drain(out) == 3);
    REQUIRE(out.size() == 3);
    CHECK(out[0].data1 == 60);
    CHECK(out[1].data1 == 61);
    CHECK(out[2].data1 == 62);
    CHECK(nameOf(input, out[0]) == "unit");
    CHECK(input.stats().messages == 3);
    CHECK(input.stats().dropped == 0);
    CHECK(input.drain(out) == 0);

    SECTION("running status is kept per source across inject calls") {
        input.inject(Bytes{0xB0, 1}, "a");
        input.inject(Bytes{0xC0, 5}, "b");
        input.inject(Bytes{2}, "a"); // completes the CC from source "a"
        out.clear();
        REQUIRE(input.drain(out) == 2);
        CHECK(out[0].kind == MidiKind::ProgramChange);
        CHECK(nameOf(input, out[0]) == "b");
        CHECK(out[1].kind == MidiKind::ControlChange);
        CHECK(out[1].data2 == 2);
        CHECK(nameOf(input, out[1]) == "a");
        CHECK(out[0].device != out[1].device);
    }
    SECTION("ADR-1701: past 3/4 of the queue a continuous control keeps only its latest value") {
        input.setQueueLimit(8); // continuous messages queue up to 6
        Bytes flood = {0xB0};
        for (int i = 0; i < 100; ++i) {
            flood.push_back(static_cast<std::uint8_t>(i % 2 == 0 ? 7 : 10)); // two knobs, interleaved
            flood.push_back(static_cast<std::uint8_t>(i));
        }
        input.inject(flood, "flood");
        out.clear();
        REQUIRE(input.drain(out) == 8); // 6 queued in order, then the two knobs' final positions
        CHECK(out[5].data2 == 5);
        CHECK(out[6].data1 == 7);
        CHECK(out[6].data2 == 98);
        CHECK(out[7].data1 == 10);
        CHECK(out[7].data2 == 99);
        const auto stats = input.stats();
        CHECK(stats.messages == 103); // the three notes above, and these
        CHECK(stats.coalesced == 94);
        CHECK(stats.dropped == 0);
    }
    SECTION("ADR-1701: notes may use the whole queue; a lost note releases every gate") {
        input.setQueueLimit(4);
        input.inject(Bytes{0xB0, 1, 1, 2, 2, 3, 3}, "keys"); // three CCs fill the continuous share
        input.inject(Bytes{0x90, 60, 100, 0x80, 60, 0, 0x90, 61, 100}, "keys"); // one fits, two do not
        out.clear();
        REQUIRE(input.drain(out) == 5);
        CHECK(out[3].kind == MidiKind::NoteOn);
        CHECK(out[4].kind == MidiKind::DeviceRemoved);
        CHECK(out[4].device == kAllMidiDevices);
        CHECK(input.stats().droppedNotes == 2);
        out.clear();
        CHECK(input.drain(out) == 0); // said once
    }
    SECTION("drain appends to the output vector") {
        out.assign(1, MidiMessage{});
        input.inject(Bytes{0x90, 1, 1}, "x");
        CHECK(input.drain(out) == 1);
        CHECK(out.size() == 2);
    }
}

TEST_CASE("listMidiInputs does not crash", "[control][midi]") {
    const auto devices = listMidiInputs();
    for (const auto& d : devices) {
        CHECK_FALSE(d.name.empty());
        CHECK_FALSE(d.id.empty());
    }
    if (!hasMidiBackend()) {
        CHECK(devices.empty());
    }
}

// Opening, even with a filter nothing matches, makes a client of the system's MIDI service.
TEST_CASE("MidiInput open reports missing backend or missing filter match", "[control][midi][needs-lock]") {
    MidiInput input;
    auto r = input.open("no-such-midi-source-avgen-xyz");
    CHECK_FALSE(r.has_value());
    CHECK_FALSE(input.isOpen());
    if (!hasMidiBackend()) {
        CHECK(r.error().message.find("no MIDI backend") != std::string::npos);
        MidiVirtualSource source;
        CHECK_FALSE(source.open(testSourceName("avgen-test-source")).has_value());
        CHECK_FALSE(source.isOpen());
    }
}

TEST_CASE("MidiInput receives from a virtual source through the OS", "[control][midi][device][needs-lock]") {
    if (!hasMidiBackend()) {
        SKIP("no MIDI backend on this platform");
    }
    const std::string name = testSourceName("avgen-test-source");
    MidiVirtualSource source;
    auto created = source.open(name);
    if (!created) {
        SKIP("cannot create a virtual MIDI source here: " << created.error().message);
    }
    REQUIRE(source.isOpen());

    // The new source is listed and flagged as virtual.
    bool listed = false;
    for (const auto& d : listMidiInputs()) {
        if (d.name == name) {
            listed = true;
            CHECK(d.virtualSource);
        }
    }
    CHECK(listed);

    MidiInput input;
    OPEN_OR_SKIP(input, name);
    CHECK(input.isOpen());
    const auto connected = input.connectedSources();
    REQUIRE(connected.size() == 1);
    CHECK(connected[0] == name);

    // CC 7 = 100 on MIDI channel 3 (index 2), a note on, and a sysex that must be dropped.
    const Bytes payload = {0xB2, 7, 100, 0x90, 60, 101, 0xF0, 0x7E, 0x01, 0xF7};
    REQUIRE(source.send(payload).has_value());

    std::vector<MidiMessage> got;
    for (int i = 0; i < 400 && got.size() < 2; ++i) {
        input.drain(got);
        if (got.size() < 2) {
            sleepMs(5);
        }
    }
    REQUIRE(got.size() == 2);
    CHECK(got[0].kind == MidiKind::ControlChange);
    CHECK(got[0].channel == 2);
    CHECK(got[0].data1 == 7);
    CHECK(got[0].data2 == 100);
    CHECK(nameOf(input, got[0]) == name);
    CHECK(got[0].timestampNs > 0);
    CHECK(got[1].kind == MidiKind::NoteOn);
    CHECK(got[1].channel == 0);
    CHECK(got[1].data1 == 60);
    CHECK(got[1].data2 == 101);
    CHECK(nameOf(input, got[1]) == name);
    CHECK(input.stats().messages == 2);
    // ADR-1701: the device table names it with the system's stable id, connected.
    {
        const auto devices = input.devices();
        REQUIRE(got[0].device < devices.size());
        CHECK(devices[got[0].device].connected);
        CHECK_FALSE(devices[got[0].device].id.empty());
        CHECK(devices[got[0].device].virtualSource);
    }

    input.close();
    // Closing reports the device gone, in order, so whatever it held downstream is released.
    {
        std::vector<MidiMessage> after;
        input.drain(after);
        REQUIRE_FALSE(after.empty());
        CHECK(after.back().kind == MidiKind::DeviceRemoved);
        CHECK(after.back().device == got[0].device);
        CHECK_FALSE(input.devices()[got[0].device].connected);
    }
    CHECK_FALSE(input.isOpen());
    CHECK(input.connectedSources().empty());
    source.close();
    CHECK_FALSE(source.isOpen());
    CHECK_FALSE(source.send(payload).has_value());
}

TEST_CASE("MidiInput with a wildcard filter auto-connects sources that appear later",
          "[control][midi][device][needs-lock]") {
    if (!hasMidiBackend()) {
        SKIP("no MIDI backend on this platform");
    }
    MidiInput input;
    OPEN_OR_SKIP(input, "*");
    CHECK(input.isOpen());

    const std::string name = testSourceName("avgen-test-hotplug");
    MidiVirtualSource source;
    auto created = source.open(name);
    if (!created) {
        SKIP("cannot create a virtual MIDI source here: " << created.error().message);
    }
    bool connected = false;
    for (int i = 0; i < kMidiWaitSteps && !connected; ++i) {
        for (const auto& connectedName : input.connectedSources()) {
            connected = connected || connectedName == name;
        }
        if (!connected) {
            sleepMs(5);
        }
    }
    REQUIRE(connected);
    // Exactly one connection for this source. Not `before + 1`: CoreMIDI is system-wide, and the wildcard also picks
    // up a virtual source another test process creates meanwhile (the suite runs shards in parallel), which made this
    // check fail about once a day under load and pass alone.
    const auto sources = input.connectedSources();
    CHECK(std::count(sources.begin(), sources.end(), name) == 1);

    REQUIRE(source.send(Bytes{0xE1, 0x00, 0x40}).has_value());
    std::vector<MidiMessage> got;
    for (int i = 0; i < kMidiWaitSteps; ++i) {
        input.drain(got);
        if (std::any_of(got.begin(), got.end(), [&](const MidiMessage& m) { return nameOf(input, m) == name; })) {
            break;
        }
        sleepMs(5);
    }
    auto it = std::find_if(got.begin(), got.end(), [&](const MidiMessage& m) { return nameOf(input, m) == name; });
    REQUIRE(it != got.end());
    CHECK(it->kind == MidiKind::PitchBend);
    CHECK(it->channel == 1);
    CHECK(it->value14 == 8192);

    // Removing the source disconnects it.
    source.close();
    bool gone = false;
    for (int i = 0; i < kMidiWaitSteps && !gone; ++i) {
        gone = true;
        for (const auto& connectedName : input.connectedSources()) {
            gone = gone && connectedName != name;
        }
        if (!gone) {
            sleepMs(5);
        }
    }
    CHECK(gone);
    // ADR-1701: the unplug is queued as a DeviceRemoved for its slot, and the slot is marked disconnected.
    const std::uint16_t slot = it->device;
    bool removed = false;
    for (int i = 0; i < kMidiWaitSteps && !removed; ++i) {
        got.clear();
        input.drain(got);
        removed = std::any_of(got.begin(), got.end(),
                              [&](const MidiMessage& m) { return m.kind == MidiKind::DeviceRemoved && m.device == slot; });
        if (!removed) {
            sleepMs(5);
        }
    }
    CHECK(removed);
    CHECK_FALSE(input.devices()[slot].connected);

    // Plugged back in under the same identity: the same slot, so its mappings find it again.
    MidiVirtualSource again;
    REQUIRE(again.open(name).has_value());
    bool reconnected = false;
    for (int i = 0; i < kMidiWaitSteps && !reconnected; ++i) {
        for (const auto& connectedName : input.connectedSources()) {
            reconnected = reconnected || connectedName == name;
        }
        if (!reconnected) {
            sleepMs(5);
        }
    }
    REQUIRE(reconnected);
    REQUIRE(again.send(Bytes{0xB1, 7, 3}).has_value());
    std::optional<MidiMessage> back;
    for (int i = 0; i < kMidiWaitSteps && !back; ++i) {
        got.clear();
        input.drain(got);
        for (const auto& m : got) {
            if (m.kind == MidiKind::ControlChange && nameOf(input, m) == name) {
                back = m;
            }
        }
        if (!back) {
            sleepMs(5);
        }
    }
    REQUIRE(back.has_value());
    INFO("CoreMIDI may give a re-created virtual source a new unique id; then it is a new slot with the same name");
    const auto devices = input.devices();
    CHECK(devices[back->device].connected);
    if (devices[back->device].id == devices[slot].id) {
        CHECK(back->device == slot);
    }
}

namespace {

// ADR-3370: a setup notification that never comes, or a connection that fails once, must not leave a source unheard.
struct MidiFaults {
    ~MidiFaults() {
        detail::midiDropSetupNotifications(false);
        detail::midiFailConnects({}, 0);
    }
};

// Polls for up to 10 s; returns as soon as `done` is true.
template <class F>
bool midiWait(F done) {
    for (int i = 0; i < kMidiWaitSteps; ++i) {
        if (done()) {
            return true;
        }
        sleepMs(5);
    }
    return done();
}

std::ptrdiff_t connectionsTo(const MidiInput& input, const std::string& name) {
    const auto sources = input.connectedSources();
    return std::count(sources.begin(), sources.end(), name);
}

// Drains until a message of `kind` from the source `name` arrives.
std::optional<MidiMessage> awaitFrom(MidiInput& input, const std::string& name, MidiKind kind) {
    std::optional<MidiMessage> found;
    std::vector<MidiMessage> got;
    (void)midiWait([&] {
        got.clear();
        input.drain(got);
        for (const auto& m : got) {
            if (m.kind == kind && nameOf(input, m) == name) {
                found = m;
            }
        }
        return found.has_value();
    });
    return found;
}

} // namespace

#define MIDI_INPUT_AND_NAME(input, name, base)                              \
    if (!hasMidiBackend()) {                                                \
        SKIP("no MIDI backend on this platform");                           \
    }                                                                       \
    const MidiFaults faults_;                                               \
    MidiInput input;                                                        \
    OPEN_OR_SKIP(input, "*");                                               \
    const std::string name = testSourceName(base)

TEST_CASE("a MIDI source that appears with no notification is still connected, and released when it goes",
          "[control][midi][device][adr3370][needs-lock]") {
    MIDI_INPUT_AND_NAME(input, name, "avgen-test-unannounced");
    detail::midiDropSetupNotifications(true);
    MidiVirtualSource source;
    if (const auto created = source.open(name); !created) {
        SKIP("cannot create a virtual MIDI source here: " << created.error().message);
    }
    const auto began = std::chrono::steady_clock::now();
    REQUIRE(midiWait([&] { return connectionsTo(input, name) == 1; }));
    // The comparison runs about once a second; the allowance above that is for a loaded machine.
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(5));
    REQUIRE(source.send(Bytes{0x90, 60, 90}).has_value());
    const auto note = awaitFrom(input, name, MidiKind::NoteOn);
    REQUIRE(note.has_value());

    source.close(); // with the note held
    CHECK(midiWait([&] { return connectionsTo(input, name) == 0; }));
    const auto removed = awaitFrom(input, name, MidiKind::DeviceRemoved);
    REQUIRE(removed.has_value());
    CHECK(removed->device == note->device);
    CHECK_FALSE(input.devices()[note->device].connected);
}

TEST_CASE("a MIDI source whose first connection fails is connected on a later try",
          "[control][midi][device][adr3370][needs-lock]") {
    MIDI_INPUT_AND_NAME(input, name, "avgen-test-refused");
    detail::midiFailConnects(name, 1);
    MidiVirtualSource source;
    if (const auto created = source.open(name); !created) {
        SKIP("cannot create a virtual MIDI source here: " << created.error().message);
    }
    REQUIRE(midiWait([&] { return connectionsTo(input, name) == 1; }));
    REQUIRE(source.send(Bytes{0xB0, 7, 9}).has_value());
    const auto cc = awaitFrom(input, name, MidiKind::ControlChange);
    REQUIRE(cc.has_value());
    CHECK(input.devices()[cc->device].connected);
}

TEST_CASE("a MIDI source found by both the notification and the comparison is connected once",
          "[control][midi][device][adr3370][needs-lock]") {
    MIDI_INPUT_AND_NAME(input, name, "avgen-test-once");
    MidiVirtualSource source;
    if (const auto created = source.open(name); !created) {
        SKIP("cannot create a virtual MIDI source here: " << created.error().message);
    }
    REQUIRE(midiWait([&] { return connectionsTo(input, name) == 1; }));
    const auto before = detail::midiReconcileStats();
    REQUIRE(midiWait([&] { return detail::midiReconcileStats().passes >= before.passes + 3; }));
    const auto after = detail::midiReconcileStats(); // passes with nothing to change
    CHECK(connectionsTo(input, name) == 1);
    REQUIRE(source.send(Bytes{0xB0, 7, 5}).has_value());
    sleepMs(500); // a second connection would deliver the message a second time
    std::vector<MidiMessage> got;
    input.drain(got);
    CHECK(std::count_if(got.begin(), got.end(), [&](const MidiMessage& m) { return m.kind == MidiKind::ControlChange && nameOf(input, m) == name; }) == 1);
    CHECK(std::none_of(got.begin(), got.end(), [&](const MidiMessage& m) { return m.kind == MidiKind::DeviceRemoved && nameOf(input, m) == name; }));
    WARN("source comparison with nothing to change: mean "
         << static_cast<double>(after.totalNs - before.totalNs) / static_cast<double>(after.passes - before.passes) / 1000.0
         << " us over " << after.passes - before.passes << " passes");
}

// ADR-880: the CoreMIDI receive thread and the thread that opens, drains and destroys the input
// must be ordered by something the program itself owns. A sender keeps a virtual source busy
// while the main thread repeatedly connects an input (the connection is built here and first
// parsed into on CoreMIDI's thread), drains it, and destroys it with packets still in flight.
// Under ThreadSanitizer this reported the parser-state and inbox races before ADR-880.
TEST_CASE("MidiInput survives open, drain and destroy while a source is streaming",
          "[control][midi][device][adr880][needs-lock]") {
    if (!hasMidiBackend()) {
        SKIP("no MIDI backend on this platform");
    }
    const std::string name = testSourceName("avgen-test-churn");
    MidiVirtualSource source;
    auto created = source.open(name);
    if (!created) {
        SKIP("cannot create a virtual MIDI source here: " << created.error().message);
    }
    // The sender stops and joins on every exit from the test, a failed REQUIRE included.
    struct Sender {
        MidiVirtualSource& source;
        std::atomic<bool> stop{false};
        std::thread thread;
        explicit Sender(MidiVirtualSource& s) : source(s) {
            thread = std::thread([this] {
                std::uint8_t value = 0;
                while (!stop.load(std::memory_order_relaxed)) {
                    (void)source.send(Bytes{0xB0, 7, value, 0x90, 60, 100});
                    value = static_cast<std::uint8_t>((value + 1) & 0x7F);
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                }
            });
        }
        ~Sender() {
            stop.store(true, std::memory_order_relaxed);
            thread.join();
        }
    };
    std::optional<Sender> sender;
    sender.emplace(source);

    int received = 0;
    for (int round = 0; round < 12; ++round) {
        MidiInput input;
        if (round % 3 == 2) {
            // Wildcard: the connection is also built by the hot-plug path on the client thread
            // for any source that appears, and every current source is connected here.
            OPEN_OR_SKIP(input, "*");
        } else {
            OPEN_OR_SKIP(input, name);
        }
        std::vector<MidiMessage> got;
        for (int i = 0; i < 400 && got.empty(); ++i) {
            input.drain(got);
            if (got.empty()) {
                sleepMs(2);
            }
        }
        received += got.empty() ? 0 : 1;
        if (round % 2 == 1) {
            input.close(); // explicit close, then destruction
        }
        // Destroyed with the sender still streaming.
    }
    sender.reset();
    CHECK(received == 12);
}

// ADR-1701: the device table's identity rules, on the inbox itself (the seam the backends use).
TEST_CASE("the device table: reconnection, duplicate ids, and a name fallback upgraded to a real id", "[control][midi][adr1701]") {
    detail::MidiInbox inbox;
    const auto keys = inbox.connectDevice("111", "Keys", false);
    const auto twin = inbox.connectDevice("111", "Keys", false); // a second device reporting the same id
    CHECK(twin != keys);
    CHECK(inbox.devices()[twin].id == "111#2");
    inbox.disconnectDevice(keys);
    CHECK_FALSE(inbox.devices()[keys].connected);
    std::vector<MidiMessage> out;
    inbox.drain(out);
    REQUIRE(out.size() == 1);
    CHECK(out[0].kind == MidiKind::DeviceRemoved);
    CHECK(out[0].device == keys);
    CHECK(inbox.connectDevice("111", "Keys", false) == keys); // back under its id: its old slot
    // First seen with no unique id (filed under its name), then with one: the same slot, now with the real id.
    const auto pads = inbox.connectDevice("Pads", "Pads", true);
    inbox.disconnectDevice(pads);
    CHECK(inbox.connectDevice("222", "Pads", true) == pads);
    CHECK(inbox.devices()[pads].id == "222");
    CHECK(inbox.devices().size() == 3);
}


TEST_CASE("a failed MIDI client creation is retried with a doubling, bounded backoff (ADR-2890)", "[control][midi]") {
    using detail::MidiClientRetry;
    MidiClientRetry retry;
    std::uint64_t now = 1'000'000'000ULL;
    CHECK(retry.due(now)); // never tried

    retry.failed(now);
    CHECK_FALSE(retry.due(now));                                   // not at once
    CHECK_FALSE(retry.due(now + MidiClientRetry::kFirstWaitNs - 1));
    CHECK(retry.due(now + MidiClientRetry::kFirstWaitNs));        // the next refresh after the wait

    now += MidiClientRetry::kFirstWaitNs;
    retry.failed(now);
    CHECK_FALSE(retry.due(now + MidiClientRetry::kFirstWaitNs));   // the wait doubled
    CHECK(retry.due(now + 2 * MidiClientRetry::kFirstWaitNs));

    // The wait is capped and the attempts are bounded: after kMaxAttempts failures it stops asking.
    for (int i = retry.failures(); i < MidiClientRetry::kMaxAttempts; ++i) {
        now += MidiClientRetry::kMaxWaitNs;
        REQUIRE(retry.due(now));
        retry.failed(now);
    }
    CHECK_FALSE(retry.due(now + 100 * MidiClientRetry::kMaxWaitNs));

    // A success clears it: a later failure starts from the short wait again.
    retry.succeeded();
    CHECK(retry.due(now));
    retry.failed(now);
    CHECK(retry.due(now + MidiClientRetry::kFirstWaitNs));
}
