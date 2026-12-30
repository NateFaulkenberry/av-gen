#pragma once

// The audio file a rendered video carries (ADR-3240): the song's own file when the project plays exactly that, and
// otherwise a file of what the project plays -- several clips, one that was moved, trimmed, faded or turned down, or contact
// sounds under it (ADR-3241).

#include "core/error.hpp"

#include <filesystem>

namespace avgen::app {

class Engine;
struct ContactSounds;

// Names the file for as long as the video needs it; one that was made for the video goes with this.
class RenderAudio {
public:
    RenderAudio() = default;
    ~RenderAudio();
    RenderAudio(RenderAudio&& other) noexcept;
    RenderAudio& operator=(RenderAudio&& other) noexcept;
    RenderAudio(const RenderAudio&) = delete;
    RenderAudio& operator=(const RenderAudio&) = delete;

    // Empty when the project has nothing to hear. `sounds`: those of its contacts, null for none.
    [[nodiscard]] static Result<RenderAudio> of(const Engine& engine, const ContactSounds* sounds = nullptr);
    // A temporary file made for this video by somebody else: it goes with this.
    [[nodiscard]] static RenderAudio adopt(std::filesystem::path file) {
        RenderAudio out;
        out.file_ = std::move(file);
        out.made_ = true;
        return out;
    }
    [[nodiscard]] const std::filesystem::path& file() const { return file_; }
    [[nodiscard]] bool made() const { return made_; }

private:
    std::filesystem::path file_;
    bool made_ = false;
};

} // namespace avgen::app
