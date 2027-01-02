#include "api/project_places.hpp"

#include "ai/file_access.hpp"

#include <system_error>

namespace avgen::api {

namespace fs = std::filesystem;

bool sharedPlace(const fs::path& folder) {
    return ai::tooWideForAgents(folder, ai::sharedFolders(ai::currentFileAccessEnv({})));
}

std::vector<fs::path> projectPlaces(const fs::path& folder) {
    if (folder.empty()) {
        return {};
    }
    if (!sharedPlace(folder)) {
        return {folder};
    }
    std::vector<fs::path> out;
    std::error_code ec;
    for (const char* name : {"art", "assets", "audio", "entities", "looks", "references", "renders", "reports", "scenes", "shaders", "takes"}) {
        const fs::path place = folder / name;
        if (fs::is_directory(fs::symlink_status(place, ec))) {
            out.push_back(place);
        }
    }
    return out;
}

} // namespace avgen::api
