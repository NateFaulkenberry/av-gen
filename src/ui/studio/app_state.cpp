#include "ui/studio/app_state.hpp"

#include "assets/asset_folder.hpp"
#include "app/project_package.hpp"
#include "core/file_fence.hpp"

#include <cctype>
#include <algorithm>
#include <set>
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
    case BannerKind::Arrived: return "arrived";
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

std::vector<AssetItem> itemsOf(const json& project, const char* key) {
    std::vector<AssetItem> out;
    if (const json& list = member(project, key); list.is_array()) {
        for (const json& u : list) {
            out.push_back({text(u, "pointer"), text(u, "path"), text(u, "kind"), text(u, "reason"),
                           text(u, "message")});
        }
    }
    return out;
}

// The prefix the engine's loader puts on a free-text warning about a reference of this kind; empty when it has none.
const char* warningPrefix(const std::string& kind) {
    if (kind == "audio" || kind == "audioClip") {
        return "audio: ";
    }
    if (kind == "scene") {
        return "scene: ";
    }
    if (kind == "environment") {
        return "environment: ";
    }
    return "";
}

// The asset root's own sentence when it is not ok, in plain words.
std::string rootSentence(const std::string& state) {
    if (state == "missing") {
        return "This project's assets folder is missing. The first import creates it.";
    }
    if (state == "unwritable") {
        return "This project's assets folder cannot be written to, so imports into it will fail.";
    }
    if (state == "none") {
        return "This project has no assets folder to check.";
    }
    return "This project's assets folder is not ready (" + state + ").";
}

} // namespace

// What a person reads for one broken reference: the kind and path, then why.
std::string unresolvedLine(const AssetItem& u) {
    std::string line = (u.kind.empty() ? std::string("file") : u.kind) + ": " + u.path;
    std::string why = u.reason == "missing"       ? "not found"
                      : u.reason == "undecodable" ? "can't be read"
                      : u.reason == "refused"     ? "not allowed"
                                                  : u.reason;
    // "missing" already says it; the loader's words add something only for the other reasons.
    if (!u.message.empty() && u.reason != "missing") {
        why += why.empty() ? u.message : ": " + u.message;
    }
    if (!why.empty()) {
        line += " (" + why + ")";
    }
    return line;
}

bool coveredByLeftOut(const std::string& said, const std::vector<LeftOut>& leftOut) {
    return std::ranges::any_of(leftOut, [&](const LeftOut& l) {
        return l.kind == "file"     ? said.find("'" + l.name + "' is " + fence::kOutside) != std::string::npos
               : l.kind == "shader" ? !l.detail.empty() && said.find(l.detail) != std::string::npos
                                    : false;
    });
}

bool coveredByUnresolved(const std::string& warning, const std::vector<AssetItem>& unresolved) {
    return std::ranges::any_of(unresolved, [&](const AssetItem& u) {
        if (u.kind == "stem") { // "stem 'Bass' (bass.wav): cannot be decoded: ...", with the file's name alone
            const std::string file = "(" + std::filesystem::path(u.path).filename().string() + ")";
            return (warning.starts_with("stem '") || warning.starts_with("Stem '")) && warning.find(file) != std::string::npos &&
                   warning.find("cannot be decoded") != std::string::npos;
        }
        const std::string prefix = warningPrefix(u.kind);
        return !prefix.empty() && !u.path.empty() && warning.starts_with(prefix) &&
               warning.find(u.path, prefix.size()) != std::string::npos;
    });
}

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
        s.name = app::package::shownName(s.file);
        s.hasComposition = flag(project, "hasComposition");
        s.gone = facts.gone;
        s.readOnly = s.gone || (member(project, "writable").is_boolean() && !flag(project, "writable"));
        s.example = std::ranges::any_of(facts.exampleFiles, [&](const fs::path& e) { return samePath(e, s.file); });
        s.unresolvedCount = count(project, "unresolvedCount");
        if (const std::string rootState = text(project, "assetRootState"); !rootState.empty()) {
            s.assetRootState = rootState;
        }
        s.externalCount = count(project, "externalCount");
        s.unmanagedCount = count(project, "unmanagedCount");
        s.unresolved = itemsOf(project, "unresolved");
        s.external = itemsOf(project, "external");
        s.unmanaged = itemsOf(project, "unmanaged");
        if (const std::string root = text(project, "assetRoot"); !root.empty()) {
            s.assetRoot = root;
        }
    } else if (s.scratch) {
        s.name = "Scratch";
        s.hasComposition = flag(project, "hasComposition");
    }
    // D5: a session that was never saved is never dirty, so only an open project (or scratch work) can be.
    s.dirty = (open || s.scratch) && flag(member(info, "revisions"), "dirty");

    // Degraded is the engine's word (ADR-2208): `degraded`, which is unresolvedCount > 0 or a root that can't be written.
    // Studio computes it only when an older engine sends the parts without the flag. External and unmanaged files
    // are information and never degrade a project. The open's free-text warnings (a route that does nothing, an
    // unknown parameter) are warnings, never missing files (owner report, 2026-11-30).
    // A missing assets folder is said only when a file that should be in it is missing too.
    const auto rootIsBad = [&] {
        if (!s.assetRootState || *s.assetRootState == "ok") {
            return false;
        }
        return *s.assetRootState != "missing" || std::ranges::any_of(s.unresolved, [&](const AssetItem& u) {
            return assets::inAssetsFolder(u.path, s.assetRoot.value_or(std::string()));
        });
    };
    bool rootBad = rootIsBad();
    const bool reported = member(project, "degraded").is_boolean();
    s.degraded = open && (reported ? flag(project, "degraded")
                                   : (s.unresolvedCount.value_or(0) > 0 || rootBad));
    // ADR-3500: what was left out on purpose has its own rows, and is not "missing" beside them.
    if (open) {
        s.leftOut = facts.leftOut;
        const std::size_t before = s.unresolved.size();
        std::erase_if(s.unresolved, [&](const AssetItem& u) {
            return std::ranges::any_of(s.leftOut, [&](const LeftOut& l) {
                return fs::path(u.path).filename() == l.name && ((l.kind == "file" && u.message == fence::kOutside) || (l.kind == "shader" && u.message == l.detail));
            });
        });
        if (const std::size_t gone = before - s.unresolved.size(); gone > 0) {
            s.unresolvedCount = s.unresolvedCount.value_or(before) - std::min(gone, s.unresolvedCount.value_or(before));
            rootBad = rootIsBad();
            s.degraded = *s.unresolvedCount > 0 || rootBad;
        }
    }
    if (open && rootBad) {
        s.issues.push_back(rootSentence(*s.assetRootState));
    }
    if (open) {
        for (const AssetItem& u : s.unresolved) {
            s.issues.push_back(unresolvedLine(u));
        }
        if (facts.lastOpen && !facts.lastOpen->error && samePath(facts.lastOpen->file, s.file)) {
            s.warnings = facts.lastOpen->warnings;
            // What was left out is said once, by its own line and rows.
            std::erase_if(s.warnings, [&](const std::string& w) { return coveredByLeftOut(w, s.leftOut); });
        }
        for (const std::string& w : s.warnings) {
            if (std::ranges::find(s.issues, w) == s.issues.end() && !coveredByUnresolved(w, s.unresolved)) {
                s.issues.push_back(w);
            }
        }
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
        s.banners.push_back({BannerKind::ReadOnly, s.gone && !facts.followsWhen.empty()
                                                       ? "This project was renamed or moved while it was open. AV Gen goes on there when " +
                                                             facts.followsWhen + "."
                                                   : s.gone ? "This project was renamed, moved or deleted while it was open. Save a "
                                                            "copy to keep your changes."
                                                          : "Read-only: this project's folder cannot be written. Save a copy "
                                                            "to keep your changes."});
    }
    if (s.example) {
        s.banners.push_back({BannerKind::Example, "Example: you are working in the example itself. Save a copy to "
                                                  "make it your own project."});
    }
    if (!s.leftOut.empty() && !facts.arrivedDismissed && !s.showActive && !s.perform) { // quiet in a show
        std::set<std::string> kinds;
        for (const LeftOut& l : s.leftOut) {
            kinds.insert(l.kind);
        }
        kinds.erase("waiting");
        if (!kinds.empty()) {
            s.banners.push_back({BannerKind::Arrived, "This project came from someone else. " +
                                                          plural(kinds.size(), "thing in it is off.", "things in it are off.")});
        }
    }
    if (s.degraded && !facts.degradedDismissed) {
        std::size_t n = s.unresolvedCount.value_or(s.unresolved.size());
        std::string message;
        if (rootBad) {
            message = rootSentence(*s.assetRootState);
        }
        if (n > 0) {
            message += (message.empty() ? "" : " ") + plural(n, "file is missing.", "files are missing.") +
                    " The project still opens, and saving keeps the references.";
        } else if (message.empty()) {
            message = "Some files are missing. The project still opens, and saving keeps the references.";
        }
        s.banners.push_back({BannerKind::Degraded, std::move(message)});
    } else if (open && !s.degraded && !s.warnings.empty() && !facts.degradedDismissed) {
        s.banners.push_back({BannerKind::Warnings,
                             plural(s.warnings.size(), "warning", "warnings") + " when this project opened."});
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
    s.allow = s.showActive || s.perform     ? refused("Stop the show first")
              : s.saving                    ? refused("Saving...")
              : facts.agentTasksActive > 0 ? refused("An agent is working on this project: stop it first")
                                            : enabled();
    if (s.scratch) {
        s.save = refused("This work has never been saved: use Save As");
    } else if (s.readOnly) {
        s.save = refused(s.gone && !facts.followsWhen.empty()
                             ? "This project was renamed or moved: it can be saved when " + facts.followsWhen
                         : s.gone ? "This project is no longer where it was opened: save a copy"
                                : "This project's folder cannot be written: save a copy");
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
            s.save = s.saveAs = refused("Stop the show first, then save");
        }
    }
    return s;
}

std::string notSavedText(const AppState& state, std::string_view running) {
    if (state.showActive || state.perform) {
        return "Not saved: stop the show first, then save.";
    }
    if (state.saving || running == "save" || running == "saveAs") {
        return {}; // a save is under way
    }
    // The flow the person started names itself first: a new project is also "opening" while it is made.
    const char* doing = running == "import"  ? "importing"
                        : running == "open"  ? "opening a project"
                        : running == "new"   ? "creating a project"
                        : running == "close" ? "closing the project"
                        : running == "check" ? "checking the project"
                        : state.phase == AppPhase::Opening ? "opening a project"
                        : running.empty()                  ? nullptr
                                                           : "busy";
    if (doing != nullptr) {
        return std::string("Not saved: Studio is still ") + doing + ". Try again when it finishes.";
    }
    std::string reason = state.scratch ? state.saveAs.reason : state.save.reason;
    if (reason.empty()) {
        return "Not saved: try again in a moment.";
    }
    reason.front() = static_cast<char>(std::tolower(static_cast<unsigned char>(reason.front())));
    return "Not saved: " + reason + ".";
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
