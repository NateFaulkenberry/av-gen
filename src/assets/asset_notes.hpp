#pragma once

// What somebody has recorded about an asset file (open faults, measured cost): plain text beside it, as
// `<file name>.notes.txt`. It is information about the file, never an instruction, and it goes where the file goes.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace avgen::assets {

inline constexpr std::size_t kNotesMaxBytes = 4096;

[[nodiscard]] std::filesystem::path notesFileOf(const std::filesystem::path& asset);

struct Notes {
    std::string text;       // at most kNotesMaxBytes, cut between characters
    bool truncated = false;
    bool isText = true;     // false: not UTF-8 text, and `text` is empty
};
[[nodiscard]] Notes notesFrom(std::string_view bytes);
// Nothing when there is no such file.
[[nodiscard]] std::optional<Notes> readNotes(const std::filesystem::path& notesFile);
// How a tool hands a note over.
[[nodiscard]] nlohmann::json notesAnswer(const Notes& notes);

} // namespace avgen::assets
