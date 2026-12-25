#pragma once

// The audio file a rendered video carries (ADR-3240): the song's own file when the project plays exactly that, and
// otherwise a file of what the project plays -- several clips, or one that was moved, trimmed, faded or turned down.

#include "core/error.hpp"

#include <filesystem>

namespace avgen::app {

class Engine;

// Names the file for as long as the video needs it; one that was made for the video goes with this.
class RenderAudio {
public:
    RenderAudio() = default;
    ~RenderAudio();
    RenderAudio(RenderAudio&& other) noexcept;
    RenderAudio& operator=(RenderAudio&& other) noexcept;
    RenderAudio(const RenderAudio&) = delete;
    RenderAudio& operator=(const RenderAudio&) = delete;

    // Empty when the project has no audio.
    [[nodiscard]] static Result<RenderAudio> of(const Engine& engine);
    [[nodiscard]] const std::filesystem::path& file() const { return file_; }
    [[nodiscard]] bool made() const { return made_; }

private:
    std::filesystem::path file_;
    bool made_ = false;
};

} // namespace avgen::app
