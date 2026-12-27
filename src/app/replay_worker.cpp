#include "app/replay_worker.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cmath>

#ifdef __APPLE__
#include <pthread.h>
#include <sys/qos.h>
#endif

namespace avgen::app {

ReplayWorker::~ReplayWorker() {
    stop();
    if (running_.valid()) {
        running_.wait();
    }
}

bool ReplayWorker::working() const {
    return running_.valid() && running_.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
}

Result<bool> ReplayWorker::run(Engine& engine, Work work) {
    if (!running_.valid()) {
        engine.setOffMainThread(true);
        running_ = std::async(std::launch::async, [work = std::move(work), scope = scope_]() -> Result<void> {
#ifdef __APPLE__
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0); // one below the window's thread
#endif
            Result<void> out;
            const auto body = [&] { out = work(); };
            if (scope) {
                scope(body);
            } else {
                body();
            }
            return out;
        });
        return false;
    }
    if (working()) {
        return false;
    }
    Result<void> out = running_.get();
    engine.setOffMainThread(false);
    if (!out) {
        return std::unexpected(out.error());
    }
    return true;
}

std::string ReplayWorker::describe(double seconds) const {
    const auto whole = static_cast<long long>(std::max(seconds, 0.0));
    const std::string clock = whole >= 3600 ? fmt::format("{}:{:02}:{:02}", whole / 3600, whole / 60 % 60, whole % 60)
                                            : fmt::format("{}:{:02}", whole / 60, whole % 60);
    const std::uint64_t total = control_.total.load(std::memory_order_relaxed);
    const std::uint32_t pass = control_.pass.load(std::memory_order_relaxed);
    if (total == 0 || pass == 0) {
        return "replaying to " + clock;
    }
    const std::uint64_t done = std::min(control_.done.load(std::memory_order_relaxed), total);
    return fmt::format("replaying to {} (pass {}, {}%)", clock, pass, done * 100 / total);
}

} // namespace avgen::app
