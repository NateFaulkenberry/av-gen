#pragma once

// ADR-3360: a rehearsal plays made-up notes into a private copy of a project and says what each one did. The copy is an
// offline render engine; the notes reach it where a take's do (TakeRun), so velocity, mapping and chains are the live
// code. No device, no file of the person's, nothing of the open session.

#include "app/rehearsal_sound.hpp"
#include "app/take_run.hpp"
#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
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

// One short playing to draw: its events from 0, and the frames wanted of it.
struct RehearsalTake {
    std::string name; // strongest, all-keys, hidden or clip, and "-without" for the same instant with nothing played
    std::vector<RehearsalEvent> events;
    double soundStart = 0.0;
    double start = 0.0; // the first frame drawn
    int frames = 1;
    double fps = kRehearsalFps;
    int width = 0; // 0: the width asked for
};

// A key judged in the `hidden` take: the frame that shows it, and the keys that move the same targets.
struct RehearsalProbe {
    std::vector<int> keys; // the first is the one pressed
    int frame = 0;
    // What it moves, it moves only through other signals, which may have had nothing to say at that frame.
    bool indirect = false;
};

struct RehearsalPictures {
    std::vector<RehearsalTake> takes;
    std::vector<RehearsalProbe> probes;
    std::vector<int> notJudged; // keys whose targets no probe stands for
};

struct RehearsalReport {
    nlohmann::json report;                    // the answer's `rehearsal`
    RehearsalPictures pictures;                // what to draw; no takes: nothing changed, so there is nothing to see
    std::shared_ptr<const RehearsalSound> sound;
    // Pictures not started by then are left out and named; the pair at the strongest moment is always drawn.
    std::chrono::steady_clock::time_point drawBy;
};

// How long a rehearsal takes before it answers with what it has, unless the request says (`maxSeconds`).
inline constexpr double kRehearsalBudgetSeconds = 60.0;
// How far through, 0..1, and what is being done, in words for whoever waits.
using RehearsalSaid = std::function<void(double, const std::string&)>;

// Leaves out the takes from `from` on, and says which by name (without the "-without" twins).
std::vector<std::string> leaveOut(RehearsalPictures& pictures, std::size_t from);

// The CPU half: loads `project` twice (with the notes and without them) and compares. `request` is the tool's arguments.
// Stops with an error as soon as `stop` is set.
[[nodiscard]] Result<RehearsalReport> analyseRehearsal(const std::filesystem::path& project, const nlohmann::json& request,
                                                       const std::atomic<bool>* stop, const RehearsalSaid& said = {});

// Memory this machine can give without swapping, and what a rehearsal asks for before it loads anything.
[[nodiscard]] std::uint64_t availableMemoryBytes();
inline constexpr std::uint64_t kRehearsalMemoryBytes = 3ull << 30;
void setRehearsalAvailableMemoryForTest(std::uint64_t bytes); // 0: measure

// How different two pictures of one size are: the share of pixels in which any channel differs by more than 8/255.
[[nodiscard]] Result<double> pictureDifference(const std::filesystem::path& a, const std::filesystem::path& b);

// Where a value that was moving steadily is still one or two frames later: the frames of the stops. An eased stop slows
// first, and a cut jumps; neither is one. `values` is one per frame at kRehearsalFps.
[[nodiscard]] std::vector<std::size_t> hardStops(const std::vector<float>& values);

// Where a take's frames are written, under the job's folder.
[[nodiscard]] std::filesystem::path rehearsalTakeDir(const std::filesystem::path& staging, const std::string& take);

// The end of a rehearsal's pictures, on a worker of its own, never the frame thread: the takes' frames under `staging`
// are compared, measured and put together, stills are written beside `picture`, and `report` says what they show. A
// frame that is missing is said, never passed over.
struct ConcludedPictures {
    std::string error;
    nlohmann::json report;
    std::vector<std::filesystem::path> files; // beside `picture`, which the host writes itself
    std::thread::id ranOn;
};
[[nodiscard]] std::future<ConcludedPictures> concludePictures(nlohmann::json report, RehearsalPictures pictures,
                                                              std::filesystem::path staging,
                                                              std::filesystem::path picture);

} // namespace avgen::app
