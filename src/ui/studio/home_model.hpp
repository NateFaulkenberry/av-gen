#pragma once

// Home's data (ADR-2275; plan §3, A1 §4.4): what Studio shows when no project is open. ImGui-free.
//
// Built from the person's recent projects (app::RecentFiles: missing ones kept and marked, with Locate and Remove),
// the examples index (app/examples.*: readiness, why-unavailable text, hidden entries stay hidden, Live/Offline/All)
// and the "Start here" cards. One pure function, `buildHome`, so the drawing code has nothing to decide.

#include "app/examples.hpp"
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
    std::string lastOpened;      // "yesterday", "3 days ago", "" when unknown
    bool missing = false;        // the file is not on this machine now: Locate... and Remove instead of Open
    std::string missingText;     // "Not found: the drive or folder may have moved"
};

struct ContinueCard {
    std::filesystem::path file;
    std::string name;
    std::string lastOpened;
};

enum class ExampleFilter : std::uint8_t { All, Live, Offline };
[[nodiscard]] const char* exampleFilterName(ExampleFilter filter);

struct ExampleCard {
    std::size_t index = 0;       // into the examples list
    std::string name;
    std::string description;
    std::string category;
    bool live = false;
    app::ExampleReadiness readiness = app::ExampleReadiness::Ready;
    std::string status;          // "", "No audio", "Needs generating", "Missing files"
    std::string tooltip;         // app::exampleTooltip: what is missing and the command that makes it
    bool canStart = false;       // "Start a project from this"
    bool canOpen = false;        // "Open example" (in place, with the Example banner)
    std::string unavailableReason; // why the two above are off
};

struct ExampleGroup {
    std::string category;
    std::vector<ExampleCard> cards;
};

struct StartHereCard {
    std::string id;     // "describe", "example", "basics"
    std::string title;
    std::string body;
};

struct HomeOptions {
    std::int64_t now = 0;                    // seconds since the Unix epoch
    std::filesystem::path home;              // the person's home folder, for "~"
    std::filesystem::path projectsLocation;  // where New project puts projects
    ExampleFilter filter = ExampleFilter::All;
    bool manualOnly = false;                 // agents off: no "Describe a world"
    // Whether a recent entry's file is here; defaults to app::RecentFiles::presence (a stat).
    std::function<app::RecentPresence(const app::RecentEntry&)> presence;
};

struct HomeModel {
    std::optional<ContinueCard> continueCard; // the newest present recent project
    std::vector<RecentCard> recent;
    std::vector<ExampleGroup> examples;
    std::size_t exampleCount = 0;             // shown under the filter
    std::vector<StartHereCard> startHere;
    bool firstRun = false;                    // no recent projects at all
    std::string firstRunText;                 // what a project is, and where they go
};

[[nodiscard]] HomeModel buildHome(const std::vector<app::RecentEntry>& recent,
                                  const std::vector<app::ExampleInfo>& examples, const HomeOptions& options);

// "just now", "5 minutes ago", "3 hours ago", "yesterday", "4 days ago", else the date ("2026-10-02"); "" for
// unknown or a time in the future.
[[nodiscard]] std::string lastOpenedText(std::optional<std::int64_t> when, std::int64_t now);
// The path with the home folder written as ~.
[[nodiscard]] std::string displayLocation(const std::filesystem::path& folder, const std::filesystem::path& home);

} // namespace avgen::ui::studio
