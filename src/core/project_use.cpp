#include "core/project_use.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <utility>

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc_info.h>
#endif
#include <unistd.h>

namespace avgen::project_use {

namespace fs = std::filesystem;

namespace {
struct Held {
    std::mutex mutex;
    fs::path record; // empty: not announced
    std::map<fs::path, int> folders;
};
Held& held() {
    static Held* h = new Held; // holds may be let go while the process ends
    return *h;
}

// Under the mutex. Written beside and renamed, so a reader never sees half of one.
void write(const Held& h) {
    if (h.record.empty()) {
        return;
    }
    const fs::path part = h.record.string() + ".part";
    {
        std::ofstream out(part, std::ios::trunc | std::ios::binary);
        out << processStart(::getpid()) << '\n';
        for (const auto& [folder, n] : h.folders) {
            out << folder.string() << '\n';
        }
        if (!out.flush()) {
            return;
        }
    }
    std::error_code ec;
    fs::rename(part, h.record, ec);
}
} // namespace

fs::path recordFolder() {
#if defined(__APPLE__)
    std::string name(1024, '\0');
    const std::size_t n = ::confstr(_CS_DARWIN_USER_TEMP_DIR, name.data(), name.size());
    if (n > 1 && n <= name.size()) {
        name.resize(n - 1);
        return fs::path(name) / "avgen-open-projects";
    }
#endif
    return {};
}

std::uint64_t processStart(int pid) {
#if defined(__APPLE__)
    proc_bsdinfo info{};
    if (pid > 0 && ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == static_cast<int>(sizeof(info))) {
        return info.pbi_start_tvsec * 1'000'000ull + info.pbi_start_tvusec;
    }
#endif
    (void)pid;
    return 0;
}

void announce(const fs::path& folder) {
    if (folder.empty()) {
        return;
    }
    std::error_code ec;
    fs::create_directories(folder, ec);
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const int pid = std::atoi(it->path().filename().c_str());
        if (pid > 0 && pid != ::getpid() && processStart(pid) == 0) {
            std::error_code gone;
            fs::remove(it->path(), gone);
        }
    }
    Held& h = held();
    const std::lock_guard lock(h.mutex);
    if (h.record.empty()) {
        std::atexit([] {
            Held& at = held();
            const std::lock_guard end(at.mutex);
            std::error_code gone;
            fs::remove(at.record, gone);
            at.record.clear();
        });
    }
    h.record = folder / std::to_string(::getpid());
    write(h);
}

std::optional<std::vector<fs::path>> recordOf(int pid, const fs::path& folder) {
    std::ifstream in(folder / std::to_string(pid), std::ios::binary);
    std::string line;
    if (folder.empty() || !std::getline(in, line) || line.empty() || std::strtoull(line.c_str(), nullptr, 10) != processStart(pid)) {
        return std::nullopt;
    }
    std::vector<fs::path> out;
    while (std::getline(in, line)) {
        out.emplace_back(line);
    }
    return out;
}

Hold::Hold(const fs::path& folder) {
    if (folder.empty()) {
        return;
    }
    std::error_code ec;
    folder_ = fs::weakly_canonical(fs::absolute(folder, ec), ec);
    if (ec || folder_.empty()) {
        folder_ = folder.lexically_normal();
    }
    Held& h = held();
    const std::lock_guard lock(h.mutex);
    if (++h.folders[folder_] == 1) {
        write(h);
    }
}

Hold& Hold::operator=(Hold&& o) noexcept {
    if (this != &o) {
        Hold old(std::move(*this)); // let go after the new one is in place: the same folder stays held throughout
        folder_ = std::exchange(o.folder_, {});
    }
    return *this;
}

void Hold::release() {
    if (folder_.empty()) {
        return;
    }
    Held& h = held();
    const std::lock_guard lock(h.mutex);
    if (const auto it = h.folders.find(folder_); it != h.folders.end() && --it->second == 0) {
        h.folders.erase(it);
        write(h);
    }
    folder_.clear();
}

} // namespace avgen::project_use
