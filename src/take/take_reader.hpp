#pragma once

// Reads takes back, and makes an unfinished one usable after a crash (ADR-3335).

#include "take/take_format.hpp"

#include <filesystem>
#include <functional>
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
    bool sound = false;
};
// The takes under `<project>/takes`, by name. Folders that are not takes are left out.
[[nodiscard]] std::vector<TakeSummary> listTakes(const std::filesystem::path& takesDir);

// Finishes every take under `takesDir` that was cut short (a crash, a failed write) and that nothing is recording.
void recoverCutTakes(const std::filesystem::path& takesDir);

// Whether something is recording the take now.
[[nodiscard]] bool takeBeingRecorded(const std::filesystem::path& takeDir);

// A new name for a take: its folder and its description. Never over another take; refused while it is recorded.
[[nodiscard]] Result<std::filesystem::path> renameTake(const std::filesystem::path& takeDir, const std::string& name);

// Removes a take through `trash` (the platform's Trash). Refused while it is recorded, and for a folder that is not a
// take.
[[nodiscard]] Result<void> trashTake(const std::filesystem::path& takeDir,
                                     const std::function<Result<void>(const std::filesystem::path&)>& trash);

// "4:12", "1:02:07".
[[nodiscard]] std::string takeTimeText(double seconds);

} // namespace avgen::take
