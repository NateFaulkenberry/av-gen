#include "app/project_export_cli.hpp"

#include "app/project_package.hpp"
#include "core/log.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

#include <sys/resource.h>
#include <unistd.h>

namespace avgen::app {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

std::atomic<bool> gStop{false};
static_assert(std::atomic<bool>::is_always_lock_free); // set in a signal handler

void stopOnSignals() {
    for (const int signal : {SIGINT, SIGTERM, SIGHUP}) {
        std::signal(signal, [](int) { gStop = true; });
    }
    std::signal(SIGPIPE, SIG_IGN);
}

} // namespace

int runExportProjectCommand(const fs::path& project, const fs::path& target, const exporting::Boxes& boxes) {
    if (project.empty()) {
        log::error("--export-project needs a project: pass --project <project>");
        return 2;
    }
    const auto file = package::projectFileOf(project);
    if (!file) {
        log::error("--export-project: {}", file.error().message);
        return 2;
    }
    std::error_code ec;
    exporting::Order order;
    order.project = fs::absolute(*file, ec).lexically_normal();
    order.snapshot = order.project;
    order.target = fs::absolute(target, ec).lexically_normal();
    order.boxes = boxes;
    if (!order.target.has_filename()) {
        order.target = order.target.parent_path(); // `Name.avgen/`
    }
    if (const std::string problem = exporting::placeProblem(order.target, order.project); !problem.empty()) {
        log::error("--export-project: {}", problem);
        return 2;
    }
    if (fs::symlink_status(order.target, ec).type() != fs::file_type::not_found) {
        log::error("--export-project: '{}' is there already; '{}' is free", order.target.string(),
                   exporting::freePlace(order.target).string());
        return 2;
    }
    stopOnSignals();
    exporting::Hooks hooks;
    hooks.stop = &gStop;
    const auto made = exporting::run(order, hooks);
    if (!made) {
        log::error("--export-project: {}", made.error().message);
        return gStop ? 4 : 3;
    }
    std::printf("exported %s (%zu files, %llu bytes)\n", made->item.string().c_str(), made->files,
                static_cast<unsigned long long>(made->bytes));
    for (const std::string& name : made->withoutSource) {
        std::printf("  no source file found for %s\n", name.c_str());
    }
    return 0;
}

int runExportOrderCommand(const fs::path& orderFile) {
    stopOnSignals();
    ::setpriority(PRIO_PROCESS, 0, 10);
#ifdef __APPLE__
    ::setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_UTILITY);
#endif
    // The answers have stdout to themselves; what the program logs there goes to stderr.
    std::fflush(stdout);
    const int answers = ::dup(STDOUT_FILENO);
    ::dup2(STDERR_FILENO, STDOUT_FILENO);
    const auto say = [&](const json& line) {
        const std::string text = line.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
        for (std::size_t at = 0; at < text.size();) {
            const ssize_t n = ::write(answers, text.data() + at, text.size() - at);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                gStop = true; // nobody listens any more
                return;
            }
            at += static_cast<std::size_t>(n);
        }
    };
    std::thread([] {
        char buffer[64];
        for (;;) {
            const ssize_t n = ::read(STDIN_FILENO, buffer, sizeof buffer);
            if (n == 0 || (n < 0 && errno != EINTR)) {
                gStop = true;
                return;
            }
        }
    }).detach();

    std::ifstream in(orderFile, std::ios::binary);
    const auto order = exporting::Order::fromJson(json::parse(in, nullptr, false));
    if (!order) {
        say({{"error", order.error().message}});
        return 2;
    }
    exporting::Hooks hooks;
    hooks.stop = &gStop;
    hooks.progress = [&](double at, const std::string& what) { say({{"progress", at}, {"phase", what}}); };
    const auto made = exporting::run(*order, hooks);
    if (!made) {
        say({{"error", made.error().message}});
        return gStop ? 4 : 3;
    }
    say({{"report", made->toJson()}});
    return 0;
}

} // namespace avgen::app
