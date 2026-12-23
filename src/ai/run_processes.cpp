#include "ai/run_processes.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <random>
#include <string_view>
#include <system_error>
#include <thread>

#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/sysctl.h>

// In libSystem since 10.5 and used by every browser's sandbox, but in no public header (as `sandbox-exec` is deprecated
// but works: ai/art_sandbox). Whether `pid`'s sandbox denies `operation`: 0 allowed (or no sandbox), 1 denied, -1 no such
// process.
extern "C" {
int sandbox_check(pid_t pid, const char* operation, int type, ...);
extern const int SANDBOX_CHECK_NO_REPORT;
}
#endif

namespace avgen::ai {
namespace fs = std::filesystem;

namespace {

#if defined(__APPLE__)

constexpr int kFilterGlobalName = 2; // SANDBOX_FILTER_GLOBAL_NAME

bool denies(pid_t pid, const std::string& service) {
    return ::sandbox_check(pid, "mach-lookup", kFilterGlobalName | SANDBOX_CHECK_NO_REPORT, service.c_str()) == 1;
}

// In the sandbox whose profile holds runMarkRule(mark). An application with a sandbox of its own (the App Store's) denies
// every service it is not given, so the mark alone is not enough: the run's profile denies this name and no other like it.
bool inMarkedSandbox(pid_t pid, const std::string& mark) {
    return ::sandbox_check(pid, nullptr, 0) == 1 && denies(pid, mark) && !denies(pid, mark + ".no");
}

bool hasVariable(pid_t pid, const std::string& entry) {
    int mib[3] = {CTL_KERN, KERN_PROCARGS2, pid};
    std::size_t size = 0;
    if (::sysctl(mib, 3, nullptr, &size, nullptr, 0) != 0 || size == 0) {
        return false;
    }
    std::string block(size, '\0'); // the program's path, its arguments, then its environment, each ended by a zero
    if (::sysctl(mib, 3, block.data(), &size, nullptr, 0) != 0) {
        return false; // another user's, or gone
    }
    block.resize(size);
    const std::string whole = std::string(1, '\0') + entry + std::string(1, '\0');
    return block.find(whole) != std::string::npos;
}

bool programIn(pid_t pid, const fs::path& folder) {
    char path[PROC_PIDPATHINFO_MAXSIZE];
    const int n = ::proc_pidpath(pid, path, sizeof path);
    if (n <= 0) {
        return false;
    }
    const std::string prefix = folder.string() + "/";
    return std::string_view(path, static_cast<std::size_t>(n)).starts_with(prefix);
}

// Ended, its exit status not read yet: nothing to stop.
bool ended(pid_t pid) {
    proc_bsdshortinfo info{};
    return ::proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info) ||
           info.pbsi_status == SZOMB;
}

template <class F>
void eachProcess(const RunProcesses& run, F&& f) {
    std::vector<pid_t> pids(4096);
    for (;;) {
        const int bytes = ::proc_listpids(PROC_ALL_PIDS, 0, pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
        if (bytes <= 0) {
            return;
        }
        const std::size_t n = static_cast<std::size_t>(bytes) / sizeof(pid_t);
        if (n < pids.size()) {
            pids.resize(n);
            break;
        }
        pids.resize(pids.size() * 2); // full: there may be more
    }
    std::error_code ec;
    fs::path within = run.within.empty() ? fs::path{} : fs::weakly_canonical(run.within, ec);
    if (ec) {
        within = run.within;
    }
    const std::string entry = std::string(kRunMarkVariable) + "=" + run.mark;
    const pid_t self = ::getpid();
    for (const pid_t pid : pids) {
        if (pid <= 1 || pid == self || pid == run.except) {
            continue;
        }
        if (!within.empty() && !programIn(pid, within)) {
            continue;
        }
        if ((run.byEnvironment ? hasVariable(pid, entry) : inMarkedSandbox(pid, run.mark)) && !ended(pid)) {
            f(pid);
        }
    }
}

#endif

} // namespace

std::string newRunMark() {
    static std::atomic<unsigned> counter{0};
    std::random_device random;
    const auto word = [&] { return static_cast<unsigned long long>(random()); };
    return fmt::format("avgen.run.{}.{}.{:08x}{:08x}", ::getpid(), counter.fetch_add(1), word(), word());
}

std::string runMarkRule(const std::string& mark) {
    return mark.empty() ? std::string{} : fmt::format("(deny mach-lookup (global-name \"{}\"))\n", mark);
}

std::vector<pid_t> findRunProcesses(const RunProcesses& run) {
    std::vector<pid_t> out;
#if defined(__APPLE__)
    if (!run.mark.empty()) {
        eachProcess(run, [&](pid_t pid) { out.push_back(pid); });
    }
#else
    (void)run;
#endif
    return out;
}

bool stopRunProcesses(const RunProcesses& run, std::chrono::milliseconds limit) {
#if defined(__APPLE__)
    if (run.mark.empty()) {
        return true;
    }
    const auto until = std::chrono::steady_clock::now() + limit;
    // One clean look can miss a process born after the list was read, from a parent gone before its turn came.
    constexpr int kCleanLooks = 3;
    for (int clean = 0; clean < kCleanLooks;) {
        bool found = false;
        eachProcess(run, [&](pid_t pid) { // killed as it is found, not after the whole list
            found = true;
            (void)::kill(pid, SIGKILL);
        });
        clean = found ? 0 : clean + 1;
        if (clean < kCleanLooks && std::chrono::steady_clock::now() > until) {
            return !found;
        }
        if (found) {
            std::this_thread::sleep_for(std::chrono::microseconds{200});
        }
    }
    return true;
#else
    (void)run;
    (void)limit;
    return true;
#endif
}

} // namespace avgen::ai
