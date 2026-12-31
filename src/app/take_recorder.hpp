#pragma once

// Records what is being played into a take (ADR-3335, ADR-3336): the input audio of every channel, the MIDI and OSC
// messages as they arrive, the transport, and in the header the state a replay starts from (ADR-3337).
//
// Only a person records. Nothing but the app's own controls may make one of these: no tool, script or command line
// does. It opens no device; it records what the engine already hears.

#include "audio/input_tap.hpp"
#include "control/midi.hpp"
#include "control/osc.hpp"
#include "core/error.hpp"
#include "params/look_picker.hpp"
#include "take/take_writer.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app {

class Engine;

// The live smoothing is the engine's, not a parameter: the name a take keeps it under.
inline constexpr std::string_view kSmoothingPath = "live/smoothing";

struct TakeRecorderOptions {
    std::filesystem::path takesDir; // "": `takes` beside the project file
    std::string name;               // a take of that name is never overwritten
    double countInSeconds = 3.0;    // ADR-3336: `setup.startAt`, where the performance starts
    // Test seams: the host clock (default: the MIDI host clock), and no writer thread.
    std::function<std::uint64_t()> now;
    bool startThread = true;
};

class TakeRecorder final : private audio::InputTap {
public:
    // Starts recording what `engine` hears. The take has sound only if live input is on now (`hasAudio`; the app says
    // so before it starts). `engine` must outlive the recorder.
    [[nodiscard]] static Result<std::unique_ptr<TakeRecorder>> start(Engine& engine, TakeRecorderOptions options);
    ~TakeRecorder() override; // stops
    TakeRecorder(const TakeRecorder&) = delete;
    TakeRecorder& operator=(const TakeRecorder&) = delete;

    // Ends the take and puts it on disk. Nothing more is recorded after it, whether or not it succeeded.
    [[nodiscard]] Result<void> stop();

    [[nodiscard]] bool recording() const { return recording_; }
    [[nodiscard]] bool hasAudio() const { return sampleRate_ != 0; }
    [[nodiscard]] const std::filesystem::path& directory() const { return writer_->directory(); }
    [[nodiscard]] double seconds() const;
    // The sound recorded so far, as bytes of the take's audio file; the rest of a take is small beside it.
    [[nodiscard]] std::uint64_t audioBytes() const {
        return stampSample_.load(std::memory_order_relaxed) * channels_ * 3; // 24-bit
    }
    [[nodiscard]] bool failed() const { return !switchProblem_.empty() || writer_->failed(); }
    [[nodiscard]] std::string problem() const { return !switchProblem_.empty() ? switchProblem_ : writer_->problem(); }

    // The control hub's calls, on the engine thread.
    void midi(const control::MidiMessage& message);
    void osc(const control::OscMessage& message);
    void beatMark(int beatsAfterBarStart); // the player marked the live beat
    // A value a person moved in Perform: what it became, at the time it did. `path` is a parameter's, or
    // `kSmoothingPath`.
    void moved(std::string_view path, std::span<const float> values);
    void frame(); // once a frame: the transport, a switch of project, the devices and the clock stamps

private:
    TakeRecorder(Engine& engine, TakeRecorderOptions options);
    void tapPlanar(const float* const* channels, std::uint32_t channelCount, std::uint32_t frames,
                   std::uint32_t sampleRate, std::uint64_t lost) noexcept override;
    void tapInterleaved(const float* samples, std::uint32_t channelCount, std::uint32_t frames,
                        std::uint32_t sampleRate) noexcept override;
    // The frames to write as silence before a block of `frames`: `lost`, or the time no input arrived in.
    [[nodiscard]] std::uint64_t silenceBefore(std::uint32_t frames, std::uint64_t lost, std::uint64_t now) const noexcept;
    void arrived(std::uint64_t frames, std::uint64_t now) noexcept;
    void event(take::TakeEvent e, std::uint64_t hostNs);
    // Where what is performed stands in the open project: what a replay starts a project from.
    [[nodiscard]] nlohmann::json projectSetup() const;
    // Another project was opened: keeps which, and its setup, beside the events.
    void switched(std::uint64_t hostNs);
    void looks(std::uint64_t hostNs); // ADR-3392: the look pickers' changes since the last frame

    Engine& engine_;
    TakeRecorderOptions options_;
    std::unique_ptr<take::TakeWriter> writer_;
    std::uint64_t startNs_ = 0;
    std::uint32_t sampleRate_ = 0;
    std::uint32_t channels_ = 0;
    bool recording_ = false;

    // The capture thread's, and `stop`'s once the tap is off.
    std::uint64_t samples_ = 0;
    std::uint64_t arrivedNs_ = 0;
    // The last (sample, host time) pair, for the engine thread: odd while it is being written.
    std::atomic<std::uint32_t> stampTurn_{0};
    std::atomic<std::uint64_t> stampSample_{0};
    std::atomic<std::uint64_t> stampNs_{0};

    std::uint64_t stampedNs_ = 0; // the last Clock line's time
    bool framed_ = false;
    double tempo_ = 0.0; // the typed live tempo last written (0 none)
    bool playing_ = false;
    double position_ = 0.0;
    double rate_ = 1.0;
    std::uint64_t positionNs_ = 0;
    std::filesystem::path first_;   // the project the take was started in
    std::filesystem::path project_; // the one open at the last frame
    int switches_ = 0;
    std::string switchProblem_;
    std::uint64_t switchedAt_ = 0;
    std::vector<std::string> devices_; // id and name by slot
    std::map<std::string, params::Look> looks_; // by picker, as last written
};

} // namespace avgen::app
