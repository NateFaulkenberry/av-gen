#pragma once

#include "core/error.hpp"

#include <filesystem>

namespace avgen::platform {

// Moves a file or folder to the Trash, where the person can put it back from.
[[nodiscard]] Result<void> moveToTrash(const std::filesystem::path& path);

} // namespace avgen::platform
