#pragma once

// Plays an AudioFile through the default output device via miniaudio (ADR-003). The real-time
// callback only copies samples, applies volume, advances an atomic play-head and feeds the
// AnalysisStream. Position is derived from the play-head frame index, never wall time.

#include "audio/analysis_stream.hpp"
#include "audio/audio_file.hpp"
#include "core/error.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace avgen::audio {

class AudioPlayer {
public:
    // `Pulled` opens no device: whoever holds it takes the samples with `pull`, which is what the device would do.
    enum class Output : std::uint8_t { Speakers, Pulled };
    explicit AudioPlayer(Output output = Output::Speakers);
    ~AudioPlayer();
    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    // Installs a source and (re)creates the output device at the file's sample rate. Playback is
    // stopped and the position reset to 0. Passing nullptr releases the device.
    [[nodiscard]] Result<void> setSource(std::shared_ptr<const AudioFile> file);
    [[nodiscard]] std::shared_ptr<const AudioFile> source() const;
    [[nodiscard]] bool hasSource() const;

    [[nodiscard]] Result<void> play();
    void pause();
    void stop(); // pause + seek 0
    [[nodiscard]] bool isPlaying() const;
    [[nodiscard]] bool atEnd() const;

    // ADR-2885: call from the owning thread, about once a frame. If the system's default output changed since the device
    // was opened, reopens on the new default and keeps the playhead and the playing state. True when it reopened (or tried).
    bool followDefaultOutput();

    void seekFrames(std::uint64_t frame);
    void seekSeconds(double seconds);
    [[nodiscard]] std::uint64_t positionFrames() const;
    [[nodiscard]] double positionSeconds() const;
    [[nodiscard]] double durationSeconds() const;
    [[nodiscard]] std::uint32_t sampleRate() const;

    // ADR-3525: at the song's end, go on from this frame in the same block, so that a loop over the song's end has no gap.
    // Nobody is told: the position goes back. Nothing, or a frame outside the song: it ends. A new source forgets it.
    void setWrap(std::optional<std::uint64_t> frame);

    void setVolume(float volume); // 0..1 linear, clamped
    [[nodiscard]] float volume() const;

    // Silences what this player puts out without touching its volume, position or analysis stream: the song while a clip
    // in the review viewer sounds (ADR-3379).
    void setHushed(bool hushed);
    [[nodiscard]] bool hushed() const;
    // How far the speakers are behind `positionFrames`, from the device's own buffer (0 with no device).
    [[nodiscard]] double latencySeconds() const;

    // The next samples of a `Pulled` player, interleaved stereo.
    void pull(std::span<float> stereo);

    // Sounds under the song (ADR-3241): a mono track at the source's sample rate, for the speakers only -- the analysis
    // stream below never hears it. Null takes it away; so does a new source.
    void setUnder(std::shared_ptr<const std::vector<float>> track);
    void setUnderGain(float gain);
    [[nodiscard]] bool hasUnder() const;

    // Mono samples at the source sample rate, stamped with discontinuities on seek/setSource.
    [[nodiscard]] AnalysisStream& analysisStream();

    // Device-level information for the UI.
    [[nodiscard]] std::uint32_t deviceSampleRate() const;
    [[nodiscard]] std::string deviceName() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace avgen::audio
