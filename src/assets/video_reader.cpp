#include "assets/video_reader.hpp"

#include "assets/image.hpp"
#include "scene/scene_types.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>

namespace avgen::assets {

namespace {

// "frame_000042" -> "frame_" and 6 digits; no digits at the end -> nothing.
bool splitFrameName(const std::string& stem, std::string& prefix, std::size_t& digits) {
    std::size_t at = stem.size();
    while (at > 0 && std::isdigit(static_cast<unsigned char>(stem[at - 1])) != 0) {
        --at;
    }
    if (at == stem.size()) {
        return false;
    }
    prefix = stem.substr(0, at);
    digits = stem.size() - at;
    return true;
}

class SequenceReader final : public VideoReader {
public:
    SequenceReader(std::vector<std::filesystem::path> frames, VideoStreamInfo info)
        : frames_(std::move(frames)), info_(info) {}
    [[nodiscard]] const VideoStreamInfo& info() const override { return info_; }
    [[nodiscard]] Result<void> seek(std::uint64_t index) override {
        next_ = std::min<std::uint64_t>(index, frames_.size() - 1);
        return {};
    }
    // Every frame of a sequence stands alone: each is a keyframe, none is disposable, so `dropDisposable` changes nothing.
    [[nodiscard]] Result<bool> readNext(VideoFrame& frame, bool /*dropDisposable*/) override {
        if (next_ >= frames_.size()) {
            return false;
        }
        auto image = loadImage(frames_[next_], false);
        if (!image) {
            return std::unexpected(image.error());
        }
        if (image->format == scene::TextureFormat::Rgba32Float) {
            return fail("clip: {} is a float image", frames_[next_].string());
        }
        frame.width = image->width;
        frame.height = image->height;
        frame.index = next_++;
        frame.rgba = std::move(image->data);
        return true;
    }

private:
    std::vector<std::filesystem::path> frames_;
    VideoStreamInfo info_;
    std::uint64_t next_ = 0;
};

} // namespace

bool isSequenceFrame(const std::filesystem::path& file) {
    std::string ext = file.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::string prefix;
    std::size_t digits = 0;
    return ext == ".png" && splitFrameName(file.stem().string(), prefix, digits);
}

Result<std::unique_ptr<VideoReader>> openClipReader(const std::filesystem::path& file) {
    if (!isSequenceFrame(file)) {
        return openVideoReader(file);
    }
    std::string prefix;
    std::size_t digits = 0;
    (void)splitFrameName(file.stem().string(), prefix, digits);
    const std::filesystem::path dir = file.parent_path();
    std::vector<std::filesystem::path> frames;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        std::string p;
        std::size_t d = 0;
        if (entry.path().extension() == file.extension() && splitFrameName(entry.path().stem().string(), p, d) &&
            p == prefix && d == digits) {
            frames.push_back(entry.path());
        }
    }
    if (frames.empty()) {
        return fail("clip: no frames next to {}", file.string());
    }
    std::sort(frames.begin(), frames.end());
    VideoStreamInfo info;
    info.frames = frames.size();
    info.fps = 30.0;
    info.keyframes.resize(frames.size()); // every frame stands alone
    for (std::size_t i = 0; i < frames.size(); ++i) {
        info.keyframes[i] = i;
    }
    {
        std::ifstream in(dir / "avgen-render.json");
        const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
        if (doc.is_object() && doc.contains("request") && doc["request"].is_object()) {
            const double fps = doc["request"].value("fps", 0.0);
            if (fps > 0.0) {
                info.fps = fps;
            }
        }
    }
    info.durationSeconds = static_cast<double>(info.frames) / info.fps;
    auto first = loadImage(frames.front(), false);
    if (!first) {
        return std::unexpected(first.error());
    }
    info.width = first->width;
    info.height = first->height;
    return std::unique_ptr<VideoReader>(std::make_unique<SequenceReader>(std::move(frames), info));
}

Result<VideoFrame> readVideoFrame(VideoReader& reader, std::uint64_t index) {
    if (auto s = reader.seek(index); !s) {
        return std::unexpected(s.error());
    }
    VideoFrame frame;
    auto read = reader.readNext(frame, false);
    if (!read) {
        return std::unexpected(read.error());
    }
    if (!*read) {
        return fail("video: frame {} is past the end of the file", index);
    }
    return frame;
}

bool isVideoFile(const std::filesystem::path& file) {
    std::string ext = file.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".mp4" || ext == ".mov";
}

} // namespace avgen::assets
