#include "ui/studio/home_model.hpp"

#include "ui/ui_logic.hpp"

#include <ctime>
#include <map>
#include <utility>

namespace avgen::ui::studio {

namespace fs = std::filesystem;

const char* exampleFilterName(ExampleFilter filter) {
    switch (filter) {
    case ExampleFilter::All: return "all";
    case ExampleFilter::Live: return "live";
    case ExampleFilter::Offline: return "offline";
    }
    return "all";
}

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
            return rel == "." ? std::string("~") : "~/" + rel.generic_string();
        }
    }
    return folder.generic_string();
}

namespace {

ExampleCard cardFor(const app::ExampleInfo& ex, std::size_t index) {
    const app::ExampleStatus status = app::exampleStatus(ex);
    ExampleCard c;
    c.index = index;
    c.name = ex.name;
    c.description = ex.description;
    c.category = ex.category;
    c.live = ex.live;
    c.readiness = status.readiness;
    c.tooltip = app::exampleTooltip(ex, status);
    switch (status.readiness) {
    case app::ExampleReadiness::Ready:
        c.canStart = c.canOpen = true;
        break;
    case app::ExampleReadiness::NoAudio:
        c.status = "No audio";
        c.canStart = c.canOpen = true; // it opens, silent
        break;
    case app::ExampleReadiness::Unavailable:
        c.status = ex.generate.empty() ? "Missing files" : "Needs generating";
        c.unavailableReason = ex.generate.empty()
                                  ? std::string("Its files are not on this machine")
                                  : "Its files have not been generated yet: run " + ex.generate;
        break;
    }
    return c;
}

} // namespace

HomeModel buildHome(const std::vector<app::RecentEntry>& recent, const std::vector<app::ExampleInfo>& examples,
                    const HomeOptions& options) {
    HomeModel m;
    const auto presence = options.presence ? options.presence
                                           : std::function<app::RecentPresence(const app::RecentEntry&)>(
                                                 &app::RecentFiles::presence);

    // Recent: every entry, the missing ones marked. Two projects with one name are told apart by their folders.
    std::map<std::string, int> names;
    for (const app::RecentEntry& e : recent) {
        ++names[e.path.stem().string()];
    }
    std::vector<fs::path> folders;
    for (const app::RecentEntry& e : recent) {
        folders.push_back(e.path.parent_path());
    }
    const std::vector<std::string> folderLabels = uniqueFileLabels(folders);
    for (std::size_t i = 0; i < recent.size(); ++i) {
        const app::RecentEntry& e = recent[i];
        RecentCard c;
        c.file = e.path;
        c.name = e.path.stem().string();
        if (names[c.name] > 1) {
            c.name += " (" + folderLabels[i] + ")";
        }
        c.location = displayLocation(e.path.parent_path(), options.home);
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
        m.firstRunText = "A project is a folder that holds your world, its music, its assets and its results. New "
                         "projects go in " +
                         displayLocation(options.projectsLocation, options.home) + ".";
    }

    // Examples: hidden ones stay hidden; categories in the order they first appear in the index.
    std::vector<std::string> order;
    std::map<std::string, std::vector<ExampleCard>> byCategory;
    for (std::size_t i = 0; i < examples.size(); ++i) {
        const app::ExampleInfo& ex = examples[i];
        if (ex.hidden) {
            continue;
        }
        if ((options.filter == ExampleFilter::Live && !ex.live) ||
            (options.filter == ExampleFilter::Offline && ex.live)) {
            continue;
        }
        if (!byCategory.contains(ex.category)) {
            order.push_back(ex.category);
        }
        byCategory[ex.category].push_back(cardFor(ex, i));
        ++m.exampleCount;
    }
    for (const std::string& category : order) {
        m.examples.push_back(ExampleGroup{category, std::move(byCategory[category])});
    }

    // Start here.
    if (!options.manualOnly) {
        m.startHere.push_back({"describe", "Describe a world",
                               "Start a new project and say what you want; the assistant builds it with you."});
    }
    m.startHere.push_back(
        {"example", "Start from an example", "Pick one below and make it your own project."});
    m.startHere.push_back({"basics", "Learn the basics", "What a project is, the workspaces, and how to perform."});
    return m;
}

} // namespace avgen::ui::studio
