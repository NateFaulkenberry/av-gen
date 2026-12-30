#pragma once

// Plays a take back through the code that handled it live, one fixed-step frame at a time (ADR-3337..ADR-3339).
// Studio playback, an offline render and a rehearsal all drive this. It opens no capture device and no MIDI input.
//
// A frame of a take is the take played up to it: seeking forwards steps the frames between, and seeking backwards
// loads the project again as it is now, edits made during playback included, and steps from the start.

#include "app/engine.hpp"
#include "app/take_run.hpp"
#include "audio/input_source.hpp"
#include "core/error.hpp"
#include "core/time.hpp"
#include "take/replay_input.hpp"
#include "take/take_reader.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace avgen::app {


struct TakePlayerOptions {
    take::FrameRate rate{60, 1};
    bool useTakeMappings = false; // the take's own mappings instead of the project's (ADR-3337)
};

class TakePlayer {
public:
    // `engine` has the project loaded. It is the player's until `stop`.
    [[nodiscard]] static Result<std::unique_ptr<TakePlayer>> open(Engine& engine, const std::filesystem::path& takeDir,
                                                                 TakePlayerOptions options = {});
    ~TakePlayer();
    TakePlayer(const TakePlayer&) = delete;
    TakePlayer& operator=(const TakePlayer&) = delete;

    // The engine shows frame `frame` of the take when this returns (the last frame, for one past the end).
    [[nodiscard]] Result<void> seek(std::uint64_t frame);
    // Ends playback: held keys let go, every value the take wrote back to the author's, the input as it was.
    void stop();

    [[nodiscard]] std::uint64_t frames() const { return frames_; }
    // The frame the engine shows; 0 before the first seek.
    [[nodiscard]] std::uint64_t frame() const { return next_ == 0 ? 0 : next_ - 1; }
    // The time the engine was last updated with.
    [[nodiscard]] const FrameTime& time() const { return time_; }
    // The take's transport at that frame: whether it was playing, and the song's second it was at.
    [[nodiscard]] bool transportPlaying() const { return playing_; }
    [[nodiscard]] double transportSeconds() const { return run_.position; }

private:
    void useTempo(double bpm); // ADR-3359: what the take was played with
    void restoreTempo();       // the open project's own, from before the take
    struct Timed {
        std::int64_t nanos = 0;
        take::TakeEvent event;
        std::size_t project = 0; // Scene: which of `switches_`
    };
    // Another project the take goes to, with where it stood when it got there.
    struct Switch {
        std::filesystem::path file;
        bool first = false; // the one the take was started in: played as it is loaded now
        nlohmann::json setup;
    };
    TakePlayer(Engine& engine, take::Take taken, TakePlayerOptions options);
    [[nodiscard]] Result<void> begin(); // the project as loaded -> the take's first frame not yet drawn
    [[nodiscard]] Result<void> step();
    void applySetup(const nlohmann::json& setup); // mappings, toggles, values and knobs of the open project
    void showLook(const take::TakeEvent& e);
    std::map<std::string, nlohmann::json> looks_; // ADR-3392: looks whose slots are still being read, by picker
    [[nodiscard]] Result<void> switchTo(const Switch& to);

    Engine& engine_;
    take::Take take_;
    TakePlayerOptions options_;
    std::filesystem::path projectCopy_;
    std::vector<Timed> events_;
    std::unique_ptr<take::WavReader> wav_;
    take::TakeCapture* capture_ = nullptr; // owned by the engine's input
    std::unique_ptr<take::AudioFeeder> feeder_;
    std::unique_ptr<FixedStepClock> clock_;
    TakeRun run_;
    std::set<std::string> written_; // parameters the take has written
    std::uint64_t frames_ = 0;
    std::uint64_t next_ = 0;
    std::size_t nextEvent_ = 0;
    bool playing_ = false; // the take's transport
    double positionBase_ = 0.0;
    std::int64_t playingSince_ = 0;
    bool running_ = false;
    bool opened_ = false; // this player told the engine a take is playing
    Engine::AudioPlace audioBefore_;
    bool liveBefore_ = false;         // live input as it was when the take was opened
    bool liveFromEditBefore_ = false;
    float smoothingBefore_ = 1.0f;
    audio::AudioTempo tempoBefore_;
    std::optional<double> anchorBefore_;
    std::vector<audio::InputSource> sourcesBefore_;
    std::vector<std::uint32_t> mainBefore_;
    std::vector<audio::InputSource> takeSources_; // what the take installed
    std::vector<std::uint32_t> takeMain_;
    bool keepCopy_ = false;
    std::vector<Switch> switches_;
    std::unique_ptr<Engine::ProjectPlace> place_; // the first project's, once the take has left it
    bool away_ = false;                           // another project is open
    FrameTime time_{};
    double renderTime_ = 0.0;                     // as live: the song's second while it plays, running on when it stops
};

} // namespace avgen::app
