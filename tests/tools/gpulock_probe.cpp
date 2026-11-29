// avgen_gpulock_probe: one api::GpuLock waiter, for tests/tools/test_gpu_lock_queue.sh (ADR-2300). Test-only: built
// with the tests, never installed.
//
//   avgen_gpulock_probe <normal|interactive> <holder> <poll-ms> <command> [args...]
//
// Polls `tryAcquire()` every <poll-ms> on the lock at `${TMPDIR:-/tmp}/avgen-gpu.lock` (its queue beside it), runs
// <command> while it holds the lock, releases, and exits with the command's status. TERM or INT while waiting: the
// ticket is dropped and it exits 143. The priority is an argument here because this is a test tool; the engine's
// own callers choose it in code (only the show hold is interactive).

#include "api/gpu_lock.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace {

volatile std::sig_atomic_t g_stop = 0;
void onSignal(int) { g_stop = 1; }

} // namespace

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: %s <normal|interactive> <holder> <poll-ms> <command> [args...]\n", argv[0]);
        return 2;
    }
    const std::string lane = argv[1];
    if (lane != "normal" && lane != "interactive") {
        std::fprintf(stderr, "avgen_gpulock_probe: priority must be normal or interactive, not '%s'\n", argv[1]);
        return 2;
    }
    const auto priority =
        lane == "interactive" ? avgen::api::GpuLock::Priority::Interactive : avgen::api::GpuLock::Priority::Normal;
    const int pollMs = std::max(1, std::atoi(argv[3]));
    std::signal(SIGTERM, onSignal);
    std::signal(SIGINT, onSignal);

    avgen::api::GpuLock lock({}, argv[2], priority);
    while (lock.tryAcquire() == avgen::api::GpuLockAttempt::Busy) {
        if (g_stop != 0) {
            lock.cancel();
            return 143;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(pollMs));
    }

    const pid_t child = ::fork();
    if (child == 0) {
        ::execvp(argv[4], argv + 4);
        ::_exit(127);
    }
    int status = 0;
    while (child > 0 && ::waitpid(child, &status, 0) < 0) {
    }
    lock.release();
    if (child < 0) {
        return 126;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
