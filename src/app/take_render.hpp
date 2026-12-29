#pragma once

// What a render needs of a take (ADR-3340): the engine brought through it frame by frame, and the sound that goes with
// the picture. No GPU here; RenderJob draws what the engine holds.

#include "app/take_player.hpp"
#include "audio/audio_file.hpp"
#include "core/error.hpp"
#include "core/time.hpp"
#include "take/take_reader.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>

namespace avgen::app {

class Engine;

class TakeRender {
public:
    // Reads the take and refuses a missing or damaged one. Times below are the performance's: 0 is where it begins,
    // after the count-in.
    [[nodiscard]] static Result<std::unique_ptr<TakeRender>> open(const std::filesystem::path& takeDir, double fps);
    ~TakeRender();

    [[nodiscard]] double length() const;
    // The frames of the take before the performance's frame at `seconds`: played, and not kept.
    [[nodiscard]] std::uint64_t framesBefore(double seconds) const;
    // Brings `engine` to the next frame of the take, the first call to its first. `engine` has the project loaded, and
    // is the take's from the first call until this goes.
    [[nodiscard]] Result<FrameTime> next(Engine& engine);

    // The sound of the whole performance, to `out` (a WAV): the take's main channels, `offsetMs` earlier for an
    // instrument whose sound arrived late, with `song` mixed in wherever the take's transport was playing it. False,
    // and nothing written, when there is neither.
    [[nodiscard]] Result<bool> writeSound(const audio::AudioFile* song, double offsetMs,
                                          const std::filesystem::path& out) const;

private:
    TakeRender() = default;

    std::filesystem::path dir_;
    take::Take take_;
    take::FrameRate rate_{60, 1};
    double fps_ = 60.0;
    double startAt_ = 0.0;
    std::uint64_t frame_ = 0;
    std::unique_ptr<TakePlayer> player_;
};

} // namespace avgen::app
