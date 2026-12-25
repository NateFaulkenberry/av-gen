#pragma once

// The sounds of a piece's contacts (ADR-3241): one track for the whole of it, made off the main thread from a contact
// scan (ADR-3233), the scene's rules and the song it lies under. A video carries that track and Studio plays it beside
// the song, so a play, a scrub and a render sound the same.

#include "app/contact_scan.hpp"
#include "audio/audio_player.hpp"
#include "contact/rules.hpp"
#include "core/error.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace avgen::audio {
class AudioFile;
}

namespace avgen::app {

class Engine;

// Whether a contact of this project could be heard: a rule plays a sound and the switch is on.
[[nodiscard]] bool contactsSound(const Engine& engine);
// What the track is multiplied by: 0 when it is switched off.
[[nodiscard]] float contactSoundGain(const Engine& engine);

// Everything a track is made from, taken on the engine's thread. The copy of the project goes with it.
struct ContactSoundSource {
    std::filesystem::path project;
    ContactScanKey key;
    double seconds = 0.0; // from 0 to here
    std::shared_ptr<const audio::AudioFile> song; // null: none
    ContactSoundSource() = default;
    ~ContactSoundSource();
    ContactSoundSource(const ContactSoundSource&) = delete;
    ContactSoundSource& operator=(const ContactSoundSource&) = delete;
};
[[nodiscard]] Result<std::shared_ptr<const ContactSoundSource>> contactSoundSource(Engine& engine, double fps, double seconds);

struct ContactSounds {
    std::shared_ptr<const ContactScan> scan;
    std::shared_ptr<const std::vector<float>> under; // mono, from 0 s, before the project's own level
    std::uint32_t sampleRate = 0;                    // the song's
    std::size_t played = 0;
};
// On any thread. Null when `progress` stopped it.
[[nodiscard]] Result<std::shared_ptr<const ContactSounds>> makeContactSounds(const ContactSoundSource& source,
                                                                             const ContactScanProgress& progress = {});
// The track of a scan that is already made.
[[nodiscard]] ContactSounds contactSoundsOf(std::shared_ptr<const ContactScan> scan, const audio::AudioFile* song);

// A render's: made in the background from the moment it begins, while the renderer warms up.
class ContactSoundWork {
public:
    ContactSoundWork() = default;
    ~ContactSoundWork();
    ContactSoundWork(const ContactSoundWork&) = delete;
    ContactSoundWork& operator=(const ContactSoundWork&) = delete;

    // Does nothing when no contact of the project can be heard. `seconds`: how far the render goes.
    [[nodiscard]] Result<void> begin(Engine& engine, double fps, double seconds);
    [[nodiscard]] bool ready() const;
    // Waits for it. Null when there is nothing to hear.
    [[nodiscard]] Result<std::shared_ptr<const ContactSounds>> take();

private:
    std::atomic<bool> stop_{false};
    std::future<Result<std::shared_ptr<const ContactSounds>>> made_;
};

// Studio's: keeps the track of the project as it now is beside the song. After an edit it waits until nothing has
// changed for a second, makes the track again in the background, and is silent until then. An edit that is only of the
// switch or the level keeps the track there is.
class ContactSoundPreview {
public:
    enum class State : std::uint8_t {
        None,   // no rule plays a sound
        Off,    // switched off
        Making, // silent until it is made
        Ready,
        Failed,
    };
    // `alone` makes the player for a piece with no song; a test gives one without a device.
    using MakePlayer = std::function<std::unique_ptr<audio::AudioPlayer>()>;
    explicit ContactSoundPreview(MakePlayer alone = [] { return std::make_unique<audio::AudioPlayer>(); }) : makeAlone_(std::move(alone)) {}
    ~ContactSoundPreview();
    ContactSoundPreview(const ContactSoundPreview&) = delete;
    ContactSoundPreview& operator=(const ContactSoundPreview&) = delete;

    // Once a frame, on the engine's thread. `now` is any clock in seconds.
    void update(Engine& engine, double now);
    [[nodiscard]] State state() const { return state_; }
    [[nodiscard]] bool working() const { return job_ != nullptr; } // on a track, or on whether one is needed
    [[nodiscard]] const std::string& error() const { return error_; }
    [[nodiscard]] const std::shared_ptr<const ContactSounds>& sounds() const { return sounds_; }
    [[nodiscard]] audio::AudioPlayer* alone() const { return alone_.get(); } // null while there is a song

private:
    struct Made {
        std::shared_ptr<const ContactSounds> sounds; // null with no error: stopped, or `same`
        std::string error;
        std::uint64_t print = 0;
        bool same = false;
    };
    struct Job {
        ContactScanKey key;
        std::atomic<bool> stop{false};
        std::atomic<bool> differs{false};
        std::future<Made> made;
    };
    void start(Engine& engine);
    void finish(Engine& engine);
    void drop(Engine& engine);
    void playAlone(Engine& engine, float gain); // under no song there is no player to be beside

    State state_ = State::None;
    std::string error_;
    std::shared_ptr<const ContactSounds> sounds_;
    std::uint64_t print_ = 0; // of the project `sounds_` were made from
    ContactScanKey madeFor_, seen_;
    bool any_ = false; // `madeFor_` holds something
    double changedAt_ = 0.0;
    std::unique_ptr<Job> job_;
    MakePlayer makeAlone_;
    std::unique_ptr<audio::AudioPlayer> alone_;
};

} // namespace avgen::app
