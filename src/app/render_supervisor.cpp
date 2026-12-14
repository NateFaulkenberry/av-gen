#include "app/render_supervisor.hpp"

#include "app/render_settings.hpp"
#include "core/log.hpp"

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace avgen::app {

namespace {

constexpr int kGpuFailure = 5; // the render's exit code for "the GPU did not run the frame's commands"

std::uint64_t filesIn(const std::filesystem::path& dir) {
    std::error_code ec;
    std::uint64_t n = 0;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        ++n;
    }
    return n;
}

} // namespace

std::optional<int> superviseSequenceRender(const SupervisedRun& options, int argc, char** argv) {
    const bool render = options.render.has_value() && !options.queue;
    const bool hybrid = options.hybrid.has_value();
    if ((!render && !hybrid) || options.noSupervise || std::getenv("AVGEN_SUPERVISED") != nullptr) {
        return std::nullopt;
    }
    const std::filesystem::path target = hybrid ? *options.hybrid : *options.render;
    const RenderOutput output = options.output ? *options.output : RenderSettings::outputForPath(target);
    if (output == RenderOutput::Video) {
        return std::nullopt; // a video cannot be appended to: nothing to resume into
    }
    std::filesystem::path dir = target;
    if (dir.is_relative() && options.project) {
        dir = std::filesystem::absolute(*options.project).parent_path() / dir;
    }
    const char* maxEnv = std::getenv("AVGEN_MAX_GPU_RESTARTS");
    const int maxRestarts = maxEnv != nullptr ? std::atoi(maxEnv) : 30;
    const char* pauseEnv = std::getenv("AVGEN_GPU_RESTART_PAUSE");
    const int pauseSeconds = pauseEnv != nullptr ? std::atoi(pauseEnv) : 15; // the GPU finishes its own restart first

    setenv("AVGEN_SUPERVISED", "1", 1);
    const bool alreadyResuming = options.resume;
    int restarts = 0;
    int idle = 0;
    constexpr int kMaxIdle = 8;
    for (int attempt = 0;; ++attempt) {
        std::vector<std::string> args(argv, argv + argc);
        if (attempt > 0 && !alreadyResuming) {
            args.emplace_back("--resume");
        }
        std::vector<char*> cargs;
        for (auto& a : args) {
            cargs.push_back(a.data());
        }
        cargs.push_back(nullptr);
        const std::uint64_t before = filesIn(dir);
        // The binary that is running, not argv[0]: started through PATH, argv[0] is a bare name.
        pid_t pid = 0;
        const int spawned = posix_spawnp(&pid, cargs[0], nullptr, nullptr, cargs.data(), environ);
        if (spawned != 0) {
            log::error("supervisor: cannot start {}: error {}", args[0], spawned);
            return 7;
        }
        int status = 0;
        while (waitpid(pid, &status, 0) < 0) {
        }
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        if (code != kGpuFailure) {
            if (restarts > 0) {
                log::info("supervisor: finished with exit code {} after {} GPU restart(s)", code, restarts);
            }
            return code;
        }
        ++restarts;
        const std::uint64_t after = filesIn(dir);
        idle = after > before ? 0 : idle + 1;
        log::warn("supervisor: the GPU failed during the render (exit {}); {} file(s) in {} (+{}); restart {} of {}", code,
                  after, dir.string(), after > before ? after - before : 0, restarts, maxRestarts);
        if (restarts > maxRestarts || idle >= kMaxIdle) {
            log::error("supervisor: giving up ({})", idle >= kMaxIdle ? "eight restarts in a row wrote no new frame" : "restart limit");
            return code;
        }
        // A restart that wrote nothing failed in the history replay; the longer the run of them, the longer the GPU rests.
        std::this_thread::sleep_for(std::chrono::seconds(pauseSeconds * (1 + idle)));
    }
}

} // namespace avgen::app
