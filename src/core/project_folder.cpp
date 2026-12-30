#include "core/project_folder.hpp"

#include <fcntl.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <utility>

namespace avgen {

namespace fs = std::filesystem;

bool projectFolderGone(const fs::path& folder) {
    if (folder.empty()) {
        return false;
    }
    std::error_code ec;
    return fs::status(folder, ec).type() == fs::file_type::not_found;
}

std::string projectGoneMessage(const fs::path& folder, const fs::path& now, const std::string& goesOnWhen) {
    std::string out = "The project's folder is no longer at '" + folder.string() + "': it was renamed, moved or deleted while it was open. ";
    if (!now.empty()) {
        out += (inTrash(now) ? "It is in the Trash. " : "It is now '" + now.string() + "'. ");
    }
    out += "Nothing was written to the old place. ";
    return out + (goesOnWhen.empty() ? std::string("Save As keeps your changes.") : "AV Gen goes on there when " + goesOnWhen + ".");
}

Result<void> projectFolderThere(const fs::path& folder) {
    if (projectFolderGone(folder)) {
        return fail("{}", projectGoneMessage(folder));
    }
    return {};
}

FolderWatch::~FolderWatch() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

FolderWatch::FolderWatch(FolderWatch&& other) noexcept : fd_(std::exchange(other.fd_, -1)), first_(std::move(other.first_)) {}

FolderWatch& FolderWatch::operator=(FolderWatch&& other) noexcept {
    std::swap(fd_, other.fd_);
    std::swap(first_, other.first_);
    return *this;
}

void FolderWatch::follow(const fs::path& folder) {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    first_.clear();
    if (folder.empty()) {
        return;
    }
#ifdef O_EVTONLY
    constexpr int how = O_EVTONLY; // the disk can still be ejected
#else
    constexpr int how = O_RDONLY;
#endif
    fd_ = ::open(folder.c_str(), how | O_DIRECTORY | O_CLOEXEC);
    first_ = where();
}

fs::path FolderWatch::where() const {
    if (fd_ < 0) {
        return {};
    }
    fs::path at;
#ifdef F_GETPATH
    char name[MAXPATHLEN];
    if (::fcntl(fd_, F_GETPATH, name) != 0) {
        return {};
    }
    at = name;
#else
    std::error_code ec;
    at = fs::read_symlink("/proc/self/fd/" + std::to_string(fd_), ec);
#endif
    // A deleted folder still gives the name it had.
    struct stat held{};
    struct stat there{};
    if (at.empty() || ::fstat(fd_, &held) != 0 || ::stat(at.c_str(), &there) != 0 || held.st_dev != there.st_dev ||
        held.st_ino != there.st_ino) {
        return {};
    }
    return at;
}

fs::path FolderWatch::movedTo() const {
    const fs::path now = where();
    return now == first_ ? fs::path() : now;
}

bool FolderMove::apply(fs::path& path) const {
    if (from.empty() || !path.is_absolute()) {
        return false;
    }
    const fs::path normal = path.lexically_normal();
    const fs::path rest = normal.lexically_relative(from);
    if (rest.empty() || *rest.begin() == "..") {
        return false;
    }
    path = rest == "." ? to : to / rest;
    return true;
}

bool FolderMove::apply(std::string& path) const {
    fs::path p(path);
    if (!apply(p)) {
        return false;
    }
    path = p.string();
    return true;
}

bool inTrash(const fs::path& path) {
    return std::any_of(path.begin(), path.end(), [](const fs::path& part) { return part == ".Trash" || part == ".Trashes"; });
}

} // namespace avgen
