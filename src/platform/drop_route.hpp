#pragma once

// ADR-3412: which window a file handed to the app belongs to. SDL names the window a file was dropped on; a file Finder
// opens (a double click, the Dock icon) comes with no window, and is the main window's: the first one made.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace avgen::platform {

// `live` holds the open windows' ids, the main window's first. None: a window that has closed.
[[nodiscard]] inline std::optional<std::size_t> dropWindow(std::uint32_t windowId, std::span<const std::uint32_t> live) {
    if (windowId == 0) {
        return live.empty() ? std::nullopt : std::optional<std::size_t>(0);
    }
    for (std::size_t i = 0; i < live.size(); ++i) {
        if (live[i] == windowId) {
            return i;
        }
    }
    return std::nullopt;
}

} // namespace avgen::platform
