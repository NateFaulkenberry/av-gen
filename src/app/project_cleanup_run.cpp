#include "app/project_cleanup_run.hpp"

#include "api/open_for_write.hpp"
#include "assets/asset_catalog.hpp"
#include "core/hash.hpp"

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <optional>
#include <set>
#include <span>
#include <unordered_set>
#include <utility>

namespace avgen::app::cleanup {

namespace fs = std::filesystem;

namespace {

class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    Fd& operator=(Fd&& o) noexcept {
        std::swap(fd_, o.fd_);
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    [[nodiscard]] int get() const { return fd_; }
    [[nodiscard]] explicit operator bool() const { return fd_ >= 0; }

private:
    int fd_;
};

// The folders a removal may happen in, whatever a plan says.
bool allowedPlace(const std::string& path) {
    return path.starts_with("art/") || path.starts_with("renders/") || path.starts_with("assets/") ||
           path.starts_with(std::string(kSmallCopies) + "/");
}

std::optional<std::vector<std::string>> safeParts(const std::string& path) {
    std::vector<std::string> parts;
    std::size_t at = 0;
    while (at <= path.size()) {
        const std::size_t end = std::min(path.find('/', at), path.size());
        std::string part = path.substr(at, end - at);
        if (part.empty() || part == "." || part == ".." || part.find('\0') != std::string::npos) {
            return std::nullopt;
        }
        parts.push_back(std::move(part));
        at = end + 1;
    }
    return parts.size() < 2 ? std::nullopt : std::optional(std::move(parts));
}

struct Place {
    Fd folder;
    std::string name;
};
// The folder a file is in, opened from the project's part by part; no part may be a link.
std::optional<Place> reach(int root, const std::string& path) {
    const auto parts = safeParts(path);
    if (!parts) {
        return std::nullopt;
    }
    Fd at(::openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (std::size_t i = 0; at && i + 1 < parts->size(); ++i) {
        at = Fd(::openat(at.get(), (*parts)[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    }
    if (!at) {
        return std::nullopt;
    }
    return Place{std::move(at), parts->back()};
}

bool ordinary(const struct stat& st, dev_t device) { return S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_dev == device; }
bool same(const struct stat& a, const struct stat& b) {
    return a.st_ino == b.st_ino && a.st_dev == b.st_dev && a.st_size == b.st_size && a.st_mtimespec.tv_sec == b.st_mtimespec.tv_sec &&
           a.st_mtimespec.tv_nsec == b.st_mtimespec.tv_nsec;
}

std::optional<std::string> hashOf(int fd, const std::function<bool()>& stop) {
    Sha256 hash;
    std::vector<std::uint8_t> buffer(std::size_t{1} << 20);
    for (;;) {
        if (stop && stop()) {
            return std::nullopt;
        }
        const ssize_t n = ::read(fd, buffer.data(), buffer.size());
        if (n < 0) {
            return std::nullopt;
        }
        if (n == 0) {
            return hash.finishHex();
        }
        hash.update(std::span(buffer.data(), static_cast<std::size_t>(n)));
    }
}

class Runner {
public:
    Runner(const fs::path& project, int root, dev_t device, const Plan& plan, const RunHooks& hooks)
        : project_(project), root_(root), device_(device), plan_(plan), hooks_(hooks) {}

    RunReport run() {
        std::vector<const Item*> files, records;
        for (const Item& i : plan_.items) {
            if (i.action != Action::Keep) {
                (i.after.empty() ? files : records).push_back(&i);
            }
        }
        for (const auto* list : {&files, &records}) { // a record last: it is what says who made the files
            for (const Item* i : *list) {
                if (stopped()) {
                    report_.stopped = true;
                    return std::move(report_);
                }
                if (const std::string why = one(*i); !why.empty()) {
                    if (stopped()) {
                        report_.stopped = true;
                        return std::move(report_);
                    }
                    report_.skipped.push_back({i->path, why});
                }
            }
        }
        removeEmptyFolders();
        return std::move(report_);
    }

private:
    [[nodiscard]] bool stopped() const { return hooks_.stop && hooks_.stop(); }

    // Empty: removed. Otherwise why it was left.
    std::string one(const Item& item) {
        if (!allowedPlace(item.path)) {
            return "not in a folder the clean-up may touch";
        }
        std::optional<Place> place = reach(root_, item.path);
        if (!place) {
            return "its folder is gone or is a link";
        }
        const int dir = place->folder.get();
        struct stat before {};
        if (::fstatat(dir, place->name.c_str(), &before, AT_SYMLINK_NOFOLLOW) != 0) {
            return "gone already";
        }
        if (!ordinary(before, device_)) {
            return "a link, or a file with a second name";
        }
        if (static_cast<std::uint64_t>(before.st_size) != item.bytes || static_cast<std::int64_t>(before.st_mtimespec.tv_sec) != item.modified) {
            return "changed since the plan";
        }
        for (const std::string& p : item.after) {
            if (exists(p)) {
                return "one of its renders is still there";
            }
        }
        if (!item.sha256.empty()) {
            const Fd file(::openat(dir, place->name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
            struct stat opened {};
            if (!file || ::fstat(file.get(), &opened) != 0 || !same(before, opened)) {
                return "changed since the plan";
            }
            const auto hash = hashOf(file.get(), hooks_.stop);
            if (!hash) {
                return "it could not be read";
            }
            if (*hash != item.sha256) {
                return "its content is not what the record says";
            }
        } else if (item.after.empty() && !item.path.starts_with(std::string(kSmallCopies) + "/") &&
                   !item.path.starts_with("renders/visual-review/crops/")) {
            return "nothing says what it should hold"; // a plan never asks for this
        }
        for (const std::string& need : item.needs) {
            const Item* n = plan_.find(need);
            if (n == nullptr || n->action != Action::Keep || !stillThere(need, &need == &item.needs.front() ? item.twinSha256 : std::string{})) {
                return "what stands in for it is not there";
            }
        }
        if (const std::string why = copies(item); !why.empty()) {
            return why;
        }
        if (hooks_.beforeRemoveForTest) {
            hooks_.beforeRemoveForTest(item.path);
        }
        // The hash took time, and so may a copy have: the same file must still be there.
        struct stat now {};
        if (::fstatat(dir, place->name.c_str(), &now, AT_SYMLINK_NOFOLLOW) != 0 || !ordinary(now, device_) || !same(before, now)) {
            return "changed while it was looked at";
        }
        if (stopped()) {
            return "stopped";
        }
        if (::unlinkat(dir, place->name.c_str(), 0) != 0) {
            return std::string("it could not be removed: ") + std::strerror(errno);
        }
        report_.removed.push_back(item.path);
        report_.bytes += item.bytes;
        return {};
    }

    [[nodiscard]] bool exists(const std::string& path) const {
        const auto place = reach(root_, path);
        struct stat st {};
        return place && ::fstatat(place->folder.get(), place->name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
    }
    [[nodiscard]] bool stillThere(const std::string& path, const std::string& sha) const {
        const auto place = reach(root_, path);
        if (!place) {
            return false;
        }
        const Fd file(::openat(place->folder.get(), place->name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        struct stat st {};
        if (!file || ::fstat(file.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0) {
            return false;
        }
        return sha.empty() || hashOf(file.get(), hooks_.stop) == sha;
    }

    // The small copy of a picture and the marked moments of a clip, written before the original goes.
    std::string copies(const Item& item) {
        std::vector<std::pair<std::string, std::function<Result<void>(const fs::path&)>>> wanted;
        const fs::path from = project_ / item.path;
        if (item.action == Action::Small) {
            if (!hooks_.smallCopy) {
                return "its small copy could not be made";
            }
            wanted.emplace_back(smallCopyName(item.path), [&](const fs::path& to) { return hooks_.smallCopy(from, to); });
        }
        for (const double seconds : item.clipFrames) {
            if (!hooks_.clipFrame) {
                return "its marked moment could not be saved";
            }
            wanted.emplace_back(markedCopyName(item.path, seconds), [&, seconds](const fs::path& to) { return hooks_.clipFrame(from, seconds, to); });
        }
        if (wanted.empty()) {
            return {};
        }
        // Made one part at a time: no part of .avgen/studio/kept may be a link.
        Fd at(::openat(root_, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        for (const char* part : {".avgen", "studio", "kept"}) {
            (void)::mkdirat(at.get(), part, 0777);
            at = Fd(::openat(at.get(), part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (!at) {
                return "its small copy could not be made";
            }
        }
        for (const auto& [name, write] : wanted) {
            struct stat st {};
            if (::fstatat(at.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
                continue; // from a run that was cut off after it
            }
            const std::string part = "." + name + ".part.jpg";
            (void)::unlinkat(at.get(), part.c_str(), 0);
            const fs::path to = project_ / std::string(kSmallCopies) / part;
            const Result<void> made = write(to);
            const bool whole = made && ::fstatat(at.get(), part.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
            if (!whole || ::renameat(at.get(), part.c_str(), at.get(), name.c_str()) != 0) {
                (void)::unlinkat(at.get(), part.c_str(), 0);
                return "its small copy could not be made";
            }
            ++report_.smallCopies;
        }
        return {};
    }

    // Folders this run emptied, and the ones above them, except the ones agents start from.
    void removeEmptyFolders() {
        std::set<std::string, std::greater<>> folders; // deepest first
        for (const std::string& p : report_.removed) {
            for (std::size_t cut = p.rfind('/'); cut != std::string::npos && cut > 0; cut = p.rfind('/', cut - 1)) {
                folders.insert(p.substr(0, cut));
            }
        }
        static const std::unordered_set<std::string> stay{
            "art", "renders", "assets", "art/src", "art/src/blender", "art/work", "art/out", "art/preview", "art/materials", "assets/models",
            "assets/textures", "assets/environments", "renders/checks", "renders/review", "renders/visual-review", "renders/visual-review/crops",
            ".avgen", ".avgen/studio", std::string(kSmallCopies)};
        for (const std::string& f : folders) {
            if (stay.contains(f)) {
                continue;
            }
            if (const auto place = reach(root_, f)) {
                (void)::unlinkat(place->folder.get(), place->name.c_str(), AT_REMOVEDIR); // only when it is empty
            }
        }
    }

    const fs::path& project_;
    int root_;
    dev_t device_;
    const Plan& plan_;
    const RunHooks& hooks_;
    RunReport report_;
};

} // namespace

Result<RunReport> runCleanup(const fs::path& project, const Plan& plan, const RunHooks& hooks) {
    if (!plan.refused.empty()) {
        return fail("{}", plan.refused);
    }
    if (!plan.unread.empty()) {
        return fail("the plan is not whole: a source's links were not read");
    }
    const Fd root(::open(project.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    struct stat st {};
    if (!root || ::fstat(root.get(), &st) != 0) {
        return fail("the project's folder could not be opened");
    }
    return Runner(project, root.get(), st.st_dev, plan, hooks).run();
}

namespace {
fs::path leavingFile(const fs::path& project) { return project / ".avgen" / "studio" / "leaving-assets.json"; }
} // namespace

Result<void> noteLeavingAssets(const fs::path& project, const Plan& plan) {
    nlohmann::json files = nlohmann::json::array();
    for (const Item& i : plan.items) {
        if (i.action == Action::Go && i.path.starts_with("assets/")) {
            files.push_back({{"path", i.path}, {"sha256", i.sha256}});
        }
    }
    if (files.empty()) {
        return {};
    }
    return api::writeFileAtomic(leavingFile(project), nlohmann::json{{"files", files}}.dump(1) + "\n");
}

Result<void> settleAssetList(const fs::path& project) {
    const fs::path note = leavingFile(project);
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(note, ec))) {
        return {};
    }
    nlohmann::json left;
    {
        std::ifstream in(note);
        left = nlohmann::json::parse(in, nullptr, false);
    }
    auto manifest = assets::readManifest(project);
    if (!manifest) {
        return std::unexpected(manifest.error());
    }
    const std::size_t before = manifest->assets.size();
    if (left.is_object() && left.contains("files") && left["files"].is_array()) {
        for (const nlohmann::json& f : left["files"]) {
            if (!f.is_object()) {
                continue;
            }
            const std::string path = f.value("path", std::string{}), sha = f.value("sha256", std::string{});
            const fs::file_status st = fs::symlink_status(project / path, ec);
            if (path.empty() || sha.empty() || st.type() != fs::file_type::not_found) {
                continue; // still there, or it cannot be told
            }
            std::erase_if(manifest->assets, [&](const assets::ManifestEntry& e) { return e.path == path && e.sha256 == sha; });
        }
    }
    if (manifest->assets.size() != before) {
        if (auto r = api::writeFileAtomic(assets::manifestPath(project), manifest->toJson().dump(2) + "\n"); !r) {
            return r;
        }
    }
    fs::remove(note, ec);
    return {};
}

} // namespace avgen::app::cleanup
