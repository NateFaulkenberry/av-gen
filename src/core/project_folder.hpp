#pragma once

// ADR-3414: the open project's folder can be renamed, moved or thrown away in Finder while Studio works in it. Nothing
// may then make a folder of the old name: the work would go on in a second, nearly empty project. Everything that writes
// into the project asks here first.

#include "core/error.hpp"

#include <filesystem>
#include <string>

namespace avgen {

// Whether the folder of a project that was open is no longer there under its name. An empty path, or a disk that does not
// answer, is not "gone".
[[nodiscard]] bool projectFolderGone(const std::filesystem::path& folder);
// The same as an error a person can read.
[[nodiscard]] Result<void> projectFolderThere(const std::filesystem::path& folder);
// What is said when it is gone. `now`: where it is, when that is known. `goesOnWhen`: AV Gen goes on there by itself
// once this is so ("the render ends"); empty when it does not.
[[nodiscard]] std::string projectGoneMessage(const std::filesystem::path& folder, const std::filesystem::path& now = {},
                                             const std::string& goesOnWhen = {});

// A folder held open, so that it is still known after a rename or a move on the same disk. Does not keep the disk busy.
class FolderWatch {
public:
    FolderWatch() = default;
    ~FolderWatch();
    FolderWatch(FolderWatch&& other) noexcept;
    FolderWatch& operator=(FolderWatch&& other) noexcept;
    FolderWatch(const FolderWatch&) = delete;
    FolderWatch& operator=(const FolderWatch&) = delete;

    void follow(const std::filesystem::path& folder); // empty, or not a folder: follows nothing
    // Where the folder is now; empty when nothing is followed, or the folder was deleted.
    [[nodiscard]] std::filesystem::path where() const;
    // Where the folder is now, when that is another name than it had when it was first followed.
    [[nodiscard]] std::filesystem::path movedTo() const;

private:
    int fd_ = -1;
    std::filesystem::path first_; // `where` when it was first followed
};

// A folder that was moved: a path in it, or the folder itself, with its new name. False for a path that is not in it.
struct FolderMove {
    std::filesystem::path from;
    std::filesystem::path to;
    [[nodiscard]] bool apply(std::filesystem::path& path) const;
    [[nodiscard]] bool apply(std::string& path) const;
};

// Whether the path is in the Trash of a disk.
[[nodiscard]] bool inTrash(const std::filesystem::path& path);

} // namespace avgen
