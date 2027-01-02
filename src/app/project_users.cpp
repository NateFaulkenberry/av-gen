#include "app/project_users.hpp"

#include "api/project_places.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string_view>
#include <thread>

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc_info.h>
#include <sys/sysctl.h>
#endif
#include <unistd.h>

namespace avgen::app::cleanup {

namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t kScanEvery = 250'000;  // microseconds
constexpr std::uint64_t kNewborn = 2'000'000;  // a copy this young may not have said anything yet
constexpr std::size_t kMostEntries = 200'000;  // a folder larger than this is not read through: it counts as leading in

std::uint64_t nowMicros() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

bool within(const fs::path& path, const fs::path& folder) {
    const auto [end, at] = std::mismatch(folder.begin(), folder.end(), path.begin(), path.end());
    return end == folder.end();
}
bool touches(const fs::path& a, const fs::path& project) { return within(a, project) || within(project, a); }

fs::path real(const fs::path& path) {
    std::error_code ec;
    fs::path r = fs::weakly_canonical(path, ec);
    return ec ? path.lexically_normal() : r;
}

// Kinds of run that open no project.
bool opensNothing(const std::vector<std::string>& args) {
    static constexpr std::array kFirst{"--version", "--describe", "--describe-ui", "--check-install", "--help", "-h",
                                       "--e2e-list", "--e2e-count", "--e2e-merge", "agent-read-guard"};
    if (std::ranges::find(args, "--attach") != args.end()) {
        return true; // a relay: it hands messages to a running Studio
    }
    return !args.empty() && std::ranges::any_of(kFirst, [&](const char* f) { return args.front() == f; });
}

// A run without a window that can only open what its command line names.
bool closedRun(const std::vector<std::string>& args) {
    const auto has = [&](std::string_view a) { return std::ranges::find(args, a) != args.end(); };
    const bool headless = has("--headless") || has("--render") || has("--pathtrace") || has("--hybrid");
    const bool report = has("--audit-routes") || has("--propose-reactivity") || has("--sonic-trace") || has("--trace-jumps") ||
                        has("--validate-space");
    return (headless || report) && !has("--ai-script") && !has("--ai-prompt") && !has("--queue");
}

#if defined(__APPLE__)
std::optional<std::vector<std::string>> argumentsOf(int pid) {
    std::array<int, 3> name{CTL_KERN, KERN_PROCARGS2, pid};
    std::size_t size = 0;
    if (::sysctl(name.data(), 3, nullptr, &size, nullptr, 0) != 0) {
        return std::nullopt;
    }
    std::string bytes(size, '\0');
    if (::sysctl(name.data(), 3, bytes.data(), &size, nullptr, 0) != 0 || size < sizeof(int)) {
        return std::nullopt;
    }
    bytes.resize(size);
    int count = 0;
    std::memcpy(&count, bytes.data(), sizeof(count));
    // The program's path, zeros, then the arguments, each ended by a zero.
    std::size_t at = bytes.find('\0', sizeof(count));
    at = at == std::string::npos ? at : bytes.find_first_not_of('\0', at);
    std::vector<std::string> out;
    for (int i = 0; i < count && at < bytes.size(); ++i) {
        const std::size_t end = std::min(bytes.find('\0', at), bytes.size());
        if (i > 0) {
            out.push_back(bytes.substr(at, end - at));
        }
        at = end + 1;
    }
    return out;
}

bool isCopy(int pid) {
    std::array<char, PROC_PIDPATHINFO_MAXSIZE> buffer{};
    if (pid == ::getpid() || pid <= 0 || ::proc_pidpath(pid, buffer.data(), buffer.size()) <= 0) {
        return false; // ended since, or not a program
    }
    const std::string_view path(buffer.data());
    return path.substr(path.rfind('/') + 1) == "avgen";
}
#endif

} // namespace

bool leadsInto(const fs::path& folder, const fs::path& project) {
    if (within(folder, project)) {
        return true;
    }
    if (api::sharedPlace(folder)) {
        return true; // ADR-3457: a loose project's folder is not searched, so whether it leads there is not known
    }
    std::error_code ec;
    // Documents beside the project file. A copy for recovery only says where it came from.
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        std::error_code e;
        if (!name.ends_with(".json") || name.ends_with(".recovery.json") || !it->is_regular_file(e)) {
            continue;
        }
        std::ifstream in(it->path(), std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in), {}};
        // Every text that is a full path, or leaves the folder.
        std::string before;
        for (std::size_t at = text.find('"'); at != std::string::npos;) {
            const std::size_t close = text.find('"', at + 1);
            if (close == std::string::npos) {
                break;
            }
            const std::string word = text.substr(at + 1, std::min<std::size_t>(close - at - 1, 4096));
            if ((word.starts_with('/') || word.find("../") != std::string::npos) && word != before) {
                if (within(real(folder / word), project)) {
                    return true;
                }
                before = word;
            }
            at = close; // the closing quote may open the next text: a text between two is looked at too, and names nothing
        }
    }
    std::size_t entries = 0;
    fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec);
    for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
        if (++entries > kMostEntries) {
            return true;
        }
        std::error_code e;
        if (it->is_symlink(e) && touches(real(it->path()), project)) {
            return true;
        }
        if (it->path() == project) {
            it.disable_recursion_pending(); // a project kept inside a folder of others
        }
    }
    return false;
}

Uses usesProject(const CopyFacts& copy, const fs::path& project) {
    if (opensNothing(copy.arguments)) {
        return Uses::No;
    }
    // What the command line names counts for every copy: a model, a song, a folder.
    std::vector<fs::path> named;
    for (const std::string& a : copy.arguments) {
        if (a.empty() || (a.front() == '-' && a.find('/') == std::string::npos)) {
            continue;
        }
        const fs::path p = real(fs::path(a).is_absolute() ? fs::path(a) : copy.folder / a);
        if (within(p, project)) {
            return Uses::Yes;
        }
        if (p.extension() == ".json") {
            named.push_back(p.parent_path());
        }
    }
    if (copy.open) {
        return std::ranges::any_of(*copy.open, [&](const fs::path& f) { return leadsInto(f, project); }) ? Uses::Yes : Uses::No;
    }
    if (!closedRun(copy.arguments)) {
        return Uses::Unknown;
    }
    std::ranges::sort(named);
    named.erase(std::unique(named.begin(), named.end()), named.end());
    return std::ranges::any_of(named, [&](const fs::path& f) { return leadsInto(f, project); }) ? Uses::Yes : Uses::No;
}

ProjectUsers::ProjectUsers(const fs::path& project, bool countUnknown, fs::path records, std::function<std::vector<int>()> copies)
    : project_(real(project)), records_(std::move(records)), countUnknown_(countUnknown), copies_(std::move(copies)) {}

#if defined(__APPLE__)

std::vector<int> runningCopies() {
    std::vector<int> pids(static_cast<std::size_t>(std::max(0, ::proc_listpids(PROC_UID_ONLY, ::getuid(), nullptr, 0))) / sizeof(int) + 64);
    const int got = ::proc_listpids(PROC_UID_ONLY, ::getuid(), pids.data(), static_cast<int>(pids.size() * sizeof(int)));
    pids.resize(static_cast<std::size_t>(std::max(0, got)) / sizeof(int));
    std::erase_if(pids, [](int pid) { return !isCopy(pid); });
    return pids;
}

bool ProjectUsers::judge(int pid) {
    const std::uint64_t started = project_use::processStart(pid);
    if (started == 0) {
        known_.erase(pid);
        return false; // ended
    }
    auto open = project_use::recordOf(pid, records_);
    const auto k = known_.find(pid);
    if (k == known_.end() || k->second.started != started || k->second.open != open) {
        CopyFacts facts;
        const auto arguments = argumentsOf(pid);
        facts.arguments = arguments.value_or(std::vector<std::string>{});
        proc_vnodepathinfo where{};
        if (::proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &where, sizeof(where)) == static_cast<int>(sizeof(where))) {
            facts.folder = where.pvi_cdir.vip_path;
        }
        // One that has just started says what it opens in a moment.
        while (!open && !opensNothing(facts.arguments) && nowMicros() < started + kNewborn && project_use::processStart(pid) == started) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            open = project_use::recordOf(pid, records_);
        }
        facts.open = open;
        known_[pid] = {started, open, arguments || open ? usesProject(facts, project_) : Uses::Unknown};
    }
    const Uses uses = known_.at(pid).uses;
    return uses == Uses::Yes || (uses == Uses::Unknown && countUnknown_);
}

bool ProjectUsers::any() {
    // A copy writes its record before it reads a project, and that moves the folder's date: a new user is seen before the
    // next file goes, for the price of one look at the folder.
    std::error_code ec;
    const auto written = fs::last_write_time(records_, ec);
    const std::uint64_t now = nowMicros();
    if (lookedAt_ != 0 && written == written_ && now - lookedAt_ < kScanEvery) {
        return false;
    }
    std::vector<int> pids = copies_();
    for (fs::directory_iterator it(records_, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        const int pid = name.find_first_not_of("0123456789") == std::string::npos ? std::atoi(name.c_str()) : 0;
        if (pid > 0 && pid != ::getpid() && project_use::recordOf(pid, records_)) {
            pids.push_back(pid);
        }
    }
    std::erase_if(known_, [&](const auto& k) { return std::ranges::find(pids, k.first) == pids.end(); });
    const bool used = std::ranges::any_of(pids, [&](int pid) { return judge(pid); });
    written_ = written;
    lookedAt_ = used ? 0 : now;
    return used;
}

#else

std::vector<int> runningCopies() { return {}; }
bool ProjectUsers::judge(int) { return true; }
bool ProjectUsers::any() { return true; }

#endif

} // namespace avgen::app::cleanup
