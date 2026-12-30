#include "ui/workspace/drawing_export.hpp"

#include "assets/image.hpp"
#include "assets/video_reader.hpp"
#include "core/project_folder.hpp"

#include <algorithm>

namespace avgen::ui::workspace {

namespace fs = std::filesystem;

std::string drawingStem(const std::string& noteId) {
    std::string out = "drawing-";
    for (const char c : noteId) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
        out += ok ? c : '-';
    }
    return out;
}

Result<MarkedPicture> writeMarkedPicture(const fs::path& source, const std::optional<std::int64_t>& frame,
                                         const std::vector<StrokeData>& strokes, const fs::path& dir,
                                         const std::string& stem) {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
    MarkedPicture out;
    std::error_code ec;
    if (auto there = projectFolderThere(dir.parent_path()); !there) {
        return std::unexpected(there.error());
    }
    fs::create_directories(dir, ec);
    if (frame) {
        auto reader = assets::openClipReader(source);
        if (!reader) {
            return std::unexpected(reader.error());
        }
        auto picture = assets::readVideoFrame(**reader, static_cast<std::uint64_t>(std::max<std::int64_t>(0, *frame)));
        if (!picture) {
            return std::unexpected(picture.error());
        }
        width = picture->width;
        height = picture->height;
        rgba = std::move(picture->rgba);
        out.original = dir / (stem + "-clean.png");
        if (auto w = assets::writePng(out.original, width, height, rgba); !w) {
            return std::unexpected(w.error());
        }
    } else {
        auto image = assets::loadImage(source, true);
        if (!image) {
            return std::unexpected(image.error());
        }
        if (image->bytesPerPixel() != 4 || !image->valid()) {
            return std::unexpected(Error{"the picture is not an 8-bit image"});
        }
        width = image->width;
        height = image->height;
        rgba = std::move(image->data);
        out.original = source;
    }
    paintStrokes(rgba, width, height, strokes);
    out.marked = dir / (stem + "-marked.png");
    if (auto w = assets::writePng(out.marked, width, height, rgba); !w) {
        return std::unexpected(w.error());
    }
    return out;
}

} // namespace avgen::ui::workspace
