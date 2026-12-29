#pragma once

// The small copies the automatic clean-up leaves of older pictures (ADR-3385): where they are and what they are called.
// The clean-up writes them; the results panel and `output.list` look for them when the picture itself is gone.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::assets {

inline constexpr std::string_view kSmallCopies = ".avgen/studio/kept"; // in the project's folder
// `path` and `clip` are relative to the project, with '/' between their parts.
[[nodiscard]] std::string smallCopyName(std::string_view path);                  // of a picture
[[nodiscard]] std::string markedCopyStem(std::string_view clip);                 // how the names of a clip's marked moments begin
[[nodiscard]] std::string markedCopyName(std::string_view clip, double seconds); // of a marked moment of a clip
// The moment a marked copy's file name carries, in milliseconds; none for any other name.
[[nodiscard]] std::optional<std::int64_t> markedCopyTime(const std::filesystem::path& file);

// The small copies kept of `file`, absolute: one of a picture, or a clip's marked moments in order. Reads the disk.
[[nodiscard]] std::vector<std::string> smallCopiesOf(const std::filesystem::path& project, const std::filesystem::path& file);

} // namespace avgen::assets
