#include "api/path_policy.hpp"

#include "api/project_places.hpp"

#include "take/take_audio.hpp"

#include "app/engine.hpp"
#include "assets/asset_registry.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <system_error>

namespace avgen::api {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kRootsRecovery = "start the session with --root <dir> or --write-root <dir>";

// What an assistant is told when it asks for a file it may not have: what the person can do, in words it can pass on.
constexpr std::string_view kStudioRecovery =
    "Tell the person plainly what they can do: move the file into the project's folder or into Documents/AV Gen, add its "
    "folder with Add folder... under Readable folders in Settings, import the file into the project themselves, or attach it "
    "to a message. session.info lists what may be read now (permissions.readableFolders). Some places stay closed whatever is "
    "listed there";

ai::ToolError refusal(ai::ToolErrorCode code, std::string message, std::string recovery,
                      nlohmann::json details = nullptr) {
    return ai::ToolError{code, std::move(message), std::move(recovery), std::move(details)};
}

fs::path canonicalOrEmpty(const fs::path& p) {
    std::error_code ec;
    fs::path full = fs::weakly_canonical(p, ec);
    return ec ? fs::path{} : full;
}

} // namespace

const char* projectAccessName(ProjectAccess access) {
    switch (access) {
    case ProjectAccess::None: return "none";
    case ProjectAccess::Read: return "read";
    case ProjectAccess::ReadWrite: return "read-write";
    }
    return "none";
}

bool pathInside(const fs::path& full, const fs::path& root) {
    if (root.empty()) {
        return false;
    }
    const fs::path a = canonicalOrEmpty(full);
    const fs::path b = canonicalOrEmpty(root);
    if (a.empty() || b.empty()) {
        return false;
    }
    const fs::path rel = a.lexically_relative(b);
    return !rel.empty() && *rel.begin() != "..";
}

// ADR-2208: the file's location as NAMED, before any link in it is followed, against the root in both its spellings.
// Never an access decision -- access is always taken on the canonical path (a link inside a project must not be a
// read hole: `assets/x.png -> ~/.ssh/id_ed25519`). It only says "this is a link out of a root", so the refusal can name
// the target and how to grant it, and so an asset id may name a link under assets/ (which forRead then judges).
bool pathInsideAsNamed(const fs::path& full, const fs::path& root) {
    if (root.empty()) {
        return false;
    }
    const fs::path a = full.lexically_normal();
    for (const fs::path& b : {root.lexically_normal(), canonicalOrEmpty(root)}) {
        if (b.empty()) {
            continue;
        }
        const fs::path rel = a.lexically_relative(b);
        if (!rel.empty() && *rel.begin() != "..") {
            return true;
        }
    }
    return false;
}

// 113's security read (2026-12-01): where a path finally leads. weakly_canonical keeps a DANGLING leaf link's own path
// (its target does not exist), so a containment test on it passes and an open() then creates the file at the link's
// target. This follows leaf links by hand (read_symlink, at most 40) and canonicalises what is left; for a dangling
// link it is where the file WOULD be created. Used to name the target in a refusal.
fs::path leadsTo(const fs::path& lexical) {
    fs::path p = lexical;
    for (int hops = 0; hops < 40; ++hops) {
        std::error_code ec;
        if (!fs::is_symlink(fs::symlink_status(p, ec)) || ec) {
            break;
        }
        const fs::path target = fs::read_symlink(p, ec);
        if (ec) {
            break;
        }
        p = (target.is_absolute() ? target : p.parent_path() / target).lexically_normal();
    }
    std::error_code ec;
    const fs::path full = fs::weakly_canonical(p, ec);
    return ec ? p : full;
}

// The first component of `lexical`, below whichever root it is named under, that is a symbolic link; empty when none is.
// A write never goes through one: not as its leaf (dangling or not), not as an intermediate folder.
fs::path linkBelowRoot(const fs::path& lexical, const std::vector<fs::path>& roots) {
    const fs::path a = lexical.lexically_normal();
    for (const fs::path& root : roots) {
        for (const fs::path& b : {root.lexically_normal(), canonicalOrEmpty(root)}) {
            if (b.empty()) {
                continue;
            }
            const fs::path rel = a.lexically_relative(b);
            if (rel.empty() || *rel.begin() == "..") {
                continue;
            }
            fs::path walk = b;
            for (const fs::path& part : rel) {
                walk /= part;
                std::error_code ec;
                if (fs::is_symlink(fs::symlink_status(walk, ec))) {
                    return walk;
                }
            }
            return {};
        }
    }
    std::error_code ec;
    return fs::is_symlink(fs::symlink_status(a, ec)) ? a : fs::path{}; // named under no root: the leaf alone
}

ai::ToolError noRootsRefusal(std::string_view what) {
    return refusal(ai::ToolErrorCode::PermissionDenied,
                   fmt::format("this session was given no folders it may {}", what), std::string(kRootsRecovery));
}

// ---- permissions ---------------------------------------------------------------------------------

bool SessionPermissions::within(const SessionPermissions& wider) const {
    const auto underAny = [](const fs::path& p, const std::vector<fs::path>& roots) {
        return std::any_of(roots.begin(), roots.end(), [&](const fs::path& r) { return pathInside(p, r); });
    };
    for (const fs::path& r : readRoots) {
        if (!underAny(r, wider.readRoots) && !underAny(r, wider.writeRoots)) {
            return false;
        }
    }
    for (const fs::path& r : writeRoots) {
        if (!underAny(r, wider.writeRoots)) {
            return false;
        }
    }
    if ((openProjectFolder && !wider.openProjectFolder) || (gpu && !wider.gpu) ||
        (subprocess && !wider.subprocess) || (liveControl && !wider.liveControl) || (network && !wider.network)) {
        return false;
    }
    return static_cast<int>(projectAccess) <= static_cast<int>(wider.projectAccess);
}

nlohmann::json SessionPermissions::toJson() const {
    nlohmann::json read = nlohmann::json::array();
    for (const fs::path& r : readRoots) {
        read.push_back(r.string());
    }
    nlohmann::json write = nlohmann::json::array();
    for (const fs::path& r : writeRoots) {
        write.push_back(r.string());
    }
    return nlohmann::json{{"readRoots", std::move(read)},
                          {"writeRoots", std::move(write)},
                          {"openProjectFolder", openProjectFolder},
                          {"projectAccess", projectAccessName(projectAccess)},
                          {"gpu", gpu},
                          {"subprocess", subprocess},
                          {"liveControl", liveControl},
                          {"network", network}};
}

// ---- the policy ------------------------------------------------------------------------------------

PathPolicy::PathPolicy(SessionPermissions permissions, const app::Engine* engine, ReadAccessSource access)
    : permissions_(std::move(permissions)), engine_(engine), source_(std::move(access)) {}

const PathPolicy::Access* PathPolicy::access() const {
    if (!source_) {
        return nullptr;
    }
    if (!access_) {
        ai::ReadAccess now = source_();
        access_ = std::make_shared<const Access>(Access{std::move(now.folders), ai::ClosedPlaces(std::move(now.denied)), std::move(now.shared)});
    }
    return access_.get();
}

std::vector<fs::path> PathPolicy::readableFolders() const {
    const Access* a = access();
    return a != nullptr ? a->folders : std::vector<fs::path>{};
}

bool PathPolicy::closed(const fs::path& file) const {
    const Access* a = access();
    return take::isTakeAudio(file) || (a != nullptr && a->closed.holds(canonicalOrEmpty(file)));
}

nlohmann::json PathPolicy::permissionsJson() const {
    nlohmann::json out = permissions_.toJson();
    if (const Access* a = access(); a != nullptr) {
        const auto list = [](const std::vector<fs::path>& paths) {
            nlohmann::json j = nlohmann::json::array();
            for (const fs::path& p : paths) {
                j.push_back(p.string());
            }
            return j;
        };
        out["readableFolders"] = list(a->folders);
    }
    return out;
}

fs::path PathPolicy::projectFolder() const {
    if (engine_ == nullptr || engine_->projectPath().empty()) {
        return {};
    }
    // The engine keeps the path it was given. A `--project column.json` on the command line was resolved
    // by the shell's working directory when it was opened; making it absolute here interprets the engine's
    // own record, not a client's argument.
    std::error_code ec;
    const fs::path file = fs::absolute(engine_->projectPath(), ec);
    return ec ? fs::path{} : file.lexically_normal().parent_path();
}

fs::path PathPolicy::openFolder() const {
    fs::path folder = permissions_.openProjectFolder ? projectFolder() : fs::path{};
    const Access* a = folder.empty() ? nullptr : access();
    return a != nullptr && ai::tooWideForAgents(folder, a->shared) ? fs::path{} : folder;
}

fs::path PathPolicy::firstWriteRoot() const {
    return permissions_.writeRoots.empty() ? fs::path{} : permissions_.writeRoots.front();
}

bool PathPolicy::hasAnyRoot() const {
    return !permissions_.readRoots.empty() || !permissions_.writeRoots.empty() ||
           (permissions_.openProjectFolder && permissions_.projectAccess != ProjectAccess::None &&
            !openFolder().empty());
}

std::vector<fs::path> PathPolicy::searchRoots() const {
    std::vector<fs::path> out = permissions_.readRoots;
    if (permissions_.openProjectFolder && permissions_.projectAccess != ProjectAccess::None) {
        if (const fs::path folder = openFolder(); !folder.empty()) {
            const fs::path canonicalFolder = canonicalOrEmpty(folder);
            const bool listed = std::any_of(out.begin(), out.end(), [&](const fs::path& r) {
                return canonicalOrEmpty(r) == canonicalFolder;
            });
            if (!listed) {
                out.push_back(folder);
            }
        }
    }
    return out;
}

std::vector<fs::path> PathPolicy::walkRoots() const {
    std::vector<fs::path> out;
    const fs::path folder = openFolder();
    for (const fs::path& root : searchRoots()) {
        if (root == folder) {
            const std::vector<fs::path> places = projectPlaces(folder);
            out.insert(out.end(), places.begin(), places.end());
        } else {
            out.push_back(root);
        }
    }
    return out;
}

bool PathPolicy::namedInside(const fs::path& full) const {
    for (const fs::path& root : permissions_.writeRoots) {
        if (pathInsideAsNamed(full, root)) return true;
    }
    for (const fs::path& root : permissions_.readRoots) {
        if (pathInsideAsNamed(full, root)) return true;
    }
    return pathInsideAsNamed(full, openFolder());
}

fs::path PathPolicy::ownRoot(const fs::path& full, bool forWriting) const {
    // Canonical only, for reads and writes alike (ADR-2208: a link is judged by where it leads).
    for (const fs::path& root : permissions_.writeRoots) {
        if (pathInside(full, root)) {
            return root;
        }
    }
    const bool projectAllowed = permissions_.openProjectFolder &&
                                (forWriting ? permissions_.projectAccess == ProjectAccess::ReadWrite
                                            : permissions_.projectAccess != ProjectAccess::None);
    if (const fs::path folder = projectAllowed ? openFolder() : fs::path{}; pathInside(full, folder)) {
        return folder;
    }
    return {};
}

PathPolicy::Admitted PathPolicy::admitted(const fs::path& target, Purpose purpose) const {
    const Access* a = access();
    const bool isClosed = a != nullptr && a->closed.holds(target);
    if (const fs::path own = ownRoot(target, false); !own.empty()) {
        // A project kept inside a closed place (an old one in Studio's own data folder) is still the open project; one
        // whose folder merely holds a closed place (a project file in the home folder) does not open it.
        return isClosed && !a->closed.holds(canonicalOrEmpty(own)) ? Admitted::No : Admitted::Own;
    }
    if (isClosed) {
        return Admitted::No;
    }
    for (const fs::path& root : permissions_.readRoots) {
        if (pathInside(target, root)) {
            return Admitted::Read;
        }
    }
    if (purpose == Purpose::Import && a != nullptr) {
        for (const fs::path& folder : a->folders) {
            if (pathInside(target, folder)) {
                return Admitted::Read;
            }
        }
    }
    return Admitted::No;
}

PathResult PathPolicy::resolveAssetId(std::string_view id) const {
    constexpr std::string_view kProject = "asset://project/";
    if (!id.starts_with(kProject)) {
        return std::unexpected(refusal(
            ai::ToolErrorCode::Unsupported,
            fmt::format("'{}' is not an id this engine resolves; project assets are asset://project/<path>", id),
            "pass the file path, or the asset://project/ id asset.import returned (asset://engine/ is reserved)",
            nlohmann::json{{"path", std::string(id)}}));
    }
    if (id.size() == kProject.size()) {
        return std::unexpected(refusal(ai::ToolErrorCode::InvalidArguments, fmt::format("'{}' names no file", id),
                                       "asset://project/<type>/<file>.<ext>", nlohmann::json{{"path", std::string(id)}}));
    }
    const fs::path folder = projectFolder();
    if (folder.empty()) {
        return std::unexpected(refusal(ai::ToolErrorCode::FailedPrecondition,
                                       fmt::format("'{}' names a file in the open project, and none is open", id),
                                       "use project.create or project.open first",
                                       nlohmann::json{{"path", std::string(id)}}));
    }
    // The one resolver: the registry's own mapping, anchored to the project folder. A private registry,
    // because the engine's is anchored to the scene file's folder and belongs to the host thread.
    const assets::AssetRegistry anchor(folder);
    fs::path full = anchor.resolve(fs::path(std::string(id)));
    // ADR-2208: an id names a file below assets/ AS NAMED (a link there is still that asset); whether it may be READ
    // is forRead's canonical answer, and a write through it is refused. Climbing out with ".." is refused here. The
    // registry may hand back the link already followed, so the named form is built from the id itself.
    const fs::path named = (folder / "assets" / fs::path(std::string(id.substr(kProject.size())))).lexically_normal();
    if (!pathInside(full, folder / "assets") && pathInsideAsNamed(named, folder / "assets")) {
        // A link under assets/ that leads out of it: an asset id never names a file outside the store, whatever the
        // read roots say (the file may still be read by its path, under forRead's rule). Refused as the link it is.
        const fs::path target = leadsTo(named);
        if (hasReadableFolders()) { // where it leads is not said: that is what the disk outside looks like
            return std::unexpected(refusal(
                ai::ToolErrorCode::PermissionDenied,
                fmt::format("'{}' is a link that leads outside the project's assets folder; an asset id never leaves it", id),
                "use a real file: have the person copy it into the project",
                nlohmann::json{{"field", "sandbox"}, {"path", std::string(id)}, {"link", true}}));
        }
        return std::unexpected(refusal(
            ai::ToolErrorCode::PermissionDenied,
            fmt::format("'{}' is a link to '{}', outside the project's assets folder; an asset id never leaves it", id,
                        target.string()),
            "copy the file into the project (it is an external file), or name it by its path",
            nlohmann::json{{"field", "sandbox"}, {"path", std::string(id)}, {"resolved", target.string()},
                           {"link", true}}));
    }
    if (!pathInside(full, folder / "assets") && !pathInsideAsNamed(full, folder / "assets")) {
        return std::unexpected(refusal(
            ai::ToolErrorCode::PermissionDenied,
            fmt::format("'{}' leaves the project's assets folder", id),
            "an asset id names a file below <project>/assets; asset.list reports the ids there",
            nlohmann::json{{"path", std::string(id)}, {"resolved", full.string()}}));
    }
    return full.lexically_normal();
}

std::string PathPolicy::assetIdFor(const fs::path& file) const {
    const fs::path folder = projectFolder();
    if (folder.empty() || file.empty()) {
        return {};
    }
    const assets::AssetRegistry anchor(folder);
    fs::path full = anchor.resolve(file);
    // assetId tests the lexical relation; the containment answer is taken on the canonical form, as everywhere. A
    // canonical file (forRead returns one) under a folder spelled another way (/var vs /private/var) is re-spelled
    // under the folder first.
    if (!pathInside(full, folder / "assets")) {
        return {};
    }
    const fs::path rel = canonicalOrEmpty(full).lexically_relative(canonicalOrEmpty(folder));
    if (!rel.empty() && *rel.begin() != "..") {
        full = folder / rel;
    }
    return anchor.assetId(full);
}

PathResult PathPolicy::resolve(std::string_view given) const {
    if (given.empty()) {
        return std::unexpected(refusal(ai::ToolErrorCode::InvalidArguments, "no path given", "name a file"));
    }
    if (given.starts_with("asset://")) {
        return resolveAssetId(given);
    }
    fs::path p{std::string(given)};
    if (p.is_relative()) {
        fs::path base = projectFolder();
        if (base.empty()) {
            base = firstWriteRoot();
        }
        if (base.empty()) {
            return std::unexpected(refusal(
                ai::ToolErrorCode::PermissionDenied,
                fmt::format("'{}' is relative, and this session has no project folder or write root to resolve it "
                            "against",
                            given),
                hasReadableFolders() ? std::string("pass an absolute path, or have the person open a project")
                                     : "pass an absolute path, open a project, or " + std::string(kRootsRecovery),
                nlohmann::json{{"path", std::string(given)}}));
        }
        p = base / p;
    }
    // The path handed back is absolute and lexically normal, in the caller's spelling (`/var/...` stays
    // `/var/...` on a machine where that is a symlink); every containment answer is taken on its canonical
    // form, which is the file the operating system will actually open.
    const fs::path lexical = p.lexically_normal();
    if (canonicalOrEmpty(lexical).empty()) {
        return std::unexpected(refusal(ai::ToolErrorCode::InvalidArguments,
                                       fmt::format("'{}' cannot be resolved to a path", given), "name a file",
                                       nlohmann::json{{"path", std::string(given)}}));
    }
    return lexical;
}

PathResult PathPolicy::forRead(std::string_view given) const { return read(given, Purpose::Use); }

PathResult PathPolicy::forImport(std::string_view given) const { return read(given, Purpose::Import); }

PathResult PathPolicy::read(std::string_view given, Purpose purpose) const {
    const bool studio = hasReadableFolders();
    if (!studio && !hasAnyRoot()) {
        return std::unexpected(noRootsRefusal("read"));
    }
    auto resolved = resolve(given);
    if (!resolved) {
        return resolved;
    }
    const fs::path target = leadsTo(*resolved);
    if (take::isTakeAudio(target) || take::isTakeAudio(*resolved)) { // ADR-3336
        return std::unexpected(refusal(ai::ToolErrorCode::PermissionDenied,
                                       fmt::format("'{}' is a recording's audio, which the assistant may never read", given),
                                       "take.json beside it says how long it is and what it was recorded with",
                                       nlohmann::json{{"field", "sandbox"}, {"path", std::string(given)}}));
    }
    const Admitted how = admitted(target, purpose);
    if (how == Admitted::No) {
        // In a readable folder, for a tool that works on the project's own files: the way in is an import.
        if (purpose == Purpose::Use && admitted(target, Purpose::Import) != Admitted::No) {
            return std::unexpected(refusal(
                ai::ToolErrorCode::PermissionDenied,
                fmt::format("'{}' is in a folder the person lets you read, not in the open project, and this tool takes "
                            "the project's own files",
                            given),
                "copy it into the project first, then use the id you get back: asset.import for a model, texture or "
                "environment, asset.import_audio or audio.import_stem for sound the person asked for in this project. "
                "Another project is only looked at: it is never opened or changed from here",
                nlohmann::json{{"field", "sandbox"}, {"path", std::string(given)}, {"readOnly", true}}));
        }
        // ADR-2208: a link inside a root that leads out of every root is refused like any outside file, but says so:
        // the target, and that a read root (a grant) for the target's folder is how to read it. A dangling link and
        // an existing one get the same answer (no existence oracle outside the roots).
        std::vector<fs::path> roots = searchRoots();
        roots.insert(roots.end(), permissions_.writeRoots.begin(), permissions_.writeRoots.end());
        if (purpose == Purpose::Import) {
            const std::vector<fs::path> folders = readableFolders();
            roots.insert(roots.end(), folders.begin(), folders.end());
        }
        // Not a link when the target is itself in one of them: then it is a closed place there, which gets the plain
        // refusal below, as a link kept in a closed place does.
        const bool leadsOut = std::none_of(roots.begin(), roots.end(), [&](const fs::path& r) { return pathInside(target, r); });
        const bool named = std::any_of(roots.begin(), roots.end(), [&](const fs::path& r) { return pathInsideAsNamed(*resolved, r); });
        if (named && leadsOut && studio && !closed(resolved->parent_path())) {
            // The target is not named here: past the first link it is what the disk outside the folders looks like.
            return std::unexpected(refusal(
                ai::ToolErrorCode::PermissionDenied,
                fmt::format("'{}' goes through a link that leads outside every folder this session may read", given),
                "use a real file: have the person copy it into the project or into a folder listed under Readable "
                "folders in Settings; a link never widens what may be read",
                nlohmann::json{{"field", "sandbox"}, {"path", std::string(given)}, {"link", true}}));
        }
        if (named && leadsOut && !studio) {
            return std::unexpected(refusal(
                ai::ToolErrorCode::PermissionDenied,
                fmt::format("'{}' is a link to '{}', which is outside every folder this session may read", given,
                            target.string()),
                fmt::format("grant read access to '{}' (a read root for that folder), or copy the file into the "
                            "project; a link never widens what a session may read",
                            target.parent_path().string()),
                nlohmann::json{{"field", "sandbox"}, {"path", std::string(given)}, {"resolved", target.string()},
                               {"link", true}}));
        }
        return std::unexpected(
            refusal(ai::ToolErrorCode::PermissionDenied,
                    studio ? fmt::format("'{}' is outside the open project and the folders the person lets you read", given)
                           : fmt::format("'{}' is not inside a folder this session may read", given),
                    studio ? std::string(kStudioRecovery)
                           : "asset.list_importable reports what is reachable; session.info lists the read roots",
                    nlohmann::json{{"path", std::string(given)}, {"resolved", resolved->string()}}));
    }
    std::error_code ec;
    if (!fs::exists(target, ec)) {
        return std::unexpected(refusal(ai::ToolErrorCode::NotFound, fmt::format("'{}' does not exist", given),
                                       studio ? "asset.list_importable reports the files that are there; pass `folder` to "
                                                "list one of the person's readable folders"
                                              : "asset.list_importable reports the files that are there",
                                       nlohmann::json{{"path", std::string(given)}, {"resolved", resolved->string()}}));
    }
    // ADR-3192: a hard link is a second name for a file whose first name may be in a closed place, and nothing about it
    // says where; so outside the project a file with more than one name is not read.
    if (studio && how == Admitted::Read && fs::is_regular_file(target, ec) && fs::hard_link_count(target, ec) > 1) {
        return std::unexpected(refusal(
            ai::ToolErrorCode::PermissionDenied,
            fmt::format("'{}' is a hard link: the same file has another name somewhere else on this disk", given),
            "have the person make a separate copy of the file (Duplicate in Finder), then use the copy",
            nlohmann::json{{"field", "sandbox"}, {"path", std::string(given)}, {"link", true}}));
    }
    // 113 (6): the caller opens the file the policy judged, not a spelling a link could swap underneath it.
    return target;
}

PathResult PathPolicy::forWrite(std::string_view given) const {
    const bool projectWritableRule = !openFolder().empty();
    if (permissions_.writeRoots.empty() && !projectWritableRule) {
        return std::unexpected(noRootsRefusal("write"));
    }
    if (permissions_.projectAccess != ProjectAccess::ReadWrite) {
        return std::unexpected(refusal(ai::ToolErrorCode::PermissionDenied,
                                       fmt::format("this session may not write ('{}')", given),
                                       "the session's projectAccess is read-only; start one with write access",
                                       nlohmann::json{{"path", std::string(given)}}));
    }
    auto resolved = resolve(given);
    if (!resolved) {
        return resolved;
    }
    // 113's security read: never through a link -- a dangling leaf link passes the canonical test, and the open would
    // create the file at its target (~/Library/LaunchAgents, ~/.ssh/authorized_keys). The writers themselves publish
    // through api::writeFileAtomic / copyFileAtomic (an exclusive temp and a rename), so the open cannot follow a link
    // either.
    {
        std::vector<fs::path> roots = permissions_.writeRoots;
        if (projectWritableRule) {
            roots.push_back(openFolder());
        }
        if (const fs::path link = linkBelowRoot(*resolved, roots); !link.empty()) {
            if (hasReadableFolders() && access() != nullptr && admitted(leadsTo(*resolved), Purpose::Import) == Admitted::No) {
                return std::unexpected(refusal(
                    ai::ToolErrorCode::PermissionDenied,
                    fmt::format("'{}' goes through a link that leads outside the project, so nothing was written", given),
                    "write to the real folder, or have the person replace the link with a folder",
                    nlohmann::json{{"field", "sandbox"}, {"path", std::string(given)}, {"link", true}}));
            }
            return std::unexpected(refusal(
                ai::ToolErrorCode::PermissionDenied,
                fmt::format("'{}' is a link to '{}', so nothing was written {}", link.string(), leadsTo(link).string(),
                            link == *resolved ? std::string("there") : fmt::format("to '{}'", given)),
                "write to the real folder, or replace the link with a folder",
                nlohmann::json{{"field", "sandbox"}, {"path", std::string(given)}, {"link", true},
                               {"resolved", leadsTo(*resolved).string()}}));
        }
    }
    if (engine_ != nullptr) { // ADR-3414: never a new folder under the name of a project that was moved away
        if (const auto may = engine_->mayWriteInProject(*resolved); !may) {
            return std::unexpected(refusal(ai::ToolErrorCode::FailedPrecondition, may.error().message,
                                           "ask the person to save the project with Save As, or to open it where it is now",
                                           nlohmann::json{{"path", std::string(given)}}));
        }
    }
    if (ownRoot(*resolved, true).empty()) {
        return std::unexpected(
            refusal(ai::ToolErrorCode::PermissionDenied,
                    fmt::format("'{}' is not inside a folder this session may write", given),
                    "session.info lists the write roots",
                    nlohmann::json{{"path", std::string(given)}, {"resolved", resolved->string()}}));
    }
    return resolved;
}

std::optional<ai::ToolError> PathPolicy::projectWriteRefusal() const {
    const fs::path folder = projectFolder();
    if (folder.empty()) {
        return refusal(ai::ToolErrorCode::FailedPrecondition, "this session has no project open",
                       "use project.create or project.open first");
    }
    if (permissions_.projectAccess != ProjectAccess::ReadWrite) {
        return refusal(ai::ToolErrorCode::PermissionDenied, "this session may read the project but not write it",
                       "start a session with projectAccess read-write");
    }
    if (engine_->projectGone()) {
        return refusal(ai::ToolErrorCode::FailedPrecondition, engine_->projectGoneMessage(),
                       "ask the person to save the project with Save As, or to open it where it is now",
                       nlohmann::json{{"path", folder.string()}});
    }
    if (ownRoot(folder, true).empty()) {
        return refusal(ai::ToolErrorCode::PermissionDenied,
                       fmt::format("the open project's folder '{}' is not inside a folder this session may write",
                                   folder.string()),
                       std::string(kRootsRecovery), nlohmann::json{{"path", folder.string()}});
    }
    return std::nullopt;
}

bool PathPolicy::projectWritable() const { return !projectWriteRefusal().has_value(); }

} // namespace avgen::api
