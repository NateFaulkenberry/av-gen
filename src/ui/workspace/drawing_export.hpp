#pragma once

// The marked copy of a picture (ADR-3271): what the assistant is sent when the person has drawn on a result. The picture
// (a still, or one frame of a clip) is decoded, the drawings are painted onto it (drawing_logic.hpp), and it is written
// as a PNG beside the project's other references. A clip's clean frame is written too, so the assistant has the picture
// with and without the marks; a still's clean original is the result's own file.
//
// ImGui-free: tests/unit/test_drawing_logic.cpp (stills) and tests/rendering/test_ui_review_pencil.cpp (a clip).

#include "core/error.hpp"
#include "ui/workspace/drawing_logic.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

struct MarkedPicture {
    std::filesystem::path marked;   // the picture with the drawings on it
    std::filesystem::path original; // the picture without them
};

// `source` is the result's image file, or its clip with `frame` the frame drawn on. Writes `<dir>/<stem>-marked.png` (and,
// for a clip, `<dir>/<stem>-clean.png`), creating `dir`.
[[nodiscard]] Result<MarkedPicture> writeMarkedPicture(const std::filesystem::path& source,
                                                       const std::optional<std::int64_t>& frame,
                                                       const std::vector<StrokeData>& strokes,
                                                       const std::filesystem::path& dir, const std::string& stem);

// A file-name-safe stem from a note id ("s-1/n3" -> "s-1-n3").
[[nodiscard]] std::string drawingStem(const std::string& noteId);

} // namespace avgen::ui::workspace
