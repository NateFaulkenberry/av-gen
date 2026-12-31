#include "ai/run_files.hpp"

#include "core/project_folder.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <functional>
#include <random>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;

namespace {

std::atomic<int> gTempCounter{0};

// One name of a folder: no separator, not the folder or its parent.
bool plainName(const std::string& name) {
    return !name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos &&
           name.find('\0') == std::string::npos;
}

Result<FolderHandle> openRunFile(const FolderHandle& folder, const std::string& name) {
    if (!folder || !plainName(name)) {
        return fail("'{}' is not there", name);
    }
    // O_NONBLOCK: a pipe left there is opened at once and refused below, not waited on.
    FolderHandle file(::openat(folder.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!file) {
        return fail("'{}' is not there ({})", name, std::strerror(errno));
    }
    struct stat st{};
    if (::fstat(file.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
        return fail("'{}' is not a plain file of the run's own", name);
    }
    return file;
}

Result<void> writeAll(int fd, const char* data, std::size_t size) {
    for (std::size_t done = 0; done < size;) {
        const ssize_t n = ::write(fd, data + done, size - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return fail("{}", std::strerror(errno));
        }
        done += static_cast<std::size_t>(n);
    }
    return {};
}

// A new file in `to`, filled by `fill`, then renamed to `name`.
Result<void> replaceIn(const FolderHandle& to, const std::string& name, const std::string& backup,
                       const std::function<Result<void>(int)>& fill) {
    if (!to || !plainName(name) || (!backup.empty() && !plainName(backup))) {
        return fail("cannot write '{}'", name);
    }
    const std::string temp = fmt::format(".{}.avgen-{}-{}", name, ::getpid(), gTempCounter.fetch_add(1));
    const int out = ::openat(to.get(), temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (out < 0) {
        return fail("cannot write '{}': {}", name, std::strerror(errno));
    }
    Result<void> ok = fill(out);
    if (::close(out) != 0 && ok) {
        ok = fail("{}", std::strerror(errno));
    }
    if (ok) {
        ok = putInPlace(to, temp, name, backup);
    }
    if (!ok) {
        (void)::unlinkat(to.get(), temp.c_str(), 0);
        return fail("cannot write '{}': {}", name, ok.error().message);
    }
    return {};
}

} // namespace

Result<void> putInPlace(const FolderHandle& in, const std::string& from, const std::string& name, const std::string& backup) {
    const auto rename = [&](const std::string& a, const std::string& b) {
        return ::renameat(in.get(), a.c_str(), in.get(), b.c_str()) == 0;
    };
    struct stat old{};
    const bool keep = !backup.empty() && ::fstatat(in.get(), name.c_str(), &old, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(old.st_mode);
    // The file that is there waits under a name of its own until the new one is in place, so an older backup is only
    // replaced once this has worked.
    const std::string aside = from + ".old";
    if (keep && !rename(name, aside)) {
        return fail("{}", std::strerror(errno));
    }
    int error = 0;
    if (!rename(from, name)) {
        error = errno;
    } else if (keep && !rename(aside, backup)) {
        error = errno;
    }
    if (error == 0) {
        return {};
    }
    if (keep && !rename(aside, name)) {
        return fail("{}; the file that was there is now '{}'", std::strerror(error), aside);
    }
    return fail("{}", std::strerror(error));
}

FolderHandle::~FolderHandle() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

FolderHandle& FolderHandle::operator=(FolderHandle&& other) noexcept {
    std::swap(fd_, other.fd_);
    return *this;
}

Result<FolderHandle> openRunFolder(const fs::path& folder) {
    FolderHandle out(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!out) {
        return fail("cannot open the folder '{}': {}", folder.string(), std::strerror(errno));
    }
    return out;
}

Result<NewRunFolder> makeRunFolder(const fs::path& parent) {
    auto in = openRunFolder(parent); // not through a link a run left in the parent's place
    if (!in) {
        return std::unexpected(in.error());
    }
    std::random_device random;
    for (int tries = 0; tries < 16; ++tries) {
        const std::string name = fmt::format("run-{:08x}{:08x}", random(), random());
        if (::mkdirat(in->get(), name.c_str(), 0700) != 0) {
            if (errno == EEXIST) {
                continue;
            }
            break;
        }
        FolderHandle made(::openat(in->get(), name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!made) {
            break;
        }
        return NewRunFolder{parent / name, std::move(made)};
    }
    return fail("cannot make a folder in '{}': {}", parent.string(), std::strerror(errno));
}

bool isRealFolder(const fs::path& folder) {
    struct stat st{};
    return ::lstat(folder.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool runFileThere(const FolderHandle& folder, const std::string& name) {
    struct stat st{};
    return folder && ::fstatat(folder.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
}

Result<std::string> readRunFile(const FolderHandle& folder, const std::string& name, std::size_t cap, bool& over) {
    over = false;
    auto file = openRunFile(folder, name);
    if (!file) {
        return std::unexpected(file.error());
    }
    std::string out;
    char buf[65536];
    for (;;) {
        const ssize_t n = ::read(file->get(), buf, sizeof buf);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            return fail("'{}' cannot be read: {}", name, std::strerror(errno));
        }
        if (n == 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
        if (out.size() > cap) {
            out.resize(cap);
            over = true;
            break;
        }
    }
    return out;
}

Result<std::string> readRunFile(const fs::path& file, std::size_t cap, bool& over) {
    over = false;
    auto folder = openRunFolder(file.parent_path());
    if (!folder) {
        return std::unexpected(folder.error());
    }
    return readRunFile(*folder, file.filename().string(), cap, over);
}

std::string readRunLog(const fs::path& path, std::uint64_t offset, std::size_t cap) {
    auto folder = openRunFolder(path.parent_path());
    if (!folder) {
        return {};
    }
    auto file = openRunFile(*folder, path.filename().string());
    struct stat st{};
    if (!file || ::fstat(file->get(), &st) != 0) {
        return {};
    }
    const auto size = static_cast<std::uint64_t>(st.st_size);
    if (size <= offset) {
        return {};
    }
    const std::uint64_t from = size - offset > cap ? size - cap : offset;
    std::string out(static_cast<std::size_t>(size - from), '\0');
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n = ::pread(file->get(), out.data() + done, out.size() - done, static_cast<off_t>(from + done));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        done += static_cast<std::size_t>(n);
    }
    out.resize(done);
    return out;
}

Result<void> checkRunFile(const fs::path& path) {
    auto folder = openRunFolder(path.parent_path());
    if (!folder) {
        return std::unexpected(folder.error());
    }
    if (auto file = openRunFile(*folder, path.filename().string()); !file) {
        return std::unexpected(file.error());
    }
    return {};
}

Result<FolderHandle> openArtFolder(const fs::path& art, const fs::path& below) {
    FolderHandle at(::open(art.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!at) {
        return fail("cannot open '{}': {}", art.string(), std::strerror(errno));
    }
    for (const fs::path& part : below) {
        const std::string name = part.string();
        if (name.empty() || name == ".") {
            continue;
        }
        if (!plainName(name)) {
            return fail("'{}' is not a folder of the project's", (art / below).string());
        }
        if (::mkdirat(at.get(), name.c_str(), 0755) != 0 && errno != EEXIST) {
            return fail("cannot make the folder '{}': {}", (art / below).string(), std::strerror(errno));
        }
        at = FolderHandle(::openat(at.get(), name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!at) {
            return fail("'{}' is not a folder of the project's", (art / below).string());
        }
    }
    return at;
}

Result<void> keepRunFile(const FolderHandle& from, const std::string& file, const FolderHandle& to, const std::string& name,
                         const std::string& backup) {
    auto in = openRunFile(from, file);
    if (!in) {
        return std::unexpected(in.error());
    }
    return replaceIn(to, name, backup, [&](int out) -> Result<void> {
        char buf[1 << 16];
        for (;;) {
            const ssize_t n = ::read(in->get(), buf, sizeof buf);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0) {
                return fail("{}", std::strerror(errno));
            }
            if (n == 0) {
                return {};
            }
            if (auto w = writeAll(out, buf, static_cast<std::size_t>(n)); !w) {
                return w;
            }
        }
    });
}

Result<void> keepText(const FolderHandle& to, const std::string& name, const std::string& text, const std::string& backup) {
    return replaceIn(to, name, backup, [&](int out) { return writeAll(out, text.data(), text.size()); });
}

Result<void> clearArtTarget(const fs::path& project, const fs::path& file) {
    const fs::path below = file.lexically_relative(project / "art");
    if (below.empty() || *below.begin() == "..") {
        return fail("'{}' is not in the project's art folder", file.string());
    }
    if (auto there = projectFolderThere(project); !there) {
        return there;
    }
    std::error_code ec;
    fs::create_directories(project / "art", ec);
    auto folder = openArtFolder(project / "art", below.parent_path());
    if (!folder) {
        return std::unexpected(folder.error());
    }
    const std::string name = below.filename().string();
    struct stat st{};
    if (::fstatat(folder->get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
        (!S_ISREG(st.st_mode) || st.st_nlink != 1)) {
        if (::unlinkat(folder->get(), name.c_str(), 0) != 0) {
            return fail("cannot replace '{}': {}", file.string(), std::strerror(errno));
        }
    }
    return {};
}

} // namespace avgen::ai
