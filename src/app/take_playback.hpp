#pragma once

// Watching a take in Studio (ADR-3337): the take player kept to the clock, with what was heard that night -- the take's
// recording, or, for a take with no recorded input, the project's song. Play and Stop only; no UI here.

#include "app/take_player.hpp"
#include "audio/audio_player.hpp"
#include "core/error.hpp"
#include "core/time.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace avgen::app {

class Engine;

struct TakePlaybackOptions {
    // Test seams. Unset: the steady clock, and the speakers.
    std::function<double()> now; // seconds
    audio::AudioPlayer::Output output = audio::AudioPlayer::Output::Speakers;
};

class TakePlayback {
public:
    // `engine` has the project loaded and no live input; it is the take's until `stop`, which leaves its transport
    // where it was and playing if it was.
    [[nodiscard]] static Result<std::unique_ptr<TakePlayback>> start(Engine& engine,
                                                                     const std::filesystem::path& takeDir,
                                                                     TakePlaybackOptions options = {});
    ~TakePlayback(); // stops
    TakePlayback(const TakePlayback&) = delete;
    TakePlayback& operator=(const TakePlayback&) = delete;

    // Once a frame, in place of the engine's own tick and update: brings the engine to where the take is now.
    // False when the take has ended or cannot go on (`problem`), and it has then been stopped.
    [[nodiscard]] bool service();
    void stop();

    [[nodiscard]] bool playing() const { return player_ != nullptr; }
    [[nodiscard]] const std::string& name() const { return name_; }
    [[nodiscard]] const std::string& problem() const { return problem_; }
    // Seconds into the performance, and how long it is: the count-in is not part of either.
    [[nodiscard]] double seconds() const;
    [[nodiscard]] double length() const;
    // The frame the engine was last updated with.
    [[nodiscard]] FrameTime time() const;
    [[nodiscard]] bool hasSound() const { return audio_ != nullptr || songFile_ != nullptr; }
    // What is heard: the recording's player, or the song's.
    [[nodiscard]] audio::AudioPlayer* sound() { return audio_ != nullptr ? audio_.get() : song_.get(); }

private:
    TakePlayback() = default;
    [[nodiscard]] double clock() const;
    void followSong(); // the song's player, kept to the take's transport

    TakePlaybackOptions options_;
    std::unique_ptr<TakePlayer> player_;
    std::unique_ptr<audio::AudioPlayer> audio_;
    bool recorded_ = false;                             // the take has a recording: that is all that is heard
    std::unique_ptr<audio::AudioPlayer> song_;          // the project's song, for a take with none
    std::shared_ptr<const audio::AudioFile> songFile_;  // what `song_` holds; a switch of project changes it
    Engine* engine_ = nullptr;
    bool playingBefore_ = false; // the project's transport before the take
    double positionBefore_ = 0.0;
    std::string name_;
    std::string problem_;
    double startAt_ = 0.0; // where the performance begins in the take
    double length_ = 0.0;  // the whole take
    double began_ = 0.0;   // the clock at `startAt_`
    FrameTime time_{};
};

} // namespace avgen::app
