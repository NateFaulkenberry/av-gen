#include "app/offline_worker.hpp"

#include "api/open_for_write.hpp"
#include "app/engine.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "graph/detail.hpp"

#include <algorithm>
#include <deque>
#include <span>
#include <thread>

#ifdef __APPLE__
#include <pthread.h>
#include <sys/qos.h>
#endif

namespace avgen::app {

namespace offline {

namespace {
std::atomic<std::int64_t> gTestDelayMs{0};
} // namespace

void setTestDelay(std::chrono::milliseconds delay) { gTestDelayMs.store(delay.count(), std::memory_order_relaxed); }

std::atomic<std::int64_t> gKeepForMs{10'000};

std::atomic<bool> gRunInline{false};

void setRunInline(bool on) { gRunInline.store(on, std::memory_order_relaxed); }

bool runInline() { return gRunInline.load(std::memory_order_relaxed); }

void setKeepFor(std::chrono::milliseconds keep) { gKeepForMs.store(keep.count(), std::memory_order_relaxed); }

std::chrono::milliseconds keepFor() { return std::chrono::milliseconds(gKeepForMs.load(std::memory_order_relaxed)); }

std::chrono::milliseconds testDelay() { return std::chrono::milliseconds(gTestDelayMs.load(std::memory_order_relaxed)); }

} // namespace offline

// ---- the kept engine ------------------------------------------------------------------------------------------------

struct OfflineViews::Entry {
    Hash128 digest;
    double seconds = 0.0;
    double fps = 0.0;
    double replayWindow = 0.0;
    std::uint32_t viewWidth = 0;
    std::uint32_t viewHeight = 0;
    FrameTime frame{};
    std::unique_ptr<Engine> engine;
};

OfflineViews::OfflineViews() = default;
OfflineViews::~OfflineViews() = default;

bool OfflineViews::holding() const { return entry_ != nullptr; }

void OfflineViews::clear() { entry_.reset(); }

Result<Engine*> OfflineViews::acquire(const OfflineSpec& spec, core::ReplayControl& control, bool* reused) {
    if (reused != nullptr) {
        *reused = false;
    }
    // A test of a slow project: the pause is part of the work, and a stop ends it.
    for (auto left = offline::testDelay(); left.count() > 0 && !control.stop.load(std::memory_order_relaxed);
         left -= std::chrono::milliseconds(10)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (control.stop.load(std::memory_order_relaxed)) {
        return fail("the look was stopped");
    }
    const Hash128 digest = fastHash128(
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(spec.text.data()), spec.text.size()));
    if (entry_ != nullptr && entry_->digest == digest && entry_->seconds == spec.seconds && entry_->fps == spec.fps &&
        entry_->replayWindow == spec.replayWindow && entry_->viewWidth == spec.viewWidth &&
        entry_->viewHeight == spec.viewHeight) {
        if (reused != nullptr) {
            *reused = true;
        }
        frame_ = entry_->frame;
        return entry_->engine.get();
    }
    entry_.reset(); // one engine alive at a time: the old one goes before the new one is built
    if (auto r = api::writeFileAtomic(spec.copy, spec.text); !r) {
        return fail("the project could not be copied to evaluate it: {}", r.error().message);
    }
    auto fresh = std::make_unique<Engine>(EngineMode::Offline);
    fresh->setLiveControl(false);
    fresh->setReplayControl(&control);
    auto loaded = fresh->loadProject(spec.copy);
    std::error_code ec;
    std::filesystem::remove(spec.copy, ec);
    if (!loaded) {
        return fail("the project could not be evaluated: {}", loaded.error().message);
    }
    FixedStepClock clock(std::max(spec.fps, 0.001));
    clock.restartAt(spec.seconds);
    fresh->setSeekFrameRate(spec.fps); // ADR-2239: the replay steps as the render at this rate does
    fresh->setReplayWindow(spec.replayWindow); // ADR-3352
    fresh->seekSeconds(spec.seconds);
    const FrameTime t = fresh->tick(clock);
    fresh->setViewport(spec.viewWidth > 0 ? spec.viewWidth : fresh->renderSettings().width,
                       spec.viewHeight > 0 ? spec.viewHeight : fresh->renderSettings().height);
    fresh->update(t);
    fresh->setReplayControl(nullptr);
    if (control.stop.load(std::memory_order_relaxed)) {
        return fail("the look was stopped");
    }
    auto entry = std::make_unique<Entry>();
    entry->digest = digest;
    entry->seconds = spec.seconds;
    entry->fps = spec.fps;
    entry->replayWindow = spec.replayWindow;
    entry->viewWidth = spec.viewWidth;
    entry->viewHeight = spec.viewHeight;
    entry->frame = t;
    frame_ = t;
    entry->engine = std::move(fresh);
    entry_ = std::move(entry);
    ++built_;
    return entry_->engine.get();
}

// ---- jobs -----------------------------------------------------------------------------------------------------------

void OfflineJob::cancel() {
    cancelled_.store(true, std::memory_order_relaxed);
    control_.stop.store(true, std::memory_order_relaxed);
}

bool OfflineJob::wait(std::chrono::milliseconds limit) {
    std::unique_lock lock(mutex_);
    return ended_.wait_for(lock, limit, [this] { return done_; });
}

// ---- the worker -----------------------------------------------------------------------------------------------------

struct OfflineWorker::State {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable idle;
    std::deque<std::shared_ptr<OfflineJob>> queue;
    std::shared_ptr<OfflineJob> running;
    bool started = false;
    bool stopping = false;
    bool finished = false; // the thread has left its loop
    bool dropViews = false; // retire(): free the kept engine before the next job
    std::atomic<bool> kept{false}; // an engine is held (written by the worker thread)
    OfflineViews views;     // the worker thread's alone; the reads in holding() and built() are for tests, at rest
    std::thread thread;
};

namespace {
} // namespace

OfflineWorker::OfflineWorker() : state_(std::make_shared<State>()) {}

OfflineWorker::~OfflineWorker() {
    std::thread thread;
    bool finished = true;
    {
        std::unique_lock lock(state_->mutex);
        state_->stopping = true;
        for (const auto& job : state_->queue) {
            job->cancel();
            finish(*job); // a caller waiting on a look that will never start is released now
        }
        state_->queue.clear();
        if (state_->running) {
            state_->running->cancel();
        }
        state_->wake.notify_all();
        if (state_->started) {
            finished = state_->idle.wait_for(lock, std::chrono::milliseconds(200), [&] { return state_->finished; });
            thread = std::move(state_->thread);
        }
    }
    if (thread.joinable()) {
        if (finished) {
            thread.join();
        } else {
            thread.detach(); // inside a build: it ends alone, holding its own state
        }
    }
}

void OfflineWorker::finish(OfflineJob& job) {
    {
        const std::lock_guard lock(job.mutex_);
        job.done_ = true;
    }
    job.ended_.notify_all();
}

std::shared_ptr<OfflineJob> OfflineWorker::submit(std::function<void(OfflineEnv&)> work, std::string supersedes,
                                                  bool person) {
    auto job = std::make_shared<OfflineJob>(std::move(work), std::move(supersedes), person);
    const std::lock_guard lock(state_->mutex);
    if (state_->stopping) {
        job->cancel();
        finish(*job);
        return job;
    }
    if (!job->key_.empty()) {
        for (const auto& queued : state_->queue) {
            if (queued->key_ == job->key_) {
                queued->cancel();
            }
        }
        if (state_->running && state_->running->key_ == job->key_) {
            state_->running->cancel();
        }
    }
    // The person's looks go before an agent's, each kind in the order it was asked.
    auto at = state_->queue.end();
    if (person) {
        at = std::find_if(state_->queue.begin(), state_->queue.end(), [](const auto& j) { return !j->person_; });
    }
    state_->queue.insert(at, job);
    if (!state_->started) {
        state_->started = true;
        state_->thread = std::thread([state = state_] { run(state); });
    }
    state_->wake.notify_all();
    return job;
}

bool OfflineWorker::kept() const { return state_->kept.load(std::memory_order_relaxed); }

void OfflineWorker::release() {
    if (!kept()) {
        return;
    }
    const std::lock_guard lock(state_->mutex);
    state_->dropViews = true;
    state_->wake.notify_all();
}

void OfflineWorker::retire() {
    const std::lock_guard lock(state_->mutex);
    for (const auto& job : state_->queue) {
        job->cancel();
    }
    if (state_->running) {
        state_->running->cancel();
    }
    state_->dropViews = true;
    state_->wake.notify_all();
}

std::size_t OfflineWorker::pending() const {
    const std::lock_guard lock(state_->mutex);
    return state_->queue.size() + (state_->running ? 1 : 0);
}

bool OfflineWorker::holding() const {
    const std::lock_guard lock(state_->mutex);
    return !state_->running && state_->kept.load(std::memory_order_relaxed);
}

std::uint64_t OfflineWorker::built() const {
    return state_->views.built();
}

void OfflineWorker::run(std::shared_ptr<State> st) {
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0); // one below the window's thread
#endif
    // The engine built here loads scenes from a private copy: where it looks for graph files is this thread's own and
    // never the open project's (ADR-3356).
    graph::detail::PrivateSourceDirectory ownGraphFolder;
    // The kept engine is freed here, outside the lock: it is a large allocation and releasing it must not hold up a
    // caller that is only asking whether the worker is busy.
    const auto drop = [&] {
        st->views.clear();
        st->kept.store(false, std::memory_order_relaxed);
    };
    while (true) {
        std::shared_ptr<OfflineJob> job;
        bool dropNow = false;
        {
            std::unique_lock lock(st->mutex);
            const bool woke = st->wake.wait_for(lock, offline::keepFor(),
                                                [&] { return st->stopping || st->dropViews || !st->queue.empty(); });
            if (!woke) {
                dropNow = true; // idle for a while: the engine's memory goes back
            } else {
                dropNow = std::exchange(st->dropViews, false);
            }
            if (!dropNow && woke && !st->stopping && !st->queue.empty()) {
                job = std::move(st->queue.front());
                st->queue.pop_front();
                st->running = job;
            }
        }
        if (dropNow) {
            drop();
        }
        {
            const std::lock_guard lock(st->mutex);
            if (st->stopping) {
                st->finished = true;
                st->idle.notify_all();
                return;
            }
        }
        if (!job) {
            continue;
        }
        if (!job->cancelled()) {
            OfflineEnv env{job->control_, st->views};
            try {
                job->work_(env);
                job->ran_.store(true, std::memory_order_relaxed);
            } catch (const std::exception& e) {
                log::warn("offline look: {}", e.what());
            }
        }
        job->work_ = nullptr; // what it captured (a copy of the project) is freed here, not by the caller
        bool dropAfter = false;
        {
            const std::lock_guard lock(st->mutex);
            st->running = nullptr;
            dropAfter = std::exchange(st->dropViews, false);
        }
        if (dropAfter) {
            drop();
        }
        st->kept.store(st->views.holding(), std::memory_order_relaxed);
        finish(*job);
    }
}

} // namespace avgen::app
