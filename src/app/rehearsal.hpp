#pragma once

// ADR-3360: a rehearsal plays made-up notes into a private copy of a project and says what each one did. The copy is an
// offline render engine; the notes reach it where a take's do (TakeRun), so velocity, mapping and chains are the live
// code. No device, no file of the person's, nothing of the open session.

#include "app/rehearsal_sound.hpp"
#include "app/take_run.hpp"
#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace avgen::take {
class TakeCapture;
}

namespace avgen::app {

class Engine;

inline constexpr double kRehearsalFps = 60.0;
inline constexpr double kRehearsalMaxSeconds = 150.0;

struct RehearsalEvent {
    double at = 0.0; // seconds from the start
    std::uint8_t status = 0x90, data1 = 0, data2 = 0;
};

// The made-up playing of one engine. Events are delivered as the picture plays: a frame that jumps ahead (a render
// looking at a later instant) delivers nothing, and going back starts the playing over.
class RehearsalInput {
public:
    // `sound` (none: silence) is heard from `soundStart` seconds into its loop, by a live project only.
    explicit RehearsalInput(std::vector<RehearsalEvent> events, std::shared_ptr<const RehearsalSound> sound = nullptr,
                            double soundStart = 0.0);
    // `engine` must outlive nothing of this: the engine keeps the input alive.
    static void install(Engine& engine, std::shared_ptr<RehearsalInput> input);

private:
    void advance(Engine& engine, double seconds);
    void hear(Engine& engine);

    std::vector<RehearsalEvent> events_; // by time
    TakeRun run_;
    std::size_t next_ = 0;
    double last_ = 0.0;
    std::shared_ptr<const RehearsalSound> sound_;
    double soundStart_ = 0.0;
    take::TakeCapture* capture_ = nullptr; // the engine's input owns it
    std::uint64_t fed_ = 0;                // sound frames delivered
};

struct RehearsalReport {
    nlohmann::json report;                    // the answer's `rehearsal`
    std::vector<RehearsalEvent> captureEvents; // the playing around the strongest moment, from 0
    double captureSeconds = 0.0;               // the strongest moment in that playing
    std::shared_ptr<const RehearsalSound> sound;
    double captureSoundStart = 0.0;            // where in the sound that playing begins
};

// The CPU half: loads `project` twice (with the notes and without them) and compares. `request` is the tool's arguments.
// Stops with an error as soon as `stop` is set.
[[nodiscard]] Result<RehearsalReport> analyseRehearsal(const std::filesystem::path& project, const nlohmann::json& request,
                                                       const std::atomic<bool>* stop);

// Memory this machine can give without swapping, and what a rehearsal asks for before it loads anything.
[[nodiscard]] std::uint64_t availableMemoryBytes();
inline constexpr std::uint64_t kRehearsalMemoryBytes = 3ull << 30;
void setRehearsalAvailableMemoryForTest(std::uint64_t bytes); // 0: measure

// How different two pictures of one size are: the share of pixels in which any channel differs by more than 8/255.
[[nodiscard]] Result<double> pictureDifference(const std::filesystem::path& a, const std::filesystem::path& b);

// Where a value that was moving steadily is still one or two frames later: the frames of the stops. An eased stop slows
// first, and a cut jumps; neither is one. `values` is one per frame at kRehearsalFps.
[[nodiscard]] std::vector<std::size_t> hardStops(const std::vector<float>& values);

// The end of a rehearsal's pictures: the one without the notes copied to `beside`, and both decoded and compared. On a
// worker of its own, never the frame thread: decoding two full pictures there drops frames.
struct ComparedPictures {
    std::string error;               // empty: done
    std::optional<double> differing; // none: the pictures could not be compared
    std::thread::id ranOn;
};
[[nodiscard]] std::future<ComparedPictures> comparePictures(std::filesystem::path with, std::filesystem::path without,
                                                            std::filesystem::path beside);

} // namespace avgen::app
