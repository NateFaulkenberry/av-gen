#pragma once

// The review viewer's clip sound (ADR-3379): the sound track of the clip on screen, in time with its ClipPlayer's picture.
//
// It has its own audio::AudioPlayer, so nothing of the project's is involved: the system's default output (the one the
// song plays on, followed when it changes), no analysis, no transport. The track is decoded whole on a thread of its own,
// started when the clip is first offered; until it is ready the picture plays and the sound joins it.
//
// THE CLOCK. The picture's clock starts and leads the sound: a play or a seek puts the sound where the picture is. From
// then on the sound is never touched, since a skip or a change of speed is heard; the picture follows it
// (ClipPlayer::followSound), so a device that runs a little fast or slow never parts them. A device that stops taking
// samples stops being followed and the picture runs on.
//
// UI thread: everything except the decode. `sync` once per frame, after the player's `pump`.

#include "audio/audio_player.hpp"
#include "ui/kit/clip_player.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <thread>

namespace avgen::ui::kit {

class ClipSound {
public:
    // Makes the output the first time a clip sounds. Null: clips are silent.
    using MakeOutput = std::function<std::unique_ptr<audio::AudioPlayer>()>;
    MakeOutput makeOutput;

    ClipSound() = default;
    ~ClipSound();
    ClipSound(const ClipSound&) = delete;
    ClipSound& operator=(const ClipSound&) = delete;

    // `clip`: the clip whose sound is wanted (null: none shown). `audible`: it may be heard now. `now`: the pump's clock.
    void sync(ClipPlayer* clip, bool audible, double now);
    // Lets the output go (no clip shown).
    void stop();
    // The clip `file` is let go: its decoded track with it.
    void forget(const std::filesystem::path& file);
    void clear(); // stop, and forget every track

    // The clip's sound is playing.
    [[nodiscard]] bool sounding() const { return output_ != nullptr && output_->isPlaying(); }
    // The output (null until a clip first sounds).
    [[nodiscard]] audio::AudioPlayer* output() const { return output_.get(); }
    // `file`'s track is decoded (or has failed): nothing more to wait for.
    [[nodiscard]] bool ready(const std::filesystem::path& file) const;
    // `file`'s decoded track (null until it is ready, and when there is none).
    [[nodiscard]] std::shared_ptr<const audio::AudioFile> track(const std::filesystem::path& file) const;

private:
    struct Track {
        ~Track();
        std::atomic<bool> cancel{false};
        std::atomic<bool> done{false};
        std::shared_ptr<const audio::AudioFile> file; // written by `thread` before `done`
        std::thread thread;
    };
    Track& trackFor(const std::filesystem::path& file);
    void silence();

    std::map<std::filesystem::path, std::unique_ptr<Track>> tracks_;
    std::unique_ptr<audio::AudioPlayer> output_;
    double retryAt_ = 0.0; // after an output that would not open
    // What the output is playing: the clip, and its jump count when the sound was last placed.
    const ClipPlayer* placed_ = nullptr;
    std::uint64_t placedJumps_ = 0;
    std::uint64_t lastPosition_ = 0; // the output's position, and when it last moved
    double movedAt_ = 0.0;
};

} // namespace avgen::ui::kit
