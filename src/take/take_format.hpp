#pragma once

// A take (ADR-3335): what a person played, kept as inputs on one clock, not as pictures. A folder
// `<project>/takes/<name>/` holding
//
//   take.json    the header: state, clock origin, audio layout, and the setup at the start of the take
//   events.log   one JSON object per line, appended as they happen: MIDI, OSC, transport, clock stamps, gaps
//   audio.wav    24-bit PCM, every input channel, before input gain (absent in a take with no audio input)
//
// This file is the data and its text form. TakeWriter records it, take_reader reads and recovers it.

#include "control/midi.hpp"
#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::take {

inline constexpr int kTakeVersion = 1;
inline constexpr const char* kTakeFormat = "avgen-take";
inline constexpr const char* kHeaderFile = "take.json";
inline constexpr const char* kEventsFile = "events.log";
inline constexpr const char* kAudioFile = "audio.wav";

// Set: a value a person moved in the app with the mouse or trackpad (a Perform slider), as the value it became.
// Look (ADR-3392): one slot of a look a look picker brought, one line per slot, so that playback shows the looks that were
// seen instead of choosing again. text is the picker, the slot and the option ('\x1f' between); args are the transition in
// seconds, the slots of this look still to come, and the number of a range slot.
enum class TakeEventKind : std::uint8_t { Midi, Osc, Transport, Scene, Device, Clock, Gap, Tempo, BeatMark, Set, Look };
enum class TransportAction : std::uint8_t { Play, Pause, Stop, Seek, LoopOn, LoopOff };

// One thing that happened. Plain data of a fixed size, so it crosses from the engine thread to the writer without
// allocating. Which fields mean something depends on `kind`.
struct TakeEvent {
    static constexpr std::size_t kTextCapacity = 128;
    static constexpr std::size_t kMaxArgs = 8;

    TakeEventKind kind = TakeEventKind::Midi;
    std::uint64_t hostNs = 0;            // the MIDI host clock (sonic::hostNowNs); unused by Gap
    control::MidiMessage midi{};         // Midi: as drained, before NRPN decoding; its device is the slot
    TransportAction action = TransportAction::Play; // Transport
    double position = 0.0;               // Transport: seconds. Tempo: the transport's BPM, 0 when cleared. BeatMark: beats after the bar's start
    std::uint64_t sample = 0;            // Clock: the input frame that arrived at hostNs. Gap: where it starts
    std::uint64_t frames = 0;            // Gap: how many frames of silence stand for lost input
    std::uint16_t slot = 0;              // Device: the input's device slot
    std::uint8_t argCount = 0;           // Osc, Set
    std::array<float, kMaxArgs> args{};  // Osc: the numeric arguments. Set: the components
    std::array<char, kTextCapacity> text{}; // Osc: address. Set: the parameter's path. Scene: name. Device: id, '\x1f', name

    bool truncated = false;              // `text` was cut: the writer refuses an address or device id that was

    // False when `value` did not fit and was cut.
    bool setText(std::string_view value);
    [[nodiscard]] std::string_view textView() const;
};

struct TakeHeader {
    std::string name;
    std::string state = "recording"; // recording, complete, recovered, failed
    std::uint64_t startHostNs = 0;   // the take's time zero on the MIDI host clock
    std::uint64_t endHostNs = 0;     // when it stopped (0 while unknown)
    std::uint32_t sampleRate = 0;    // 0 with no audio
    std::uint32_t channels = 0;      // 0 with no audio
    std::uint64_t frames = 0;        // audio frames written
    std::uint64_t events = 0;        // lines written to events.log
    std::uint64_t droppedFrames = 0; // input lost; each loss is a gap of silence in the file
    std::uint64_t droppedEvents = 0;
    // OSC addresses (or device ids) too long to keep. A cut one could name something else, so it is not recorded.
    std::uint64_t refusedAddresses = 0;
    std::uint64_t clippedSamples = 0; // input beyond full scale, which 24-bit cannot hold
    std::string problem;              // why it failed, in words for the person
    nlohmann::json setup = nlohmann::json::object(); // ADR-3335: the state playback starts from

    [[nodiscard]] bool hasAudio() const { return channels > 0 && sampleRate > 0; }
    [[nodiscard]] double seconds() const;
};

[[nodiscard]] nlohmann::json headerToJson(const TakeHeader& header);
[[nodiscard]] Result<TakeHeader> headerFromJson(const nlohmann::json& j);
// One line, without the newline.
[[nodiscard]] std::string eventToLine(const TakeEvent& event);
// Nothing for a line that is not an event this version knows.
[[nodiscard]] std::optional<TakeEvent> eventFromLine(std::string_view line);

// Writes the header beside the old one and renames it over, so a crash leaves one of the two.
[[nodiscard]] Result<void> writeHeader(const std::filesystem::path& takeDir, const TakeHeader& header);

// Letters, digits, spaces, '_' and '-', not starting with a space, at most 64 characters.
[[nodiscard]] bool validTakeName(std::string_view name);

// Where a host time falls in the take (ADR-3337). The audio sample count is the master clock: the recorder stamps
// (sample, host time) pairs about once a second, and host times between stamps are interpolated, which also takes
// out the difference between the device's clock and the host's. With no audio the host clock is the take's clock.
class TakeClock {
public:
    TakeClock() = default;
    TakeClock(const TakeHeader& header, const std::vector<TakeEvent>& events);
    // Nanoseconds from the start of the take, never negative.
    [[nodiscard]] std::int64_t nanos(std::uint64_t hostNs) const;

private:
    struct Point {
        std::uint64_t hostNs = 0;
        std::uint64_t sample = 0;
    };
    std::vector<Point> points_; // strictly increasing in both
    std::uint64_t startHostNs_ = 0;
    std::uint32_t sampleRate_ = 0;
};

} // namespace avgen::take
