#pragma once

// The projects kept as test files under tests/fixtures/, for the cases that walk every one of them.
//
// `AVGEN_PRIVATE_CORPUS`, when set, names one more folder of projects to walk (a person's own, never in the repository),
// so a local run can cover more than the fixtures do.

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace avgen::testsupport {

inline nlohmann::json projectDocument(const std::filesystem::path& file) {
    std::ifstream in(file);
    return nlohmann::json::parse(in, nullptr, false);
}

// Made to be played: the project's own `sonic.live` (ADR-1025, opening it turns live input on).
inline bool isLiveProject(const std::filesystem::path& file) {
    const auto doc = projectDocument(file);
    if (!doc.is_object()) {
        return false;
    }
    const auto sonic = doc.find("sonic");
    return sonic != doc.end() && sonic->is_object() && sonic->value("live", false);
}

// True when every scene file the project names is on this machine. A few fixtures' scenes are written by a script beside
// them and are not committed.
inline bool projectSceneIsHere(const std::filesystem::path& file) {
    const auto doc = projectDocument(file);
    if (!doc.is_object() || !doc.contains("assets") || !doc["assets"].is_object()) {
        return true;
    }
    const auto& scene = doc["assets"].value("scene", nlohmann::json{});
    const auto path = scene.is_object() ? scene.value("path", nlohmann::json{}) : scene;
    const auto inner = path.is_object() ? path.value("path", nlohmann::json{}) : path;
    return !inner.is_string() || std::filesystem::exists(file.parent_path() / inner.get<std::string>());
}

#ifdef AVGEN_SOURCE_DIR
// Every `avgen-project` file, sorted. Folders whose names start with `_` are scratch and are skipped.
inline std::vector<std::filesystem::path> fixtureProjects() {
    std::vector<std::filesystem::path> roots{std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures"};
    if (const char* own = std::getenv("AVGEN_PRIVATE_CORPUS"); own != nullptr && *own != '\0') {
        roots.emplace_back(own);
    }
    std::vector<std::filesystem::path> out;
    for (const auto& root : roots) {
        for (auto it = std::filesystem::recursive_directory_iterator(root); it != std::filesystem::recursive_directory_iterator(); ++it) {
            if (it->path().filename().string().starts_with("_")) {
                if (it->is_directory()) {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (!it->is_regular_file() || it->path().extension() != ".json") {
                continue;
            }
            const auto doc = projectDocument(it->path());
            if (doc.is_object() && doc.value("format", nlohmann::json{}) == "avgen-project") {
                out.push_back(it->path());
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}
#endif

} // namespace avgen::testsupport
