// Takes on disk (ADR-3335): the text form, the clock, the writer, and recovery after a cut-short recording. No device
// is opened: the writer is fed by the test, standing in for the capture and engine threads.

#include "take/take_reader.hpp"
#include "take/take_writer.hpp"
#include "take/wav_file.hpp"

#include "support/alloc_probe.hpp"
#include "support/temp_dir.hpp"
#include "support/synth.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <vector>

using namespace avgen;
using namespace avgen::take;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 48000;

fs::path freshDir() {
    static int serial = 0;
    const fs::path dir = testsupport::processTempDir() / fmt::format("takes_{}", ++serial);
    fs::remove_all(dir);
    return dir;
}

TakeWriterOptions options(const fs::path& takes, const std::string& name, std::uint32_t channels = 2) {
    TakeWriterOptions o;
    o.takesDir = takes;
    o.name = name;
    o.startHostNs = 5'000'000'000ull;
    o.sampleRate = channels == 0 ? 0 : kRate;
    o.channels = channels;
    o.flushSeconds = 0.0;
    o.startThread = false;
    return o;
}

TakeEvent noteOn(std::uint64_t hostNs, std::uint8_t key) {
    TakeEvent e;
    e.kind = TakeEventKind::Midi;
    e.hostNs = hostNs;
    e.midi.kind = control::MidiKind::NoteOn;
    e.midi.data1 = key;
    e.midi.data2 = 100;
    e.midi.device = 0;
    return e;
}

std::vector<float> readAll(const fs::path& take) {
    WavReader wav;
    REQUIRE(wav.open(take / kAudioFile).has_value());
    std::vector<float> out(static_cast<std::size_t>(wav.frames()) * wav.channels());
    REQUIRE(wav.read(0, out) == wav.frames());
    return out;
}

} // namespace

TEST_CASE("Every kind of take event reads back from its line", "[take]") {
    std::vector<TakeEvent> events;
    events.push_back(noteOn(123, 60));
    TakeEvent osc;
    osc.kind = TakeEventKind::Osc;
    osc.hostNs = 124;
    osc.setText("/pad/x");
    osc.argCount = 2;
    osc.args = {0.25f, -3.0f};
    events.push_back(osc);
    TakeEvent transport;
    transport.kind = TakeEventKind::Transport;
    transport.hostNs = 125;
    transport.action = TransportAction::Seek;
    transport.position = 12.5;
    events.push_back(transport);
    TakeEvent scene;
    scene.kind = TakeEventKind::Scene;
    scene.hostNs = 126;
    scene.setText("Second scene");
    events.push_back(scene);
    TakeEvent device;
    device.kind = TakeEventKind::Device;
    device.hostNs = 127;
    device.slot = 3;
    device.setText("uid-9\x1f" "Keyboard");
    events.push_back(device);
    TakeEvent clock;
    clock.kind = TakeEventKind::Clock;
    clock.hostNs = 128;
    clock.sample = 4800;
    events.push_back(clock);
    TakeEvent gap;
    gap.kind = TakeEventKind::Gap;
    gap.sample = 10;
    gap.frames = 20;
    events.push_back(gap);

    for (const TakeEvent& e : events) {
        const std::string line = eventToLine(e);
        CHECK(line.find('\n') == std::string::npos);
        const auto back = eventFromLine(line);
        REQUIRE(back.has_value());
        CHECK(back->kind == e.kind);
        CHECK(eventToLine(*back) == line);
    }
    CHECK_FALSE(eventFromLine("{\"k\":\"midi\",\"t\":1").has_value());
    CHECK_FALSE(eventFromLine("{\"k\":\"something new\",\"t\":1}").has_value());
}

TEST_CASE("Take names that could leave the takes folder are refused", "[take]") {
    CHECK(validTakeName("First take_2"));
    CHECK_FALSE(validTakeName(""));
    CHECK_FALSE(validTakeName(".."));
    CHECK_FALSE(validTakeName("a/b"));
    CHECK_FALSE(validTakeName(" lead"));
    CHECK_FALSE(validTakeName(std::string(65, 'a')));
}

TEST_CASE("The take clock follows the audio's sample count through a drifting device", "[take]") {
    TakeHeader header;
    header.startHostNs = 1'000'000'000ull;
    header.sampleRate = kRate;
    header.channels = 2;
    std::vector<TakeEvent> events;
    // A device running 100 ppm fast against the host clock: 48004.8 samples per host second.
    for (int i = 0; i <= 10; ++i) {
        TakeEvent e;
        e.kind = TakeEventKind::Clock;
        e.hostNs = header.startHostNs + static_cast<std::uint64_t>(i) * 1'000'000'000ull;
        e.sample = static_cast<std::uint64_t>(i * 48004.8);
        events.push_back(e);
    }
    const TakeClock clock(header, events);
    const double atTen = static_cast<double>(clock.nanos(header.startHostNs + 10'000'000'000ull)) * 1e-9;
    CHECK(atTen == Approx(10.001).margin(1e-4));
    CHECK(clock.nanos(header.startHostNs - 1'000'000ull) == 0);

    header.channels = 0; // no audio: the host clock is the take's clock
    const TakeClock host(header, events);
    CHECK(host.nanos(header.startHostNs + 2'500'000'000ull) == 2'500'000'000ll);
}

TEST_CASE("A recorded take reads back its audio and events", "[take]") {
    const fs::path takes = freshDir();
    auto made = TakeWriter::create(options(takes, "one"));
    REQUIRE(made.has_value());
    TakeWriter& writer = **made;

    const std::vector<float> left = testsupport::sine(220.0f, kRate, 1000, 0.5f);
    const std::vector<float> right = testsupport::whiteNoise(1000, 0.25f);
    const std::array<const float*, 2> planes{left.data(), right.data()};
    writer.audioPlanar(planes.data(), 2, 1000);
    const std::vector<float> loud{1.5f, -1.5f, 0.25f, -0.25f};
    writer.audioInterleaved(loud.data(), 2, 2);
    CHECK(writer.event(noteOn(5'000'000'100ull, 60)));
    writer.service();
    REQUIRE(writer.stop(6'000'000'000ull).has_value());

    const auto take = loadTake(takes / "one");
    REQUIRE(take.has_value());
    CHECK(take->header.state == "complete");
    CHECK(take->header.frames == 1002);
    CHECK(take->header.clippedSamples == 2);
    REQUIRE(take->events.size() == 1);
    CHECK(take->events[0].midi.data1 == 60);
    CHECK(take->badLines == 0);
    const std::vector<float> samples = readAll(takes / "one");
    for (std::size_t f = 0; f < 1000; ++f) {
        REQUIRE(samples[2 * f] == Approx(left[f]).margin(2e-7));
        REQUIRE(samples[2 * f + 1] == Approx(right[f]).margin(2e-7));
    }
    CHECK(samples[2000] == Approx(1.0f).margin(1e-6));
    CHECK(samples[2001] == Approx(-1.0f).margin(1e-6));

    const auto listed = listTakes(takes);
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].name == "one");
    CHECK_FALSE(TakeWriter::create(options(takes, "one")).has_value()); // never overwritten
    CHECK(loadTake(takes / "one")->header.frames == 1002);
}

TEST_CASE("Input the writer cannot keep up with becomes silence of the same length", "[take]") {
    const fs::path takes = freshDir();
    auto o = options(takes, "behind", 1);
    o.bufferSeconds = 0.01; // room for a little over one block of 400
    auto made = TakeWriter::create(o);
    REQUIRE(made.has_value());
    TakeWriter& writer = **made;
    const std::vector<float> ones(700, 0.5f);
    writer.audioInterleaved(ones.data(), 1, 400);
    writer.audioInterleaved(ones.data(), 1, 700); // does not fit: lost
    writer.service();
    writer.audioInterleaved(ones.data(), 1, 100);
    writer.service();
    writer.audioInterleaved(ones.data(), 1, 400);
    writer.audioInterleaved(ones.data(), 1, 700); // lost at the very end
    REQUIRE(writer.stop(6'000'000'000ull).has_value());

    const auto take = loadTake(takes / "behind");
    REQUIRE(take.has_value());
    CHECK(take->header.droppedFrames == 1400);
    CHECK(take->header.frames == 400 + 700 + 100 + 400 + 700);
    const std::vector<float> samples = readAll(takes / "behind");
    CHECK(samples[399] == Approx(0.5f));
    CHECK(samples[400] == 0.0f);
    CHECK(samples[1099] == 0.0f);
    CHECK(samples[1100] == Approx(0.5f));
    CHECK(samples[1599] == Approx(0.5f));
    CHECK(samples[1600] == 0.0f);
    std::size_t gaps = 0;
    for (const TakeEvent& e : take->events) {
        gaps += e.kind == TakeEventKind::Gap ? 1u : 0u;
    }
    CHECK(gaps == 2);
}

TEST_CASE("A take cut short in the middle of a write is recovered", "[take]") {
    const fs::path takes = freshDir();
    {
        auto made = TakeWriter::create(options(takes, "cut"));
        REQUIRE(made.has_value());
        const std::vector<float> block(2 * 4800, 0.1f);
        (*made)->audioInterleaved(block.data(), 2, 4800);
        (*made)->event(noteOn(5'100'000'000ull, 62));
        (*made)->service();
        // Still recording: another reader may neither open nor recover it.
        CHECK_FALSE(loadTake(takes / "cut").has_value());
        const auto early = recoverTake(takes / "cut");
        CHECK_FALSE(early.has_value());
    } // destroyed without stop, as when the app goes down
    { // the half-written ends of both files
        std::ofstream log(takes / "cut" / kEventsFile, std::ios::binary | std::ios::app);
        log << "{\"k\":\"midi\",\"t\":52";
        std::ofstream wav(takes / "cut" / kAudioFile, std::ios::binary | std::ios::app);
        wav << "abcd";
    }
    CHECK_FALSE(loadTake(takes / "cut").has_value());
    const auto take = recoverTake(takes / "cut");
    REQUIRE(take.has_value());
    CHECK(take->header.state == "recovered");
    CHECK(take->header.frames == 4800);
    CHECK(take->header.endHostNs == 5'100'000'000ull);
    CHECK(take->events.size() == 1);
    CHECK(take->badLines == 0);
    CHECK(readAll(takes / "cut").size() == 9600);
}

TEST_CASE("A full disk stops the recording and says so without reaching the callers", "[take]") {
    const fs::path takes = freshDir();
    bool room = true;
    auto o = options(takes, "full");
    o.allowWrite = [&room] { return room; };
    auto made = TakeWriter::create(o);
    REQUIRE(made.has_value());
    TakeWriter& writer = **made;
    const std::vector<float> block(2 * 480, 0.1f);
    writer.audioInterleaved(block.data(), 2, 480);
    writer.service();
    room = false;
    writer.service();
    CHECK(writer.failed());
    CHECK_FALSE(writer.problem().empty());
    writer.audioInterleaved(block.data(), 2, 480); // harmless
    CHECK_FALSE(writer.event(noteOn(1, 60)));
    CHECK_FALSE(writer.stop(6'000'000'000ull).has_value());
    CHECK_FALSE(loadTake(takes / "full").has_value());
    const auto recovered = recoverTake(takes / "full");
    REQUIRE(recovered.has_value());
    CHECK(recovered->header.frames == 480);
}

TEST_CASE("A take past four gigabytes gets a header that can say so", "[take]") {
    const auto small = wavHeader(kRate, 8, 1000);
    const auto large = wavHeader(kRate, 8, 0x1'0000'0000ull);
    REQUIRE(small.size() == kWavDataOffset);
    REQUIRE(large.size() == kWavDataOffset);
    CHECK(std::string(small.begin(), small.begin() + 4) == "RIFF");
    CHECK(std::string(large.begin(), large.begin() + 4) == "RF64");
    CHECK(std::string(large.begin() + 12, large.begin() + 16) == "ds64");
}

TEST_CASE("The writer's own thread records without being serviced", "[take]") {
    const fs::path takes = freshDir();
    auto o = options(takes, "threaded");
    o.startThread = true;
    o.flushSeconds = 0.01;
    auto made = TakeWriter::create(o);
    REQUIRE(made.has_value());
    const std::vector<float> block(2 * 128, 0.2f);
    for (int i = 0; i < 2000; ++i) {
        (*made)->audioInterleaved(block.data(), 2, 128);
        if (i % 100 == 0) {
            (*made)->event(noteOn(5'000'000'000ull + static_cast<std::uint64_t>(i), 60));
        }
    }
    REQUIRE((*made)->stop(9'000'000'000ull).has_value());
    const auto take = loadTake(takes / "threaded");
    REQUIRE(take.has_value());
    // Whatever was lost under a slow disk is silence, so the length is exact either way.
    CHECK(take->header.frames == 2000 * 128);
    std::size_t notes = 0;
    for (const TakeEvent& e : take->events) {
        notes += e.kind == TakeEventKind::Midi ? 1u : 0u;
    }
    CHECK(notes == 20);
}

TEST_CASE("The calls a recording takes on the capture and engine threads do not allocate", "[take]") {
    const fs::path takes = freshDir();
    auto o = options(takes, "quiet");
    o.bufferSeconds = 0.01; // small enough that later blocks are lost, so the loss path is counted too
    auto made = TakeWriter::create(o);
    REQUIRE(made.has_value());
    TakeWriter& writer = **made;
    const std::vector<float> interleaved(2 * 2000, 0.1f);
    const std::vector<float> plane(2000, 0.1f);
    const std::array<const float*, 2> planes{plane.data(), plane.data()};
    const TakeEvent note = noteOn(5'000'000'100ull, 60);

    // The probe sees this thread's allocations.
    const std::uint64_t probeBefore = testsupport::threadAllocations();
    void* volatile probe = ::operator new(16);
    ::operator delete(probe);
    REQUIRE(testsupport::threadAllocations() == probeBefore + 1);

    const std::uint64_t before = testsupport::threadAllocations();
    for (int i = 0; i < 200; ++i) {
        writer.audioPlanar(planes.data(), 2, 100);
        writer.audioInterleaved(interleaved.data(), 2, 100);
        writer.audioInterleaved(interleaved.data(), 2, 2000); // never fits: lost
        writer.audioGap(10);
        writer.event(note);
    }
    CHECK(testsupport::threadAllocations() == before);
    CHECK(writer.droppedFrames() > 0);
    REQUIRE(writer.stop(6'000'000'000ull).has_value());
}

TEST_CASE("An address too long to keep is refused and reported, never cut", "[take]") {
    const fs::path takes = freshDir();
    auto made = TakeWriter::create(options(takes, "long", 0));
    REQUIRE(made.has_value());
    TakeWriter& writer = **made;
    TakeEvent fits;
    fits.kind = TakeEventKind::Osc;
    fits.hostNs = 1;
    CHECK(fits.setText("/" + std::string(TakeEvent::kTextCapacity - 2, 'a')));
    TakeEvent cut = fits;
    CHECK_FALSE(cut.setText("/" + std::string(TakeEvent::kTextCapacity - 2, 'a') + "b"));
    CHECK(cut.textView() == fits.textView()); // what cutting it would have done
    CHECK(writer.event(fits));
    CHECK_FALSE(writer.event(cut));
    TakeEvent device;
    device.kind = TakeEventKind::Device;
    device.hostNs = 2;
    device.setText("short-id\x1f" + std::string(200, 'n'));
    CHECK(writer.event(device)); // a cut name is harmless
    device.setText(std::string(200, 'i') + "\x1f" "name");
    CHECK_FALSE(writer.event(device));
    writer.service();
    // Already in the header while recording, so a recovered take says it too.
    {
        std::ifstream f(takes / "long" / kHeaderFile);
        CHECK(nlohmann::json::parse(f).at("refusedAddresses") == 2);
    }
    REQUIRE(writer.stop(10).has_value());
    const auto take = loadTake(takes / "long");
    REQUIRE(take.has_value());
    CHECK(take->header.refusedAddresses == 2);
    CHECK(take->events.size() == 2);
}
