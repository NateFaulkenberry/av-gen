#include "assets/video_reader.hpp"

#include <algorithm>
#include <cctype>
#include <string>

namespace avgen::assets {

Result<VideoFrame> readVideoFrame(VideoReader& reader, std::uint64_t index) {
    if (auto s = reader.seek(index); !s) {
        return std::unexpected(s.error());
    }
    auto frame = reader.readNext();
    if (!frame) {
        return std::unexpected(frame.error());
    }
    if (!frame->has_value()) {
        return fail("video: frame {} is past the end of the file", index);
    }
    return std::move(**frame);
}

bool isVideoFile(const std::filesystem::path& file) {
    std::string ext = file.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".mp4" || ext == ".mov";
}

} // namespace avgen::assets
