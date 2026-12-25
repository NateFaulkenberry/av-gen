#include "app/render_audio.hpp"

#include "app/engine.hpp"
#include "audio/arrangement.hpp"

#include <atomic>
#include <fmt/format.h>
#include <unistd.h>
#include <utility>

namespace avgen::app {

RenderAudio::~RenderAudio() {
    if (made_) {
        std::error_code ec;
        std::filesystem::remove(file_, ec);
    }
}

RenderAudio::RenderAudio(RenderAudio&& other) noexcept
    : file_(std::exchange(other.file_, {})), made_(std::exchange(other.made_, false)) {}

RenderAudio& RenderAudio::operator=(RenderAudio&& other) noexcept {
    std::swap(file_, other.file_);
    std::swap(made_, other.made_);
    return *this;
}

Result<RenderAudio> RenderAudio::of(const Engine& engine) {
    RenderAudio out;
    const auto playing = engine.audioFile();
    if (playing == nullptr || playing->frameCount() == 0) {
        return out;
    }
    const auto& clips = engine.audioClips();
    if (clips.size() == 1 && clips.front() == audio::AudioClip{.file = clips.front().file}) {
        out.file_ = clips.front().file;
        return out;
    }
    static std::atomic<unsigned> serial{0};
    std::error_code ec;
    const std::filesystem::path folder = std::filesystem::temp_directory_path(ec);
    if (ec) {
        return fail("no folder for the video's audio: {}", ec.message());
    }
    out.file_ = folder / fmt::format("avgen-video-audio-{}-{}.wav", ::getpid(), serial++);
    out.made_ = true; // from here: a half-written one goes too
    if (auto r = playing->writeWav(out.file_); !r) {
        return fail("the video's audio could not be written: {}", r.error().message);
    }
    return out;
}

} // namespace avgen::app
