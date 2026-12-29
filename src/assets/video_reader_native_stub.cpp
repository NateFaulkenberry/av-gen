// Video reading for platforms without AVFoundation: opening fails with a message the viewer shows.
// Compiled only when not APPLE (src/CMakeLists.txt).

#include "assets/video_reader.hpp"

#ifndef __APPLE__

namespace avgen::assets {

Result<std::unique_ptr<VideoReader>> openVideoReader(const std::filesystem::path& file) {
    return fail("video: playing '{}' needs the native backend, which is not available on this platform", file.string());
}

Result<audio::AudioFile> readClipAudio(const std::filesystem::path& file, const std::atomic<bool>& /*cancel*/) {
    return fail("video: playing the sound of '{}' needs the native backend, which is not available on this platform",
                file.string());
}

} // namespace avgen::assets

#endif // !__APPLE__
