#pragma once

// What a run of an art application left on disk, handled as what it is: files a script chose (ADR-3155, ADR-3194).
//
// Studio can read more than a run can: Claude Code's folder, the person's documents. So a run that leaves a link where
// Studio looks for its answer could have Studio read such a file and hand it back, and a link where Studio writes could
// have it overwrite one. Every read of a run's result, log or scene, and every write into a place a run could write, goes
// through here: never through a symbolic link, never to or from a file with a second name (a hard link), never a pipe or a
// device, and never more than a named size.

#include "core/error.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

namespace avgen::ai {

// An open folder, closed with the object. -1: none.
class FolderHandle {
public:
    FolderHandle() = default;
    explicit FolderHandle(int fd) : fd_(fd) {}
    ~FolderHandle();
    FolderHandle(FolderHandle&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    FolderHandle& operator=(FolderHandle&& other) noexcept;
    FolderHandle(const FolderHandle&) = delete;
    FolderHandle& operator=(const FolderHandle&) = delete;
    [[nodiscard]] int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

// `folder` itself, held open: whatever takes its name afterwards, what is read through the handle is this folder's. Its
// last part may not be a link.
[[nodiscard]] Result<FolderHandle> openRunFolder(const std::filesystem::path& folder);

// A new folder nobody else can have made, in `parent`: its path, and it held open.
struct NewRunFolder {
    std::filesystem::path path;
    FolderHandle handle;
};
[[nodiscard]] Result<NewRunFolder> makeRunFolder(const std::filesystem::path& parent);

// A folder, and not a link to one. A run may write its scratch folder whole, so it could have put a link in its place.
[[nodiscard]] bool isRealFolder(const std::filesystem::path& folder);

// Whether the folder has an entry of that name (a link counts, and is not followed).
[[nodiscard]] bool runFileThere(const FolderHandle& folder, const std::string& name);

// The file `name` of the folder, at most `cap` bytes; `over` says it had more. Fails for anything but a plain file with one
// name.
[[nodiscard]] Result<std::string> readRunFile(const FolderHandle& folder, const std::string& name, std::size_t cap, bool& over);
// The same, by path. A file that is not there, or not a plain one, is an error.
[[nodiscard]] Result<std::string> readRunFile(const std::filesystem::path& file, std::size_t cap, bool& over);
// The last `cap` bytes of a log from `offset` on; empty when it cannot be read.
[[nodiscard]] std::string readRunLog(const std::filesystem::path& file, std::uint64_t offset, std::size_t cap);
// For a file another reader opens by its path (an image decoder), once the run that wrote it has ended: fails unless it is
// a plain file with one name.
[[nodiscard]] Result<void> checkRunFile(const std::filesystem::path& file);

// The folder `<art>/<parts...>`, made when missing. Fails when one of the parts is a link or not a folder; `art` itself is
// the project's own and may be anything.
[[nodiscard]] Result<FolderHandle> openArtFolder(const std::filesystem::path& art, const std::filesystem::path& below);

// Copies a run's file into an art folder as `name`: read as readRunFile does, written to a new file renamed over the old
// one, so a link left at the destination is replaced and never written through. The file it replaces is kept as `backup`
// (empty: not kept).
[[nodiscard]] Result<void> keepRunFile(const FolderHandle& from, const std::string& file, const FolderHandle& to,
                                       const std::string& name, const std::string& backup);
// Studio's own text into an art folder, the same way.
[[nodiscard]] Result<void> keepText(const FolderHandle& to, const std::string& name, const std::string& text,
                                    const std::string& backup);

// Renames `from`, a file of the folder, to `name`, keeping the file that had the name as `backup` (empty: not kept). If any
// step fails, `name` is again the file it was and the older backup is untouched. The two above end with this.
[[nodiscard]] Result<void> putInPlace(const FolderHandle& in, const std::string& from, const std::string& name,
                                      const std::string& backup);

// Before Studio writes `file` by its path into the project (`project`/art/...): makes its folders as openArtFolder does,
// and removes a link (or a second name) left where the file goes.
[[nodiscard]] Result<void> clearArtTarget(const std::filesystem::path& project, const std::filesystem::path& file);

} // namespace avgen::ai
