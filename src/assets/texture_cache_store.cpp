#include "assets/texture_cache_store.hpp"

#include "assets/texture_compression.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <string>
#include <vector>

namespace avgen::assets {

namespace fs = std::filesystem;

namespace {

// `<32 hex>.astc`, or a `<32 hex>.astc.tmp...` a write left behind.
bool ours(const std::string& name, bool* leftover = nullptr) {
    const std::size_t hex = name.find_first_not_of("0123456789abcdef");
    if (hex != 32) {
        return false;
    }
    const std::string rest = name.substr(32);
    if (leftover != nullptr) {
        *leftover = rest.starts_with(".astc.tmp");
    }
    return rest == ".astc" || rest.starts_with(".astc.tmp");
}

bool plainFile(const fs::path& p, struct stat& st) { return ::lstat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode); }
bool plainFolder(const fs::path& p) {
    struct stat st {};
    return ::lstat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

class Lock {
public:
    explicit Lock(const fs::path& file) : fd_(::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644)) {
        held_ = fd_ >= 0 && ::flock(fd_, LOCK_EX | LOCK_NB) == 0;
    }
    ~Lock() {
        if (fd_ >= 0) {
            ::close(fd_); // releases it
        }
    }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    [[nodiscard]] bool held() const { return held_; }

private:
    int fd_;
    bool held_ = false;
};

} // namespace

fs::path sharedTextureCacheDir(const fs::path& cacheRoot) { return cacheRoot.empty() ? fs::path{} : cacheRoot / "textures"; }

void noteTextureUsed(const fs::path& file) {
    struct stat st {};
    if (plainFile(file, st) && std::time(nullptr) - st.st_mtimespec.tv_sec > 24 * 3600) {
        (void)::utimensat(AT_FDCWD, file.c_str(), nullptr, AT_SYMLINK_NOFOLLOW);
    }
}

std::uint64_t trimTextureCache(const fs::path& dir, std::uint64_t most, const std::function<bool()>& stop) {
    if (dir.empty() || !plainFolder(dir)) {
        return 0;
    }
    const Lock lock(dir / ".tidying");
    if (!lock.held()) {
        return 0;
    }
    struct Entry {
        fs::path path;
        std::uint64_t bytes;
        std::time_t used;
    };
    std::vector<Entry> entries;
    std::uint64_t total = 0, removed = 0;
    const std::time_t now = std::time(nullptr);
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        struct stat st {};
        bool leftover = false;
        if (!ours(it->path().filename().string(), &leftover) || !plainFile(it->path(), st)) {
            continue;
        }
        const auto bytes = static_cast<std::uint64_t>(st.st_size);
        if (leftover) {
            if (now - st.st_mtimespec.tv_sec > 24 * 3600 && ::unlink(it->path().c_str()) == 0) {
                removed += bytes;
            }
            continue;
        }
        total += bytes;
        entries.push_back({it->path(), bytes, st.st_mtimespec.tv_sec});
    }
    if (total <= most) {
        return removed;
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return std::pair(a.used, a.path) < std::pair(b.used, b.path); });
    for (const Entry& e : entries) {
        if (total <= most / 10 * 9 || (stop && stop())) {
            break;
        }
        if (::unlink(e.path.c_str()) == 0) {
            removed += e.bytes;
        }
        total -= e.bytes;
    }
    return removed;
}

Result<void> retireProjectTextureCache(const fs::path& project, const fs::path& shared, const std::function<bool()>& stop) {
    const fs::path old = projectTextureCacheDir(project);
    if (project.empty() || shared.empty() || !plainFolder(project / ".avgen") || !plainFolder(old)) {
        return {};
    }
    std::error_code ec;
    fs::create_directories(shared, ec);
    if (ec) {
        return fail("cannot create {}: {}", shared.string(), ec.message());
    }
    std::vector<fs::path> files;
    for (fs::directory_iterator it(old, ec), end; !ec && it != end; it.increment(ec)) {
        files.push_back(it->path());
    }
    for (const fs::path& from : files) {
        if (stop && stop()) {
            return {};
        }
        struct stat st {};
        bool leftover = false;
        if (!ours(from.filename().string(), &leftover) || !plainFile(from, st)) {
            continue;
        }
        const fs::path to = shared / from.filename();
        if (!leftover && !fs::exists(to, ec)) {
            fs::rename(from, to, ec);
            if (!ec) {
                continue;
            }
            // The caches are on another disk: copied beside its name, then renamed, so a reader never sees half of it.
            const fs::path part = to.string() + ".tmp" + std::to_string(::getpid());
            fs::copy_file(from, part, fs::copy_options::overwrite_existing, ec);
            if (!ec) {
                fs::rename(part, to, ec);
            }
            if (ec) {
                const std::string why = ec.message();
                fs::remove(part, ec);
                return fail("cannot write {}: {}", shared.string(), why);
            }
        }
        (void)::unlink(from.c_str());
    }
    (void)::rmdir(old.c_str()); // only when it is empty
    return {};
}

} // namespace avgen::assets
