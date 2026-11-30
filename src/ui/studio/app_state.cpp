#include "ui/studio/app_state.hpp"

#include <algorithm>
#include <utility>

namespace avgen::ui::studio {

using nlohmann::json;
namespace fs = std::filesystem;

const char* appPhaseName(AppPhase phase) {
    switch (phase) {
    case AppPhase::Booting: return "booting";
    case AppPhase::Home: return "home";
    case AppPhase::Opening: return "opening";
    case AppPhase::Project: return "project";
    }
    return "booting";
}

const char* bannerKindName(BannerKind kind) {
    switch (kind) {
    case BannerKind::Scratch: return "scratch";
    case BannerKind::ReadOnly: return "readOnly";
    case BannerKind::Example: return "example";
    case BannerKind::Degraded: return "degraded";
    case BannerKind::Warnings: return "warnings";
    }
    return "scratch";
}

namespace {

const json& member(const json& object, const char* key) {
    static const json kNull = nullptr;
    if (!object.is_object()) {
        return kNull;
    }
    const auto it = object.find(key);
    return it == object.end() ? kNull : *it;
}

bool flag(const json& object, const char* key) {
    const json& v = member(object, key);
    return v.is_boolean() && v.get<bool>();
}

std::string text(const json& object, const char* key) {
    const json& v = member(object, key);
    return v.is_string() ? v.get<std::string>() : std::string{};
}

std::optional<std::size_t> count(const json& object, const char* key) {
    const json& v = member(object, key);
    if (v.is_number_unsigned() || (v.is_number_integer() && v.get<std::int64_t>() >= 0)) {
        return v.get<std::size_t>();
    }
    return std::nullopt;
}

bool samePath(const fs::path& a, const fs::path& b) {
    return !a.empty() && !b.empty() && a.lexically_normal() == b.lexically_normal();
}

ActionGate enabled() { return ActionGate{true, {}}; }
ActionGate refused(std::string why) { return ActionGate{false, std::move(why)}; }

std::string plural(std::size_t n, const char* one, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

// What the degraded banner and Overview's issues list say: the free-text warnings, then each structured
// unresolved reference the open reported.
std::vector<std::string> issuesOf(const OpenRecord& open) {
    std::vector<std::string> out = open.warnings;
    if (open.unresolved.is_array()) {
        for (const json& u : open.unresolved) {
            const std::string kind = text(u, "kind");
            const std::string path = text(u, "path");
            const std::string reason = text(u, "reason");
            std::string line = (kind.empty() ? std::string("file") : kind) + ": " + path;
            if (!reason.empty()) {
                line += " (" + reason + ")";
            }
            if (std::ranges::find(out, line) == out.end()) {
                out.push_back(std::move(line));
            }
        }
    }
    return out;
}

} // namespace

AppState deriveAppState(const json& info, const StudioFacts& facts) {
    AppState s;
    s.jobsActive = facts.jobsActive;
    s.agentTasksActive = facts.agentTasksActive;
    s.busy = facts.jobsActive > 0 || facts.agentTasksActive > 0;
    s.perform = facts.perform;

    if (facts.compiling || !info.is_object()) {
        s.phase = AppPhase::Booting;
        const ActionGate starting = refused("Studio is starting");
        s.newProject = s.open = s.save = s.saveAs = s.close = s.import = starting;
        return s;
    }

    const json& project = member(info, "project");
    const bool open = text(project, "state") == "open";
    s.scratch = !open && facts.scratchRun;
    if (open) {
        s.file = text(project, "file");
        s.folder = text(project, "folder");
        s.name = s.file.stem().string();
        s.hasComposition = flag(project, "hasComposition");
        s.readOnly = member(project, "writable").is_boolean() && !flag(project, "writable");
        s.example = std::ranges::any_of(facts.exampleFiles, [&](const fs::path& e) { return samePath(e, s.file); });
        s.unresolvedCount = count(project, "unresolvedCount");
        if (const std::string rootState = text(project, "assetRootState"); !rootState.empty()) {
            s.assetRootState = rootState;
        }
        s.externalCount = count(project, "externalCount");
        if (const std::string root = text(project, "assetRoot"); !root.empty()) {
            s.assetRoot = root;
        }
    } else if (s.scratch) {
        s.name = "Scratch";
        s.hasComposition = flag(project, "hasComposition");
    }
    // D5: a session that was never saved is never dirty, so only an open project (or scratch work) can be.
    s.dirty = (open || s.scratch) && flag(member(info, "revisions"), "dirty");

    // Degraded: the warnings of the open that produced this project, and the engine's own flag once it sends one.
    if (open && facts.lastOpen && !facts.lastOpen->error && samePath(facts.lastOpen->file, s.file)) {
        s.issues = issuesOf(*facts.lastOpen);
    }
    // Not from unresolvedCount: the contract's draft counts working external references there too, and an external
    // file is not a missing one. The engine's `degraded` and a root that is not "ok" are its own word.
    const bool rootBad = s.assetRootState && *s.assetRootState != "ok";
    // Degraded means files are missing, so it comes only from what can say so: the open's structured unresolved
    // references, the engine's `degraded` flag, or a root that is not "ok". Free-text warnings (a route that does
    // nothing, an unknown parameter) are shown as warnings, never as missing files (owner report, 2026-11-30).
    const bool structuredMissing = facts.lastOpen && facts.lastOpen->unresolved.is_array() &&
                                   !facts.lastOpen->unresolved.empty() && samePath(facts.lastOpen->file, s.file);
    s.degraded = open && (structuredMissing || flag(project, "degraded") || rootBad);
    if (open && rootBad) {
        s.issues.insert(s.issues.begin(), *s.assetRootState == "missing"
                                              ? std::string("This project's assets folder is missing")
                                              : std::string("This project's assets folder cannot be written"));
    }

    // The show.
    const json& show = member(info, "show");
    s.showActive = flag(show, "active");
    if (const json& reasons = member(show, "reasons"); reasons.is_array()) {
        for (const json& r : reasons) {
            if (r.is_string()) {
                s.showReasons.push_back(r.get<std::string>());
            }
        }
    }
    s.performance = std::ranges::find(s.showReasons, std::string("performance")) != s.showReasons.end();
    if (const json& remaining = member(show, "remainingSeconds"); remaining.is_number()) {
        s.showRemainingSeconds = remaining.get<double>();
    }
    const json& lock = member(show, "gpuLock");
    s.gpuLockHeld = flag(lock, "held");
    if (const std::string holder = text(member(lock, "holder"), "name"); !holder.empty()) {
        s.gpuLockHolder = holder;
    }

    // Transient facts.
    s.saving = facts.saving;
    s.saveFailed = facts.saveError;
    if (facts.lastOpen && facts.lastOpen->error) {
        s.openFailed = facts.lastOpen;
        s.previousLost = flag(facts.lastOpen->error->details, "previousLost");
    }
    if (!open && facts.closedBy) {
        s.closedFromElsewhere = facts.closedBy;
    }

    if (facts.opening) {
        s.phase = AppPhase::Opening;
        s.openingName = *facts.opening;
        s.openingStage = facts.openingStage;
    } else {
        s.phase = (open || s.scratch) ? AppPhase::Project : AppPhase::Home;
    }

    // Banners, in the order they stack.
    if (s.scratch) {
        s.banners.push_back({BannerKind::Scratch, "Scratch: not saved. Save it as a project to keep it."});
    }
    if (s.readOnly) {
        s.banners.push_back({BannerKind::ReadOnly, "Read-only: this project's folder cannot be written. Save a copy "
                                                   "to keep your changes."});
    }
    if (s.example) {
        s.banners.push_back({BannerKind::Example, "Example: you are working in the example itself. Save a copy to "
                                                  "make it your own project."});
    }
    if (s.degraded && !facts.degradedDismissed) {
        std::size_t n = s.unresolvedCount.value_or(0);
        if (n == 0 && facts.lastOpen && facts.lastOpen->unresolved.is_array()) {
            n = facts.lastOpen->unresolved.size();
        }
        s.banners.push_back(
            {BannerKind::Degraded,
             (n == 0 ? std::string("Some files are missing.")
                     : plural(n, "file is missing.", "files are missing.")) +
                 " The project still opens, and saving keeps the references."});
    } else if (open && !s.issues.empty() && !facts.degradedDismissed) {
        s.banners.push_back({BannerKind::Warnings,
                             plural(s.issues.size(), "warning", "warnings") + " when this project opened."});
    }

    // The lifecycle actions.
    if (s.phase == AppPhase::Opening) {
        const ActionGate busy = refused("A project is opening");
        s.newProject = s.open = s.save = s.saveAs = s.close = s.import = busy;
        return s;
    }
    const bool hasWork = open || s.scratch;
    s.newProject = enabled();
    s.open = enabled();
    s.save = hasWork ? enabled() : refused("No project is open");
    s.saveAs = hasWork ? enabled() : refused("No project is open");
    s.close = open ? enabled() : refused("No project is open");
    s.import = hasWork ? enabled() : refused("Open or create a project to import into");
    if (s.scratch) {
        s.save = refused("This work has never been saved: use Save As");
    } else if (s.readOnly) {
        s.save = refused("This project's folder cannot be written: save a copy");
    }
    if (s.saving) {
        s.save = s.saveAs = refused("Saving...");
    }
    // One writer at a time (plan O2): the project's lifecycle and imports wait while an agent works.
    if (facts.agentTasksActive > 0) {
        const ActionGate agent = refused("An agent is working on this project: stop it first");
        s.newProject = s.open = s.close = agent;
        if (hasWork) {
            s.import = agent;
        }
    }
    // A show: no project is replaced and nothing is imported (Perform's set list is its own path, A5).
    if (s.showActive || s.perform) {
        const ActionGate live = refused(s.perform ? std::string("Leave Perform first")
                                                  : "A show is running (" + showIndicatorText(s).substr(6) +
                                                        "): stop it first");
        s.newProject = s.open = s.close = live;
        if (hasWork) {
            s.import = live;
        }
    }
    return s;
}

std::string showIndicatorText(const AppState& state) {
    if (!state.showActive) {
        return {};
    }
    std::string out = "Show: ";
    if (state.showReasons.empty()) {
        return out + "active";
    }
    for (std::size_t i = 0; i < state.showReasons.size(); ++i) {
        out += (i == 0 ? "" : ", ") + state.showReasons[i];
    }
    return out;
}

} // namespace avgen::ui::studio
