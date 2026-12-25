#pragma once

// Sounds that lie under a song (ADR-3241): one mono track as long as the piece, made once, from a list of short sounds
// and the song they are under.
//
// It is made whole and not voice by voice as it plays, so a play, a scrub and a render have the same samples. The song
// is read and never changed: `addUnder` is the only place the two meet, for the player and for a video alike.
//
// A sound's level is settled once, as it starts, and nothing turns it up or down after that. So a sound rings out as it
// would in a room, and nothing pumps with the music.

#include "audio/audio_file.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace avgen::audio {

struct UnderLevels {
    float below = 12.0f;  // dB a sound is under the song's level around its start
    float floor = 15.0f;  // dB under the whole song's level: a moment quieter than this counts as this
    float alone = -30.0f; // dBFS (RMS) a sound has when there is no song, or a silent one
};

// How loud a song is around each moment: RMS over a second, every 10 ms, all channels together; and over the whole of it,
// its silences left out.
class SongLevel {
public:
    SongLevel() = default; // no song
    explicit SongLevel(const AudioFile& song);
    // dBFS (RMS) for the loudest part of a sound that starts at `at`.
    [[nodiscard]] float under(double at, const UnderLevels& levels = {}) const;
    [[nodiscard]] bool silent() const { return around_.empty(); }

private:
    std::vector<float> around_; // dBFS, every 10 ms
    float whole_ = 0.0f;
};

class UnderTrack {
public:
    UnderTrack(std::uint32_t sampleRate, std::uint64_t frames, SongLevel song = {}, UnderLevels levels = {});

    // Puts a sound at `at` seconds; `trim` dB is what it is moved from its level, up to 0. One that is cut short at `until`
    // fades out before it; 0 lets it end by itself. In order of time: one that starts while others of its group sound is
    // lower, so that together they stay under the song.
    void add(double at, std::span<const float> sound, float trim = 0.0f, double until = 0.0, std::size_t group = 0);

    [[nodiscard]] std::vector<float> take() && { return std::move(samples_); }

private:
    std::uint32_t rate_;
    std::vector<float> samples_;
    SongLevel song_;
    UnderLevels levels_;
    std::vector<std::pair<std::int64_t, std::size_t>> ends_; // of those still sounding, and their groups
};

// One sample of the song with the track under it. Where the two together would clip it is the track that gives way.
[[nodiscard]] inline float addUnder(float song, float under) {
    const float most = song > 1.0f ? song : 1.0f;
    const float least = song < -1.0f ? song : -1.0f;
    const float both = song + under;
    return both > most ? most : (both < least ? least : both);
}

// The song with the track under it on its first two channels; the track alone when there is no song. The track has the
// song's sample rate.
[[nodiscard]] AudioFile withUnder(const AudioFile* song, std::span<const float> under, std::uint32_t sampleRate);

// The track beside a song that is playing. `mix` is for the audio callback: it allocates nothing and waits for nobody.
// Everything else is one other thread's.
class UnderPlayback {
public:
    // Null lets the one that plays fade out. A new one fades in from wherever the song is.
    void set(std::shared_ptr<const std::vector<float>> track);
    void setGain(float gain) { gain_.store(gain, std::memory_order_relaxed); }
    [[nodiscard]] bool has() const { return on_.load(std::memory_order_relaxed); }

    // Adds the track from `frame` on to `frames` of stereo the song has been written to; `volume` is what the song was
    // multiplied by.
    void mix(float* stereo, std::uint32_t frames, std::uint64_t frame, float volume) noexcept;

private:
    std::shared_ptr<const std::vector<float>> now_;
    std::vector<std::pair<std::uint64_t, std::shared_ptr<const std::vector<float>>>> before_; // until the callback is done with them
    std::atomic<const std::vector<float>*> track_{nullptr};
    std::atomic<bool> on_{false};
    std::atomic<float> gain_{1.0f};
    std::atomic<std::uint64_t> mixes_{0}; // odd while one is under way
    const std::vector<float>* playing_ = nullptr; // the callback's own
    float level_ = 0.0f;
};

} // namespace avgen::audio
