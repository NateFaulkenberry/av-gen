#pragma once

// Whether a reference, as a project writes it, is to a file in the project's assets folder. By the words alone: the file
// and the folder may both be missing.

#include <filesystem>
#include <string>

namespace avgen::assets {

[[nodiscard]] inline bool inAssetsFolder(const std::string& written, const std::filesystem::path& assetsFolder) {
    if (written.starts_with("asset://project/")) {
        return true;
    }
    const std::filesystem::path file = std::filesystem::path(written).lexically_normal();
    if (file.is_relative()) {
        return !file.empty() && *file.begin() == "assets";
    }
    const std::filesystem::path inside =
        assetsFolder.empty() ? std::filesystem::path() : file.lexically_relative(assetsFolder.lexically_normal());
    return !inside.empty() && *inside.begin() != "..";
}

} // namespace avgen::assets
