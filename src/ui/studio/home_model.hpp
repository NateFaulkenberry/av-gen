#pragma once

// Home's data (ADR-2275, ADR-3453): what Studio shows when no project is open. ImGui-free.
//
// Built from the person's recent projects (app::RecentFiles: missing ones kept and marked, to find or to remove). One
// pure function, `buildHome`, so the drawing code has nothing to decide. Nothing here reads a project.

#include "app/recent_files.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::studio {

struct RecentCard {
    std::filesystem::path file;
    std::string name;            // the project's name, with its folder when two share a name
    std::string location;        // the folder, with the home folder shown as ~
    std::string lastOpened;      // "yesterday", "3 days ago", "1 Dec", "" when unknown
    bool missing = false;        // the file is not on this machine now: Locate... and Remove instead of Open
    std::string missingText;     // "Not found: the drive or folder may have moved"
};

struct HomeOptions {
    std::int64_t now = 0;                    // seconds since the Unix epoch
    std::filesystem::path home;              // the person's home folder, for "~"
    bool manualOnly = false;                 // agents off: no "Describe a world"
    // Whether a recent entry's file is here; defaults to app::RecentFiles::presence (a stat).
    std::function<app::RecentPresence(const app::RecentEntry&)> presence;
};

struct HomeModel {
    std::vector<RecentCard> recent; // newest first; empty at a first start
    bool describe = false;          // "Describe a world...": there are assistants to do it
};

[[nodiscard]] HomeModel buildHome(const std::vector<app::RecentEntry>& recent, const HomeOptions& options);

// "just now", "5 minutes ago", "3 hours ago", "yesterday", "4 days ago", else the day ("1 Dec", with its year when
// that is another one); "" for unknown or a time in the future.
[[nodiscard]] std::string lastOpenedText(std::optional<std::int64_t> when, std::int64_t now);
// The path with the home folder written as ~.
[[nodiscard]] std::string displayLocation(const std::filesystem::path& folder, const std::filesystem::path& home);

} // namespace avgen::ui::studio
