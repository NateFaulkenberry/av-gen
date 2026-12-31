#include "ui/studio/home_model.hpp"

#include "app/project_package.hpp"
#include "ui/ui_logic.hpp"

#include <ctime>
#include <map>

namespace avgen::ui::studio {

namespace fs = std::filesystem;

std::string lastOpenedText(std::optional<std::int64_t> when, std::int64_t now) {
    if (!when || *when > now) {
        return {};
    }
    const std::int64_t age = now - *when;
    const auto n = [](std::int64_t v, const char* unit) {
        return std::to_string(v) + " " + unit + (v == 1 ? "" : "s") + " ago";
    };
    if (age < 60) {
        return "just now";
    }
    if (age < 3600) {
        return n(age / 60, "minute");
    }
    if (age < 86400) {
        return n(age / 3600, "hour");
    }
    if (age < 2 * 86400) {
        return "yesterday";
    }
    if (age < 7 * 86400) {
        return n(age / 86400, "day");
    }
    const std::time_t t = static_cast<std::time_t>(*when);
    std::tm tm{};
    if (localtime_r(&t, &tm) == nullptr) {
        return {};
    }
    char buffer[16];
    if (std::strftime(buffer, sizeof buffer, "%Y-%m-%d", &tm) == 0) {
        return {};
    }
    return buffer;
}

std::string displayLocation(const fs::path& folder, const fs::path& home) {
    if (!home.empty()) {
        const fs::path rel = folder.lexically_normal().lexically_relative(home.lexically_normal());
        if (!rel.empty() && *rel.begin() != "..") {
            return rel == "." ? std::string("~") : "~/" + app::package::composed(rel.generic_string());
        }
    }
    return app::package::composed(folder.generic_string());
}

HomeModel buildHome(const std::vector<app::RecentEntry>& recent, const HomeOptions& options) {
    HomeModel m;
    const auto presence = options.presence ? options.presence
                                           : std::function<app::RecentPresence(const app::RecentEntry&)>(
                                                 &app::RecentFiles::presence);

    // Recent: every entry, the missing ones marked. Two projects with one name are told apart by their folders.
    std::map<std::string, int> names;
    for (const app::RecentEntry& e : recent) {
        ++names[app::package::shownName(e.path)];
    }
    std::vector<fs::path> folders;
    for (const app::RecentEntry& e : recent) {
        folders.push_back(app::package::shownFolder(e.path));
    }
    const std::vector<std::string> folderLabels = uniqueFileLabels(folders);
    for (std::size_t i = 0; i < recent.size(); ++i) {
        const app::RecentEntry& e = recent[i];
        RecentCard c;
        c.file = e.path;
        c.name = app::package::shownName(e.path);
        if (names[c.name] > 1) {
            c.name += " (" + folderLabels[i] + ")";
        }
        c.location = displayLocation(app::package::shownFolder(e.path), options.home);
        c.lastOpened = lastOpenedText(e.lastOpened, options.now);
        c.missing = presence(e) == app::RecentPresence::Missing;
        if (c.missing) {
            c.missingText = "Not found: the drive or folder may have moved";
        } else if (!m.continueCard) {
            m.continueCard = ContinueCard{c.file, c.name, c.lastOpened};
        }
        m.recent.push_back(std::move(c));
    }
    m.firstRun = recent.empty();
    if (m.firstRun) {
        m.firstRunText = "A project is one item in Finder that holds your world, its music, its assets and its results. "
                         "You choose where each one lives when you create it.";
    }

    // Start here.
    if (!options.manualOnly) {
        m.startHere.push_back({"describe", "Describe a world",
                               "Start a new project and say what you want; the assistant builds it with you."});
    }
    m.startHere.push_back({"basics", "Learn the basics", "What a project is, the workspaces, and how to perform."});
    return m;
}

} // namespace avgen::ui::studio
