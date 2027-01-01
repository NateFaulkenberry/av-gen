#pragma once

// Session permissions and the one place a client-supplied path is resolved (ADR-2153, Engine API S1).
//
// Before this, every tool that took a path resolved it itself: against the process's working directory,
// tested against `ToolContext::contentRoots` for a read and against nothing at all for a write, and refused
// with whichever code its author picked (`NotFound` for "outside the roots", `Unavailable` for "no root").
// An agent could not tell "missing" from "forbidden", and a relative path meant whatever folder the
// process happened to start in.
//
// Now a tool asks the session's policy, through `ToolContext::paths()`:
//
//   - `forRead(given)`  : the path resolved and inside a readable root, or `PermissionDenied` / `NotFound`;
//   - `forWrite(given)` : the path resolved and inside a writable root, or `PermissionDenied`;
//   - `projectWritable()`: whether the open project's folder may be written (imports, saves).
//
// Resolution:
//
//   1. A relative path is relative to the open project's folder; with no project open, to the first write
//      root. Never to the process's working directory: a session started from `/` and one started from the
//      project folder resolve `assets/a.glb` the same way.
//   2. It is made absolute and canonical (`weakly_canonical`: `..` and symlinks are resolved) BEFORE the
//      containment test, because a prefix test on an unresolved path is not a containment test --
//      "<root>/../../etc/passwd" starts with the root. This is `ToolContext::resolveContent`'s algorithm,
//      moved here; that function is gone.
//   3. Write roots are implicitly readable.
//   4. `asset://project/<p>` is an asset id (ADR-2156, stage S3): the file `<project>/assets/<p>`, resolved by
//      `AssetRegistry::resolve` anchored to the open PROJECT's folder (not the scene file's, which is the
//      engine registry's base), then held to `<project>/assets` on its canonical form -- so `..` and a
//      symlink that leaves the folder are refused -- and then to the same root test as any path. Every tool
//      that takes a file therefore takes an id too, with no resolution of its own. Other `asset://` schemes
//      are refused with `Unsupported` (`asset://engine/` is reserved).
//
// Studio's assistant has one thing more (ADR-3192): the folders the person lists in Settings > Claude > Readable folders,
// and the places that stay closed whatever Settings says, from the same function that builds each Claude launch's rules
// (ai::resolveReadAccess, through ControlPlane::readAccessNow). They are asked for at each call, so a changed setting
// holds from the next one.
//
//   - `forImport(given)`: what `forRead` allows, and a file in a readable folder. Only for a tool that looks at one file
//     or copies it into the project (asset.get, inspect, preview, import, the two audio imports, a named listing);
//     nothing it returns may be stored in a document.
//   - A closed place is refused in every read root and readable folder, and so is a hard link there (a second name for a
//     file whose first name may be anywhere).
//   - A session with no such source (the person's own, `avgen serve`, MCP) is as it was: `forImport` is `forRead`.
//
// The engine's own resources (shaders, built-in content, help) are not gated: permissions apply to paths a
// client names and to files the session writes.

#include "ai/file_access.hpp"
#include "ai/tool_api.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app {
class Engine;
} // namespace avgen::app

namespace avgen::api {

enum class ProjectAccess : std::uint8_t {
    None,      // no project tool may run (a session that only inspects the engine's catalogue)
    Read,      // a project may be opened and read; nothing that changes or writes it runs
    ReadWrite, // the default
};
[[nodiscard]] const char* projectAccessName(ProjectAccess access);

// Fixed when the session is created. `Session::narrow` may take permissions away; nothing adds them.
struct SessionPermissions {
    std::vector<std::filesystem::path> readRoots;
    std::vector<std::filesystem::path> writeRoots; // implicitly readable
    // The open project's folder is a read AND write root, whichever folder that is at the moment of the
    // call (owner decision 1, for Studio's assistant). A rule rather than a path, so it follows every way a
    // project is opened -- File > Open, a recent file, `project.open`, `--project` -- without each of them
    // having to remember to refresh a list. Off for every other client.
    bool openProjectFolder = false;
    ProjectAccess projectAccess = ProjectAccess::ReadWrite;
    bool gpu = true;          // may start GPU work (render jobs: stage S6)
    bool subprocess = false;  // may start a child process (performance.profile_scene and its family)
    bool liveControl = false; // OSC/MIDI listeners; set only by the editor's own rule (app/cli_batch.hpp)
    bool network = false;     // ADR-3102: may fetch from the web (reference.fetch_image); Studio's assistant, --allow-network

    // True when every permission here is also granted by `wider`: a subset of its roots (each root inside
    // one of `wider`'s), no flag `wider` lacks, and no greater project access.
    [[nodiscard]] bool within(const SessionPermissions& wider) const;
    [[nodiscard]] nlohmann::json toJson() const;
};

// Where the readable folders and the closed places come from (Studio's assistant); empty for every other session.
using ReadAccessSource = std::function<ai::ReadAccess()>;

using PathResult = std::expected<std::filesystem::path, ai::ToolError>;

// The refusal a session with no roots at all gives a path tool. One sentence, so every tool says the same.
[[nodiscard]] ai::ToolError noRootsRefusal(std::string_view what);

class PathPolicy {
public:
    // No roots: refuses every path (the right default -- a session that was never told where it may read
    // must not have somewhere guessed for it).
    PathPolicy() = default;
    // `engine` supplies the open project's folder, read at each call (host thread). Null: no project.
    // `access`, when given, is asked once, at the first path this policy judges.
    PathPolicy(SessionPermissions permissions, const app::Engine* engine, ReadAccessSource access = {});

    // A path the session may read. `PermissionDenied` outside every readable root (details.path is what
    // was given, details.resolved what it resolved to), `NotFound` when it is inside but does not exist,
    // `InvalidArguments` when empty. An `asset://project/` id resolves as described above (`FailedPrecondition`
    // with no project open, `PermissionDenied` when it leaves the project's assets folder); another
    // `asset://` scheme is `Unsupported`.
    [[nodiscard]] PathResult forRead(std::string_view given) const;
    // The same, and a file in one of the person's readable folders: for a tool that only looks at the file or copies it
    // into the project. A tool that would keep the path, open it as a project or load what it names uses `forRead`.
    [[nodiscard]] PathResult forImport(std::string_view given) const;
    // The person's readable folders decide what this session reads (Studio's assistant).
    [[nodiscard]] bool hasReadableFolders() const { return static_cast<bool>(source_); }
    // Those folders, resolved, now; empty without the source.
    [[nodiscard]] std::vector<std::filesystem::path> readableFolders() const;
    // `file` is in a place that stays closed (false without the source). For a listing; a read asks forRead/forImport.
    [[nodiscard]] bool closed(const std::filesystem::path& file) const;
    // What session.info reports: the permissions, and `readableFolders`.
    [[nodiscard]] nlohmann::json permissionsJson() const;
    // A path the session may write (it need not exist). `PermissionDenied` outside every writable root.
    [[nodiscard]] PathResult forWrite(std::string_view given) const;
    // A project is open, the session may write projects, and the project's folder is inside a writable
    // root. What `project.save` and the import tools need before they write beside the project file.
    [[nodiscard]] bool projectWritable() const;
    // Why not, as a refusal; empty when it is.
    [[nodiscard]] std::optional<ai::ToolError> projectWriteRefusal() const;

    // The open project's folder, absolute, or empty.
    [[nodiscard]] std::filesystem::path projectFolder() const;
    // Where a bare name (`project.create {name}`) lives: the first write root, or empty.
    [[nodiscard]] std::filesystem::path firstWriteRoot() const;
    // The asset id of a file in the open project's assets folder (`asset://project/models/x.glb`), the form
    // `AssetRegistry::assetId` gives anchored to the project folder; empty for any other file or no project.
    [[nodiscard]] std::string assetIdFor(const std::filesystem::path& file) const;
    // The folders a listing may look in: the read roots, then the
    // open project's folder when the session may read it. Write roots are readable but not walked: in
    // Studio the first one is every project the person has, and a listing of all of them is not "media
    // you could import".
    [[nodiscard]] std::vector<std::filesystem::path> searchRoots() const;
    // The same as the folders a listing walks whole (`asset.list_importable`, `world.list_recipes`): of an open project
    // that lies in a folder holding far more, only its own folders (ADR-3457).
    [[nodiscard]] std::vector<std::filesystem::path> walkRoots() const;
    // Whether the session can read anything at all (any root, or the open project folder rule).
    [[nodiscard]] bool hasAnyRoot() const;
    // ADR-2208: named inside a root before links are followed (never an access answer; see path_policy.cpp).
    [[nodiscard]] bool namedInside(const std::filesystem::path& full) const;
    [[nodiscard]] const SessionPermissions& permissions() const { return permissions_; }

private:
    enum class Purpose : std::uint8_t { Use, Import };
    enum class Admitted : std::uint8_t { No, Own, Read }; // Own: a write root or the open project
    struct Access {
        std::vector<std::filesystem::path> folders;
        ai::ClosedPlaces closed;
        std::vector<std::filesystem::path> shared;
    };
    [[nodiscard]] const Access* access() const; // null without a source
    [[nodiscard]] PathResult resolve(std::string_view given) const;
    [[nodiscard]] PathResult read(std::string_view given, Purpose purpose) const;
    [[nodiscard]] Admitted admitted(const std::filesystem::path& target, Purpose purpose) const;
    // projectFolder(), or empty where the assistant may not have it: a project file loose in Downloads, on the Desktop or in
    // the home folder does not open that folder (ADR-3449).
    [[nodiscard]] std::filesystem::path openFolder() const;
    // The write root or project folder that holds `full`, or empty.
    [[nodiscard]] std::filesystem::path ownRoot(const std::filesystem::path& full, bool forWriting) const;
    // `asset://project/<p>` -> the project-anchored registry, held to `<project>/assets` (ADR-2156).
    [[nodiscard]] PathResult resolveAssetId(std::string_view id) const;

    SessionPermissions permissions_;
    const app::Engine* engine_ = nullptr;
    ReadAccessSource source_;
    mutable std::shared_ptr<const Access> access_; // asked for once per policy, which is once per call
};

// True when `full` is `root` or below it, after both are made canonical. Exposed for the compensation log
// and the tests; the policy uses it for every containment answer.
[[nodiscard]] bool pathInside(const std::filesystem::path& full, const std::filesystem::path& root);

} // namespace avgen::api
