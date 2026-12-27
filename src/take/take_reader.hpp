#pragma once

// Reads takes back, and makes an unfinished one usable after a crash (ADR-3335).

#include "take/take_format.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace avgen::take {

struct Take {
    std::filesystem::path directory;
    TakeHeader header;
    std::vector<TakeEvent> events; // in the order they were written
    std::size_t badLines = 0;      // lines that were not events
};

// A finished (or recovered) take. Refuses an unfinished one and says it can be recovered.
[[nodiscard]] Result<Take> loadTake(const std::filesystem::path& takeDir);

// Finishes a take that was cut short: drops a half-written last line, repairs the audio's length from the file, and
// marks it recovered. Refuses one that is still being recorded. A finished take is returned as it is.
[[nodiscard]] Result<Take> recoverTake(const std::filesystem::path& takeDir);

struct TakeSummary {
    std::string name;
    std::string state;
    double seconds = 0.0;
};
// The takes under `<project>/takes`, by name. Folders that are not takes are left out.
[[nodiscard]] std::vector<TakeSummary> listTakes(const std::filesystem::path& takesDir);

} // namespace avgen::take
