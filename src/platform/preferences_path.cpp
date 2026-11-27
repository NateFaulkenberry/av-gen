#include "platform/preferences_path.hpp"

#include "core/log.hpp"

namespace avgen::platform {

std::optional<std::filesystem::path> preferencesOverride(const char* value) {
    if (value == nullptr || value[0] == '\0') {
        return std::nullopt;
    }
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::absolute(std::filesystem::path(value), ec);
    if (ec) {
        log::warn("{}={}: not a usable path ({}); no preferences folder this run", kPrefsDirEnv, value, ec.message());
        return std::filesystem::path{};
    }
    dir = dir.lexically_normal();
    std::filesystem::create_directories(dir, ec);
    if (ec || !std::filesystem::is_directory(dir, ec)) {
        log::warn("{}={}: cannot make it a folder; no preferences folder this run", kPrefsDirEnv, dir.string());
        return std::filesystem::path{};
    }
    return dir;
}

} // namespace avgen::platform
