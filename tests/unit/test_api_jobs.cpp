// ADR-2159 (Engine API stage S6): the job table's state machine, the EngineHost's job queue driven through a fake
// GPU backend, and the machine GPU lock's protocol -- including interop with tools/gpu-lock.sh itself.
//
// Everything here runs in a temporary lock directory, never against the real ${TMPDIR}/avgen-gpu.lock: the CPU suite
// sets TMPDIR per process (support/per_process_tmpdir.cpp) and every lock below names its own folder besides.

#include "ai/profile_answer.hpp"
#include "ai/transaction.hpp"
#include "api/engine_host.hpp"
#include "api/gpu_lock.hpp"
#include "api/jobs.hpp"
#include "api/mcp_shaper.hpp"
#include "api/renderers.hpp"
#include "api/session.hpp"
#include "api/trace_coverage.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "app/project_export.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "scene/camera_move.hpp"
#include "pathtrace/denoise.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>
#include <vector>

#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path d = testsupport::processTempDir() / ("api_jobs_" + name);
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d);
    return fs::weakly_canonical(d);
}

// A child that lives until killed: a lock holder that is not us and not our ancestor.
struct Child {
    pid_t pid = 0;
    Child() {
        pid = ::fork();
        if (pid == 0) {
            ::execl("/bin/sleep", "sleep", "60", static_cast<char*>(nullptr));
            ::_exit(127);
        }
        // Wait for the exec, as NamedChild does: until then the command line read is the forked copy of ours, which a
        // ticket's liveness check does not take for a lock holder (under load the check ran first).
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < until) {
            const auto cmd = api::processCommand(pid);
            if (cmd && cmd->rfind("sleep", 0) == 0) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    void kill() {
        if (pid > 0) {
            ::kill(pid, SIGKILL);
            int status = 0;
            ::waitpid(pid, &status, 0);
            pid = 0;
        }
    }
    ~Child() { kill(); }
};

// A child under a name of our choosing (argv[0]), which is what a ticket's liveness reads: "avgen-..." passes for an
// engine ticket, "gpu-lock-..." for a script's. Constructed only once the exec has happened, so the command line read
// is the child's own, never the forked copy of ours (which says avgen_tests).
struct NamedChild {
    pid_t pid = 0;
    explicit NamedChild(const std::string& name) {
        pid = ::fork();
        if (pid == 0) {
            ::execl("/bin/sleep", name.c_str(), "60", static_cast<char*>(nullptr));
            ::_exit(127);
        }
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < until) {
            const auto cmd = api::processCommand(pid);
            if (cmd && cmd->rfind(name, 0) == 0) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    void kill() {
        if (pid > 0) {
            ::kill(pid, SIGKILL);
            int status = 0;
            ::waitpid(pid, &status, 0);
            pid = 0;
        }
    }
    ~NamedChild() { kill(); }
};

// A ticket made the way gpu-lock.sh (plain name) or another engine (.e/.i) makes it.
fs::path queueTicket(const fs::path& queue, const std::string& name, long pid, const std::string& holder) {
    fs::create_directories(queue / name);
    if (pid > 0) {
        std::ofstream(queue / name / "pid") << pid << "\n";
    }
    std::ofstream(queue / name / "holder") << holder << "\n";
    return queue / name;
}

std::vector<std::string> queueNames(const fs::path& queue) {
    std::vector<std::string> out;
    std::error_code ec;
    for (fs::directory_iterator it(queue, ec), end; !ec && it != end; it.increment(ec)) {
        out.push_back(it->path().filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// A lock directory made the way gpu-lock.sh makes it.
void scriptStyleLock(const fs::path& dir, long pid, const std::string& holder) {
    fs::create_directory(dir);
    std::ofstream(dir / "pid") << pid << "\n";
    std::ofstream(dir / "holder") << holder << "\n";
}

// ---- a fake GPU half ------------------------------------------------------------------------------

struct FakeStats {
    api::RenderRequest last; // ADR-2206: the request the backend was handed
    std::atomic<int> created{0};
    std::atomic<int> devices{0};
    std::atomic<int> started{0};
    int frameSleepMs = 0;
    // The capture-freeze fix: where the snapshot loads (`create`), how long it takes, and a warning it logs.
    std::thread::id hostThread;
    std::atomic<int> createdOnHost{0};
    std::atomic<int> createdElsewhere{0};
    std::atomic<int> createSleepMs{0};
    std::string createSays; // what create says it is doing, before it sleeps
    std::string createWarning;
    // ADR-2341: a renderer "hybrid" frame traces (progress().tracing) until the test clears this.
    std::atomic<bool> traceHold{false};
    // ADR-3274: the job answers with this refusal, from its start or once its frames are over.
    std::optional<api::GpuJobRefusal> refuseAtStart;
    std::optional<api::GpuJobRefusal> refuseAtEnd;
    float supersample = 0.0f; // what outcome() reports; 0: nothing
    std::vector<std::string> drawnPlain; // ADR-3345: what a hybrid outcome() names
    std::vector<double> brightness; // ADR-3206: what outcome() reports, cut to the frames rendered
    std::vector<float> oneFrame;    // ADR-3209: the same
    api::LightGrid grid;            // the brightness of each block of each frame, as outcome() hands it on
    json rehearsal = nullptr;       // ADR-3360: what a rehearsal job answers with
    std::vector<std::string> missing; // ADR-3448: what the scene lacks when the frames before were not played
};

class FakeJob final : public api::GpuRenderJob {
public:
    FakeJob(FakeStats& stats, api::RenderRequest q, std::string params)
        : stats_(stats), q_(std::move(q)), params_(std::move(params)) {
        total_ = static_cast<std::uint64_t>(std::max(1.0, std::ceil((q_.endSeconds - q_.startSeconds) * q_.fps - 1e-9)));
    }
    Result<void> start(const api::CompileWaitFn& onWait) override {
        ++stats_.started;
        if (onWait) {
            onWait(api::CompileProgress{2, 1, "fake-pipeline"});
            onWait(api::CompileProgress{2, 2, {}});
        }
        if (stats_.refuseAtStart) {
            return fail("{}", stats_.refuseAtStart->message);
        }
        std::error_code ec;
        fs::create_directories(q_.outputDir, ec);
        return {};
    }
    std::optional<api::GpuJobRefusal> refusal() const override {
        return stats_.refuseAtStart ? stats_.refuseAtStart : stats_.refuseAtEnd;
    }
    bool step(double /*budget*/) override {
        if (cancelled_ || done_ >= total_) {
            return true;
        }
        // ADR-2341: as HybridFrameTracer behind RenderJob's frame hook -- the first step of a frame starts its trace
        // and returns; the frame is encoded by the first step after the trace has ended.
        if (q_.renderer == api::Renderer::Hybrid) {
            if (!tracing_ && !traced_) {
                tracing_ = true;
                return false;
            }
            if (tracing_) {
                if (stats_.traceHold) {
                    return false;
                }
                tracing_ = false;
                traced_ = true;
                ++framesTraced_;
            }
        }
        traced_ = false;
        if (stats_.frameSleepMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(stats_.frameSleepMs));
        }
        // The frame is a pure function of the snapshot's parameters and its time: what the real one promises.
        const std::uint64_t index = done_;
        const double t = q_.startSeconds + static_cast<double>(index) / q_.fps;
        const std::string pixels = params_ + "@" + std::to_string(t);
        hashes_.push_back(fnv1a64(pixels));
        if (q_.format == api::RenderFormat::Video) {
            std::ofstream(q_.file, std::ios::app) << pixels;
        } else {
            std::ofstream(q_.outputDir / fmt::format("frame_{:06d}.png", index)) << pixels;
        }
        ++done_;
        return cancelled_ || done_ >= total_;
    }
    void cancel() override {
        cancelled_ = true;
        tracing_ = false;
    }
    void interrupt() override {
        if (tracing_) { // the trace stops and its work is dropped: the next step traces the frame again
            tracing_ = false;
            ++interruptions_;
        }
    }
    api::GpuJobProgress progress() const override {
        api::GpuJobProgress g;
        g.framesDone = done_;
        g.framesTotal = total_;
        g.framesWritten = done_;
        if (q_.renderer == api::Renderer::Hybrid) {
            g.tracing = tracing_ && stats_.traceHold;
            g.traceStage = g.tracing ? "rendering" : "";
            g.samplesDone = 3;
            g.samplesTotal = q_.trace.samples;
            g.framesTraced = framesTraced_;
        }
        return g;
    }
    api::GpuJobOutcome outcome() const override {
        api::GpuJobOutcome o;
        o.rehearsal = stats_.rehearsal;
        if (!q_.preRoll && q_.history == api::RenderHistory::Seek && q_.startSeconds > 0.0) {
            o.preRollSkipped = true;
            o.missing = stats_.missing;
        }
        o.cancelled = cancelled_;
        o.frameHashes = hashes_;
        std::uint64_t seq = 14695981039346656037ull;
        for (const auto h : hashes_) {
            seq = (seq ^ h) * 1099511628211ull;
        }
        o.sequenceHash = seq;
        o.framesWritten = done_;
        o.pictureChange.oneFrame.assign(stats_.oneFrame.begin(), stats_.oneFrame.begin() + static_cast<std::ptrdiff_t>(
            std::min<std::size_t>(stats_.oneFrame.size(), done_ > 0 ? done_ - 1 : 0)));
        o.pictureChange.grid = stats_.grid;
        o.frameBrightness.assign(stats_.brightness.begin(),
                                 stats_.brightness.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(stats_.brightness.size(), done_)));
        if (stats_.refuseAtEnd) {
            o.error = stats_.refuseAtEnd->message;
        }
        if (stats_.supersample > 0.0f) {
            o.supersample = stats_.supersample;
            o.drawnWidth = static_cast<std::uint32_t>(static_cast<float>(q_.width) * stats_.supersample);
            o.drawnHeight = static_cast<std::uint32_t>(static_cast<float>(q_.height) * stats_.supersample);
        }
        if (q_.renderer == api::Renderer::Hybrid) {
            o.trace = json{{"renderer", "hybrid"}, {"framesTraced", framesTraced_}, {"interruptions", interruptions_}, {"drawnPlain", stats_.drawnPlain}};
        }
        return o;
    }

private:
    static std::uint64_t fnv1a64(const std::string& s) {
        std::uint64_t h = 14695981039346656037ull;
        for (const unsigned char c : s) {
            h = (h ^ c) * 1099511628211ull;
        }
        return h;
    }
    FakeStats& stats_;
    api::RenderRequest q_;
    std::string params_;
    std::uint64_t total_ = 1;
    std::uint64_t done_ = 0;
    bool cancelled_ = false;
    bool tracing_ = false;
    bool traced_ = false;
    std::uint64_t framesTraced_ = 0;
    std::uint64_t interruptions_ = 0;
    std::vector<std::uint64_t> hashes_;
};

class FakeBackend final : public api::RenderBackend {
public:
    explicit FakeBackend(FakeStats& stats) : stats_(stats) {}
    Result<void> ensureDevice() override {
        if (!device_) {
            device_ = true;
            ++stats_.devices;
        }
        return {};
    }
    bool deviceCreated() const override { return device_; }
    Result<std::unique_ptr<api::GpuRenderJob>> create(const api::RenderRequest& q) override {
        ++stats_.created;
        (std::this_thread::get_id() == stats_.hostThread ? stats_.createdOnHost : stats_.createdElsewhere)++;
        if (!stats_.createSays.empty() && q.note != nullptr) {
            const std::lock_guard lock(q.note->mutex);
            q.note->text = stats_.createSays;
            q.note->progress = 0.3;
        }
        if (stats_.createSleepMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(stats_.createSleepMs.load()));
        }
        if (!stats_.createWarning.empty()) {
            log::warn("{}", stats_.createWarning);
        }
        stats_.last = q;
        std::ifstream in(q.project);
        const json doc = json::parse(in, nullptr, false);
        if (doc.is_discarded()) {
            return fail("the snapshot '{}' is not JSON", q.project.string());
        }
        return std::unique_ptr<api::GpuRenderJob>(
            std::make_unique<FakeJob>(stats_, q, doc.value("parameters", json::object()).dump()));
    }

private:
    FakeStats& stats_;
    bool device_ = false;
};

struct Rig {
    FakeStats stats;
    fs::path root;
    fs::path lockDir;
    std::unique_ptr<api::EngineHost> host;
    std::unique_ptr<api::Session> session;

    explicit Rig(const std::string& name, bool gpu = true,
                 const std::function<void(api::EngineHostOptions&)>& configure = {},
                 api::ClientKind kind = api::ClientKind::Test) {
        root = freshDir(name);
        lockDir = root / "lock" / "avgen-gpu.lock";
        fs::create_directories(lockDir.parent_path());
        api::EngineHostOptions o;
        if (gpu) {
            o.renderBackend = [this] { return std::make_unique<FakeBackend>(stats); };
        }
        o.gpuLockPath = lockDir;
        o.gpuLockTimeoutSeconds = 30.0;
        if (configure) {
            configure(o);
        }
        host = std::make_unique<api::EngineHost>(std::move(o));
        host->bindHostThread();
        api::SessionOptions so;
        so.client = api::ClientInfo{kind, "jobs", "1"};
        so.permissions.readRoots = {root};
        so.permissions.writeRoots = {root};
        auto s = api::Session::create(std::move(so), *host);
        REQUIRE(s.has_value());
        session = std::move(*s);
        const api::CallResult made =
            session->call("project.create", json{{"path", "proj/proj.json"}, {"scene", "empty"}});
        INFO(made.toWire().dump());
        REQUIRE(made.success);
    }
    ~Rig() {
        if (session) {
            session->close();
        }
    }
    api::CallResult call(const std::string& tool, const json& args = json::object()) {
        return session->call(tool, args);
    }
    std::string start(const json& args) {
        const api::CallResult r = call("render.start", args);
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        REQUIRE(r.job.has_value());
        return *r.job;
    }
    json wait(const std::string& id, int timeoutMs = 10'000) {
        const api::CallResult r = call("job.wait", json{{"id", id}, {"timeoutMs", timeoutMs}});
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        return r.result;
    }
};

} // namespace

// ---- the GPU lock ------------------------------------------------------------------------------------

TEST_CASE("gpu lock: acquire writes pid and holder the script's way, release removes only our own", "[api][jobs][gpulock]") {
    const fs::path dir = freshDir("lock_acquire") / "avgen-gpu.lock";
    {
        api::GpuLock lock(dir, "tester");
        REQUIRE(lock.tryAcquire() == api::GpuLockAttempt::Acquired);
        CHECK(lock.ownsDirectory());
        CHECK(fs::is_directory(dir));
        CHECK(api::readLockPid(dir) == static_cast<long>(::getpid()));
        std::ifstream h(dir / "holder");
        std::string holder;
        std::getline(h, holder);
        CHECK(holder == "tester");
        CHECK_FALSE(fs::exists(dir / fmt::format("pid.{}", ::getpid()))); // renamed into place, not left beside it
        lock.release();
        CHECK_FALSE(fs::exists(dir));
    }
    // A holder that lost its lock (someone reclaimed it) does not remove the new owner's.
    {
        api::GpuLock lock(dir, "tester");
        REQUIRE(lock.tryAcquire() == api::GpuLockAttempt::Acquired);
        Child other;
        std::ofstream(dir / "pid") << other.pid << "\n";
        lock.release();
        CHECK(fs::is_directory(dir));
        fs::remove_all(dir);
    }
    // The default path is the script's, from the environment.
    const char* tmp = std::getenv("TMPDIR");
    CHECK(api::GpuLock::defaultPath() == fs::path(tmp != nullptr && tmp[0] ? tmp : "/tmp") / "avgen-gpu.lock");
}

TEST_CASE("gpu lock: a live foreign holder is waited for; a dead one is reclaimed", "[api][jobs][gpulock]") {
    const fs::path dir = freshDir("lock_stale") / "avgen-gpu.lock";
    Child holder;
    scriptStyleLock(dir, holder.pid, "another-agent");
    api::GpuLock lock(dir, "tester");
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Busy);
    REQUIRE(lock.lastHolder().has_value());
    CHECK(lock.lastHolder()->pid == holder.pid);
    CHECK(lock.lastHolder()->holder == "another-agent");
    CHECK(fs::is_directory(dir)); // untouched
    holder.kill();
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Acquired);
    CHECK(api::readLockPid(dir) == static_cast<long>(::getpid()));
}

TEST_CASE("gpu lock: a pid-less lock is reclaimed only once it is older than the grace", "[api][jobs][gpulock]") {
    const fs::path dir = freshDir("lock_unowned") / "avgen-gpu.lock";
    fs::create_directory(dir); // a winner between its mkdir and its pid
    api::GpuLock lock(dir, "tester");
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Busy);
    // Backdate it past the 30 s grace, as an ownerless lock from a crashed writer would be.
    struct timeval times[2];
    ::gettimeofday(&times[0], nullptr);
    times[0].tv_sec -= api::GpuLock::kUnownedGraceSeconds + 5;
    times[1] = times[0];
    REQUIRE(::utimes(dir.c_str(), times) == 0);
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Acquired);
}

TEST_CASE("gpu lock: a lock held by this process or an ancestor counts as ours, and is left alone",
          "[api][jobs][gpulock]") {
    // The suite's own situation: gpu-lock.sh holds the lock in the wrapper shell, our parent or further up.
    CHECK(api::isSelfOrAncestor(static_cast<long>(::getpid())));
    CHECK(api::isSelfOrAncestor(static_cast<long>(::getppid())));
    CHECK(api::parentPid(static_cast<long>(::getpid())) == static_cast<long>(::getppid()));
    Child child;
    CHECK_FALSE(api::isSelfOrAncestor(child.pid)); // a child is not an ancestor
    for (const long pid : {static_cast<long>(::getppid()), static_cast<long>(::getpid())}) {
        const fs::path dir = freshDir(fmt::format("lock_ancestor_{}", pid)) / "avgen-gpu.lock";
        scriptStyleLock(dir, pid, "gpu-lock.sh");
        {
            api::GpuLock lock(dir, "tester");
            CHECK(lock.tryAcquire() == api::GpuLockAttempt::HeldByAncestor);
            CHECK(lock.held());
            CHECK_FALSE(lock.ownsDirectory());
            lock.release();
        }
        CHECK(fs::is_directory(dir)); // the wrapper's lock is the wrapper's to remove
        CHECK(api::readLockPid(dir) == pid);
    }
}

TEST_CASE("gpu lock: interoperates with tools/gpu-lock.sh in both directions", "[api][jobs][gpulock]") {
    const fs::path script = fs::path(AVGEN_SOURCE_DIR) / "tools" / "gpu-lock.sh";
    REQUIRE(fs::exists(script));
    const fs::path tmp = freshDir("lock_script");
    const fs::path dir = tmp / "avgen-gpu.lock";
    const auto runScript = [&](const std::string& command) {
        const std::string line = fmt::format("TMPDIR='{}' AVGEN_AGENT=script AVGEN_GPU_LOCK_TIMEOUT=0 "
                                             "AVGEN_GPU_LOCK_POLL=0.1 /bin/bash '{}' {} >/dev/null 2>&1",
                                             tmp.string(), script.string(), command);
        const int status = std::system(line.c_str());
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    };
    // Ours held: the script times out (75) instead of sharing the GPU.
    {
        api::GpuLock lock(dir, "cpp");
        REQUIRE(lock.tryAcquire() == api::GpuLockAttempt::Acquired);
        CHECK(runScript("true") == 75);
        CHECK(api::readLockPid(dir) == static_cast<long>(::getpid())); // and did not reclaim a live lock
    }
    CHECK_FALSE(fs::exists(dir));
    CHECK(runScript("true") == 0); // free: it runs, and removes its own lock
    CHECK_FALSE(fs::exists(dir));
    // The script's held (backgrounded, so the holder is not our ancestor): we wait; when it ends, we take it.
    const std::string bg = fmt::format("TMPDIR='{}' AVGEN_AGENT=script /bin/bash '{}' /bin/sleep 2 >/dev/null 2>&1 &",
                                       tmp.string(), script.string());
    REQUIRE(std::system(bg.c_str()) == 0);
    api::GpuLock lock(dir, "cpp");
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    // The script writes `pid`, then `holder`: wait for both, or the holder can be read before it exists.
    while (!(fs::exists(dir / "pid") && fs::exists(dir / "holder") && fs::file_size(dir / "holder") > 0) &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Busy);
    REQUIRE(lock.lastHolder().has_value());
    CHECK(lock.lastHolder()->holder == "script");
    api::GpuLockAttempt a = api::GpuLockAttempt::Busy;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (a == api::GpuLockAttempt::Busy && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        a = lock.tryAcquire();
    }
    CHECK(a == api::GpuLockAttempt::Acquired);
}

TEST_CASE("gpu lock: the script's ticket queue grants in arrival order and never shares the GPU", "[api][jobs][gpulock]") {
    // tools/gpu-lock.sh "FIRST COME, FIRST SERVED": the queue's own checks live in a shell test that runs in a
    // private TMPDIR (it never touches the machine's lock). Its exit code is the verdict; its output says which check.
    const fs::path test = fs::path(AVGEN_SOURCE_DIR) / "tests" / "tools" / "test_gpu_lock_queue.sh";
    REQUIRE(fs::exists(test));
    // Its output goes to a log, and a failure quotes it, so a suite run says WHICH check failed.
    const fs::path log = freshDir("lock_queue_test") / "out.log";
    // ADR-2300: its checks 9-13 drive the engine's own lock through avgen_gpulock_probe, built with this suite.
    const fs::path probe = AVGEN_GPULOCK_PROBE;
    REQUIRE(fs::exists(probe));
    const std::string line = fmt::format("AVGEN_GPULOCK_PROBE='{}' /bin/bash '{}' >'{}' 2>&1", probe.string(),
                                         test.string(), log.string());
    const int status = std::system(line.c_str());
    REQUIRE(WIFEXITED(status));
    std::string out;
    {
        std::ifstream in(log);
        std::string l;
        while (std::getline(in, l)) {
            if (l.rfind("FAIL", 0) == 0 || l.rfind("gpu-lock queue:", 0) == 0) {
                out += l + "\n";
            }
        }
    }
    INFO(out);
    CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE("gpu lock: a pre-ADR-2390 copy of the script and the current one queue fairly against each other",
          "[api][jobs][gpulock][adr2390]") {
    // ADR-2390 moves the untagged CPU suite off the lock without touching the ticket format or the lock path. Queued
    // agents still run their own worktrees' older copies of the script, so a frozen copy and the current one alternate
    // on one queue in a private TMPDIR; the unlocked lane must add no ticket. Exit code is the verdict.
    const fs::path test = fs::path(AVGEN_SOURCE_DIR) / "tests" / "tools" / "test_gpu_lock_interop.sh";
    REQUIRE(fs::exists(test));
    const fs::path log = freshDir("lock_interop_test") / "out.log";
    const std::string line = fmt::format("/bin/bash '{}' >'{}' 2>&1", test.string(), log.string());
    const int status = std::system(line.c_str());
    REQUIRE(WIFEXITED(status));
    std::string out;
    {
        std::ifstream in(log);
        std::string l;
        while (std::getline(in, l)) {
            if (l.rfind("FAIL", 0) == 0 || l.rfind("gpu-lock interop:", 0) == 0) {
                out += l + "\n";
            }
        }
    }
    INFO(out);
    CHECK(WEXITSTATUS(status) == 0);
}

// ---- ADR-2300: the engine's lock takes a ticket ------------------------------------------------------------

TEST_CASE("gpu lock queue: a ticket's command line is read the way ps reads it", "[api][jobs][gpulock][adr2300]") {
    const auto self = api::processCommand(static_cast<long>(::getpid()));
    REQUIRE(self.has_value());
    CHECK(self->find("avgen") != std::string::npos);
    NamedChild child("gpu-lock-sleeper");
    const auto cmd = api::processCommand(child.pid);
    REQUIRE(cmd.has_value());
    CHECK(*cmd == "gpu-lock-sleeper 60");
    const long gone = child.pid;
    child.kill();
    CHECK_FALSE(api::processCommand(gone).has_value());
    // The names a ticket may have, and nothing else.
    CHECK(api::parseGpuTicket("q/0000000007")->kind == api::GpuTicketKind::Script);
    CHECK(api::parseGpuTicket("q/0000000007.e")->kind == api::GpuTicketKind::Engine);
    CHECK(api::parseGpuTicket("q/0000000007.i")->number == 7);
    CHECK_FALSE(api::parseGpuTicket("q/0000000007.x").has_value());
    CHECK_FALSE(api::parseGpuTicket("q/000000007").has_value());
    CHECK_FALSE(api::parseGpuTicket("q/pid.123").has_value());
}

TEST_CASE("gpu lock queue: the first Busy takes one engine ticket; Acquired drops it", "[api][jobs][gpulock][adr2300]") {
    const fs::path root = freshDir("queue_first");
    const fs::path dir = root / "avgen-gpu.lock";
    const fs::path queue = root / "avgen-gpu.queue";
    CHECK(api::GpuLock::queuePathFor(dir) == queue);
    Child holder;
    scriptStyleLock(dir, holder.pid, "another-agent");
    api::GpuLock lock(dir, "tester");
    CHECK(lock.ticket().empty());
    REQUIRE(lock.tryAcquire() == api::GpuLockAttempt::Busy);
    REQUIRE_FALSE(lock.ticket().empty());
    CHECK(lock.ticket() == queue / "0000000001.e");
    CHECK(queueNames(queue) == std::vector<std::string>{"0000000001.e"});
    CHECK(api::readLockPid(lock.ticket()) == static_cast<long>(::getpid()));
    CHECK_FALSE(fs::exists(lock.ticket() / fmt::format("pid.{}", ::getpid()))); // renamed into place
    {
        std::ifstream h(lock.ticket() / "holder");
        std::string name;
        std::getline(h, name);
        CHECK(name == "tester");
    }
    CHECK(fs::exists(lock.ticket() / "since"));
    // Later rounds keep the one ticket.
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Busy);
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Busy);
    CHECK(queueNames(queue) == std::vector<std::string>{"0000000001.e"});
    // The holder dies; we are head; the stale lock is reclaimed and the ticket goes.
    holder.kill();
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Acquired);
    CHECK(lock.ticket().empty());
    CHECK(queueNames(queue).empty());
    // The next number is above every ticket of every kind.
    lock.release();
    NamedChild script("gpu-lock-waiter");
    queueTicket(queue, "0000000041", script.pid, "script");
    queueTicket(queue, "0000000042.i", static_cast<long>(::getpid()), "show");
    Child other;
    scriptStyleLock(dir, other.pid, "another-agent");
    api::GpuLock second(dir, "tester");
    CHECK(second.tryAcquire() == api::GpuLockAttempt::Busy);
    CHECK(second.ticket() == queue / "0000000043.e");
}

TEST_CASE("gpu lock queue: a waiter whose ticket is not head makes no attempt", "[api][jobs][gpulock][adr2300]") {
    const fs::path root = freshDir("queue_not_head");
    const fs::path dir = root / "avgen-gpu.lock";
    const fs::path queue = root / "avgen-gpu.queue";
    NamedChild ahead("avgen-ahead");
    queueTicket(queue, "0000000001.e", ahead.pid, "ahead");
    api::GpuLock lock(dir, "tester");
    // The lock is free, but somebody live is queued ahead: a newcomer queues without racing them.
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Busy);
    CHECK_FALSE(fs::exists(dir));
    CHECK(lock.ticket() == queue / "0000000002.e");
    REQUIRE(lock.lastHolder().has_value());
    CHECK(lock.lastHolder()->pid == ahead.pid);
    CHECK(lock.lastHolder()->holder == "queued: ahead");
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Busy);
    CHECK_FALSE(fs::exists(dir)); // still no mkdir
    // The one ahead goes: its dead ticket is pruned, ours is head, and we take the lock.
    ahead.kill();
    CHECK(lock.tryAcquire() == api::GpuLockAttempt::Acquired);
    CHECK(api::readLockPid(dir) == static_cast<long>(::getpid()));
    CHECK(queueNames(queue).empty());
}

TEST_CASE("gpu lock queue: a ticket claimed but not yet given its pid is still dropped as ours", "[api][jobs][gpulock][adr2325]") {
    const fs::path root = freshDir("queue_claim");
    const fs::path dir = root / "avgen-gpu.lock";
    const fs::path queue = root / "avgen-gpu.queue";
    Child holder;
    scriptStyleLock(dir, holder.pid, "another-agent");
    {
        api::GpuLock lock(dir, "tester");
        REQUIRE(lock.tryAcquire() == api::GpuLockAttempt::Busy);
        const fs::path ticket = lock.ticket();
        REQUIRE(fs::exists(ticket / "pid"));
        // The window between the claim (mkdir) and the pid: the ticket is ours, though it names nobody yet.
        fs::remove(ticket / "pid");
        lock.cancel();
        CHECK_FALSE(fs::exists(ticket));
    }
    {
        api::GpuLock lock(dir, "tester");
        REQUIRE(lock.tryAcquire() == api::GpuLockAttempt::Busy);
        const fs::path ticket = lock.ticket();
        // A ticket that now names another live pid (pruned and reused by someone else) is theirs: left alone.
        std::ofstream(ticket / "pid", std::ios::trunc) << holder.pid << "\n";
        lock.cancel();
        CHECK(fs::exists(ticket));
        fs::remove_all(ticket);
    }
    CHECK(api::readLockPid(dir) == holder.pid);
}

TEST_CASE("gpu lock queue: release, cancel and the destructor drop the ticket", "[api][jobs][gpulock][adr2300]") {
    const fs::path root = freshDir("queue_drop");
    const fs::path dir = root / "avgen-gpu.lock";
    const fs::path queue = root / "avgen-gpu.queue";
    Child holder;
    scriptStyleLock(dir, holder.pid, "another-agent");
    {
        api::GpuLock lock(dir, "tester");
        REQUIRE(lock.tryAcquire() == api::GpuLockAttempt::Busy);
        REQUIRE(fs::exists(lock.ticket()));
        lock.release();
        CHECK(lock.ticket().empty());
        CHECK(queueNames(queue).empty());
    }
    {
        api::GpuLock lock(dir, "tester");
        REQUIRE(lock.tryAcquire() == api::GpuLockAttempt::Busy);
        lock.cancel();
        CHECK(queueNames(queue).empty());
        // Cancelled, then asked again: a newcomer once more, with a new ticket.
        REQUIRE(lock.tryAcquire() == api::GpuLockAttempt::Busy);
        CHECK(queueNames(queue).size() == 1);
        // A lane change drops a ticket taken in the other lane.
        lock.setPriority(api::GpuLock::Priority::Interactive);
        CHECK(queueNames(queue).empty());
        REQUIRE(lock.tryAcquire() == api::GpuLockAttempt::Busy);
        REQUIRE(queueNames(queue).size() == 1);
        CHECK(queueNames(queue)[0].ends_with(".i"));
    }
    CHECK(queueNames(queue).empty()); // the destructor
    CHECK(api::readLockPid(dir) == holder.pid); // and nobody touched the holder's lock
}

TEST_CASE("gpu lock queue: a lock held by an ancestor takes no ticket", "[api][jobs][gpulock][adr2300]") {
    const fs::path root = freshDir("queue_ancestor");
    const fs::path dir = root / "avgen-gpu.lock";
    const fs::path queue = root / "avgen-gpu.queue";
    scriptStyleLock(dir, static_cast<long>(::getppid()), "gpu-lock.sh");
    NamedChild ahead("avgen-ahead");
    queueTicket(queue, "0000000001.e", ahead.pid, "ahead"); // even with somebody queued
    for (const auto priority : {api::GpuLock::Priority::Normal, api::GpuLock::Priority::Interactive}) {
        api::GpuLock lock(dir, "tester", priority);
        CHECK(lock.tryAcquire() == api::GpuLockAttempt::HeldByAncestor);
        CHECK(lock.ticket().empty());
        CHECK(queueNames(queue) == std::vector<std::string>{"0000000001.e"});
    }
    CHECK(api::readLockPid(dir) == static_cast<long>(::getppid()));
}

TEST_CASE("gpu lock queue: dead, recycled and long pid-less tickets are pruned; live ones of each kind stay",
          "[api][jobs][gpulock][adr2300]") {
    const fs::path queue = freshDir("queue_prune") / "avgen-gpu.queue";
    pid_t dead = 0;
    {
        Child c;
        dead = c.pid;
    } // killed and reaped
    Child sleeper;                        // alive, but neither an avgen binary nor a gpu-lock script
    NamedChild engine("avgen-engine");
    NamedChild script("gpu-lock-script");
    queueTicket(queue, "0000000001.e", dead, "dead");
    queueTicket(queue, "0000000002.e", sleeper.pid, "recycled");
    queueTicket(queue, "0000000003", engine.pid, "plain-but-avgen"); // a plain ticket must be a gpu-lock process
    queueTicket(queue, "0000000004.i", sleeper.pid, "recycled-interactive");
    const fs::path young = queueTicket(queue, "0000000005.e", 0, "young"); // between its mkdir and its pid
    const fs::path old = queueTicket(queue, "0000000006.e", 0, "old");
    struct timeval times[2];
    ::gettimeofday(&times[0], nullptr);
    times[0].tv_sec -= api::GpuLock::kUnownedGraceSeconds + 5;
    times[1] = times[0];
    REQUIRE(::utimes(old.c_str(), times) == 0);
    queueTicket(queue, "0000000007.e", engine.pid, "engine");
    queueTicket(queue, "0000000008", script.pid, "script");
    const api::GpuQueueHeads heads = api::scanGpuQueue(queue);
    CHECK(queueNames(queue) == std::vector<std::string>{"0000000005.e", "0000000007.e", "0000000008"});
    REQUIRE(heads.head().has_value());
    CHECK(heads.head()->path == young); // a young pid-less ticket keeps its place
    CHECK_FALSE(heads.interactive.has_value());
    // The young one goes: the next live ticket is head.
    fs::remove_all(young);
    CHECK(api::scanGpuQueue(queue).head()->path == queue / "0000000007.e");
}

TEST_CASE("gpu lock queue: interactive is head over earlier normal tickets, behind an earlier interactive one",
          "[api][jobs][gpulock][adr2300]") {
    const fs::path root = freshDir("queue_interactive");
    const fs::path dir = root / "avgen-gpu.lock";
    const fs::path queue = root / "avgen-gpu.queue";
    Child holder;
    scriptStyleLock(dir, holder.pid, "suite");
    NamedChild script("gpu-lock-waiter");
    NamedChild engine("avgen-render");
    queueTicket(queue, "0000000001", script.pid, "suite-2");
    queueTicket(queue, "0000000002.e", engine.pid, "render");
    api::GpuLock show(dir, "show", api::GpuLock::Priority::Interactive);
    CHECK(show.tryAcquire() == api::GpuLockAttempt::Busy);
    CHECK(show.ticket() == queue / "0000000003.i");
    CHECK(api::scanGpuQueue(queue).head()->path == show.ticket()); // ahead of the earlier normal ones
    CHECK(api::readLockPid(dir) == holder.pid);                     // and the holder keeps the lock
    // A second show arriving later queues behind the first.
    api::GpuLock later(dir, "show-2", api::GpuLock::Priority::Interactive);
    CHECK(later.tryAcquire() == api::GpuLockAttempt::Busy);
    CHECK(later.ticket() == queue / "0000000004.i");
    CHECK(api::scanGpuQueue(queue).head()->path == show.ticket());
    // The holder ends (dies): the later show is not head, so it does not take it; the first does.
    const long holderPid = holder.pid;
    holder.kill();
    CHECK(later.tryAcquire() == api::GpuLockAttempt::Busy);
    CHECK(api::readLockPid(dir) == holderPid); // not head: it did not even reclaim the stale lock
    CHECK(show.tryAcquire() == api::GpuLockAttempt::Acquired);
    CHECK(show.ticket().empty());
    CHECK(api::scanGpuQueue(queue).head()->path == later.ticket());
    // A normal newcomer, with the lock held by another process and an interactive ticket queued, queues behind
    // everyone. (Not under our own show's lock: a lock this process holds counts as ours, HeldByAncestor.)
    show.release();
    Child other;
    scriptStyleLock(dir, other.pid, "suite-3");
    api::GpuLock job(dir, "job");
    CHECK(job.tryAcquire() == api::GpuLockAttempt::Busy);
    CHECK(job.ticket() == queue / "0000000005.e");
    CHECK(api::scanGpuQueue(queue).head()->path == later.ticket());
}

// ---- the job table -------------------------------------------------------------------------------------

TEST_CASE("job table: states, cancel, wait and the listener", "[api][jobs]") {
    api::JobTable table;
    std::vector<json> events;
    table.setListener([&](const json& e) { events.push_back(e); });
    const std::string id = table.create("render.start", "sequence", json{{"start", 0}}, "/tmp/s.json");
    CHECK(id == "job-1");
    REQUIRE(table.get(id));
    CHECK(table.get(id)->state == api::JobState::Queued);
    CHECK(table.unfinished() == 1);
    CHECK_FALSE(table.get("job-9"));
    // A wait on an unfinished job times out with the record as it is.
    const auto t0 = std::chrono::steady_clock::now();
    const auto early = table.wait(id, std::chrono::milliseconds(50));
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(45));
    REQUIRE(early);
    CHECK(early->state == api::JobState::Queued);
    // A waiter on another thread is released by the update that finishes it.
    std::optional<api::JobRecord> waited;
    std::thread waiter([&] { waited = table.wait(id, std::chrono::seconds(10)); });
    table.update(id, [](api::JobRecord& r) { r.state = api::JobState::Running; r.phase = "rendering"; });
    CHECK(table.requestCancel(id));
    CHECK(table.cancelRequested(id));
    table.update(id, [](api::JobRecord& r) { r.state = api::JobState::Cancelled; r.phase = "cancelled"; });
    waiter.join();
    REQUIRE(waited);
    CHECK(waited->state == api::JobState::Cancelled);
    CHECK(waited->finished != std::chrono::system_clock::time_point{});
    CHECK_FALSE(table.requestCancel(id)); // finished: nothing to cancel
    CHECK(table.unfinished() == 0);
    // Every state change reached the listener.
    REQUIRE(events.size() >= 2);
    CHECK(events.front().at("state") == "running");
    CHECK(events.back().at("state") == "cancelled");
    const json j = table.get(id)->toJson();
    CHECK(j.at("state") == "cancelled");
    CHECK(j.at("error").is_null());
}

// ---- the EngineHost's job queue, through the tools ------------------------------------------------------

TEST_CASE("engine host jobs: a sequence runs queued -> preparing -> running -> succeeded with hashes and files",
          "[api][jobs]") {
    Rig rig("lifecycle");
    std::vector<std::string> states;
    rig.session->jobs().setListener([&](const json& e) {
        const std::string s = e.at("state").get<std::string>();
        if (states.empty() || states.back() != s) {
            states.push_back(s);
        }
    });
    CHECK(rig.host->canRender());
    CHECK_FALSE(rig.host->jobStats().deviceCreated);
    const std::string id = rig.start(json{{"range", "0:0.5"}, {"fps", 8}, {"width", 64}, {"height", 32},
                                          {"output", "png"}, {"path", "renders/seq"}});
    const json queued = rig.call("job.status", json{{"id", id}}).result;
    CHECK(queued.at("state") == "queued");
    CHECK(queued.at("framesTotal") == 4);
    const json done = rig.wait(id);
    CHECK(done.at("state") == "succeeded");
    CHECK(done.at("timedOut") == false);
    const json& result = done.at("result");
    CHECK(result.at("frameHashes").size() == 4);
    CHECK(result.at("sequenceHash").get<std::string>().size() == 16);
    REQUIRE(done.at("outputs").size() == 4);
    for (const json& o : done.at("outputs")) {
        const auto sha = sha256File(o.at("path").get<std::string>());
        REQUIRE(sha);
        CHECK(o.at("sha256") == *sha);
    }
    CHECK(fs::path(done.at("outputs")[0].at("path").get<std::string>()).parent_path() ==
          rig.root / "proj" / "renders" / "seq");
    CHECK(result.at("lock").at("waited") == false);
    CHECK(result.at("lock").at("path") == rig.lockDir.string());
    CHECK(result.at("timing").at("deviceCreated") == true);
    CHECK_FALSE(fs::exists(rig.lockDir)); // released between jobs: an idle host holds nothing
    CHECK(rig.stats.devices == 1);
    CHECK(states == std::vector<std::string>{"queued", "preparing", "running", "succeeded"});
    // The snapshot is in the session's scratch directory, not beside the project.
    const fs::path snapshot = done.at("provenance").at("snapshot").at("path").get<std::string>();
    CHECK(snapshot.parent_path() == *rig.session->scratchDir());
    CHECK_FALSE(api::pathInside(snapshot, rig.root));
    // A second job reuses the device.
    const std::string again = rig.start(json{{"range", "0:0.25"}, {"fps", 8}, {"output", "png"}, {"path", "renders/b"}});
    CHECK(rig.wait(again).at("result").at("timing").at("deviceCreated") == false);
    CHECK(rig.stats.devices == 1);
    // job.list has both, newest first.
    const json list = rig.call("job.list").result.at("jobs");
    REQUIRE(list.size() == 2);
    CHECK(list[0].at("id") == again);
    CHECK(list[1].at("id") == id);
}

TEST_CASE("engine host jobs: a render right after parameter.set, unsaved, renders the change", "[api][jobs]") {
    Rig rig("unsaved");
    const auto capture = [&](const std::string& path) {
        const api::CallResult r = rig.call("render.capture", json{{"frame", 3}, {"fps", 24}, {"path", path}});
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        const json done = rig.wait(*r.job);
        REQUIRE(done.at("state") == "succeeded");
        return done.at("result").at("frameHash").get<std::string>();
    };
    const std::string before = capture("a.png");
    CHECK(capture("a2.png") == before);
    const fs::path file = rig.root / "proj" / "proj.json";
    const std::string onDisk = *sha256File(file);
    REQUIRE(rig.call("parameter.set", json{{"path", "camera/fov"}, {"value", 71.0}}).success);
    const std::string after = capture("b.png");
    CHECK(after != before);
    CHECK(*sha256File(file) == onDisk); // nothing was saved
    CHECK(fs::exists(rig.root / "proj" / "b.png"));
}

TEST_CASE("engine host jobs: a render refused for the GPU's sake says so in its own code, recovery and details",
          "[api][jobs][adr3274]") {
    Rig rig("refused");
    const api::GpuJobRefusal tooLarge{ai::ToolErrorCode::OutOfRange, "that picture is too large", "render at 1920x1080",
                                      json{{"supersample", 2.0}}};
    const api::GpuJobRefusal stopped{ai::ToolErrorCode::FailedPrecondition, "macOS stopped the render",
                                     "save the project and restart AV Gen", json{{"restartNeeded", true}}};
    const auto check = [&](const std::string& path, const api::GpuJobRefusal& want) {
        const std::string id = rig.start(json{{"range", "0:0.25"}, {"fps", 8}, {"width", 64}, {"height", 32},
                                              {"output", "png"}, {"path", path}});
        const json done = rig.wait(id);
        INFO(done.dump());
        REQUIRE(done.at("state") == "failed");
        const json& error = done.at("error");
        CHECK(error.at("code") == std::string(ai::toolErrorCodeName(want.code)));
        CHECK(error.at("message") == want.message);
        CHECK(error.at("recovery") == want.recovery);
        CHECK(error.at("details") == want.details);
        CHECK_FALSE(fs::exists(rig.lockDir)); // the machine lock went back
    };
    rig.stats.refuseAtStart = tooLarge;
    check("renders/start", tooLarge);
    rig.stats.refuseAtStart.reset();
    rig.stats.refuseAtEnd = stopped;
    check("renders/end", stopped);
    rig.stats.refuseAtEnd.reset();
    // and the next one, not refused, runs
    const std::string id = rig.start(json{{"range", "0:0.25"}, {"fps", 8}, {"output", "png"}, {"path", "renders/ok"}});
    CHECK(rig.wait(id).at("state") == "succeeded");
}

TEST_CASE("engine host jobs: the job record says the size a render was drawn at, and the supersample behind it",
          "[api][jobs][adr3274]") {
    Rig rig("drawn_size");
    rig.stats.supersample = 2.0f;
    const std::string id = rig.start(json{{"range", "0:0.25"}, {"fps", 8}, {"width", 64}, {"height", 32},
                                          {"output", "png"}, {"path", "renders/ss"}});
    const json done = rig.wait(id);
    INFO(done.dump());
    REQUIRE(done.at("state") == "succeeded");
    const json& result = done.at("result");
    CHECK(result.at("size") == json{{"width", 64}, {"height", 32}});
    CHECK(result.at("drawnSize") == json{{"width", 128}, {"height", 64}});
    CHECK(result.at("supersample") == 2.0);
}

TEST_CASE("engine host jobs: a render says how much its light jumps between frames, and one frame says nothing",
          "[api][jobs][light-steps]") {
    Rig rig("light");
    rig.stats.brightness = {50, 51, 71, 71};
    rig.stats.oneFrame = {0.0f, 30.0f, 0.0f};
    const std::string id = rig.start(json{{"range", "2:2.5"}, {"fps", 8}, {"width", 64}, {"height", 32},
                                          {"output", "png"}, {"path", "renders/seq"}});
    const auto answer = rig.call("job.wait", json{{"id", id}, {"timeoutMs", 20000}});
    const json steps = answer.result.at("result").at("lightSteps");
    CHECK(steps.at("max") == 20.0);
    CHECK(steps.at("over4") == 1);
    CHECK(steps.at("largest")[0].at("time") == 2.25); // the song's clock, not the clip's
    // A film's thousands of hashes make the whole answer too large for an agent: the summary and the manifest have it.
    CHECK(answer.summary.find("max 20.00 at 2.25 s, 1 over 4") != std::string::npos);
    const json listed = rig.call("output.list").result.at("outputs");
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].at("lightSteps") == steps);
    // ADR-3209: the same for how much of the picture changes, on the song's clock too.
    CHECK(answer.result.at("result").at("pictureChange").at("oneFrame").at("largest")[0] == json{{"time", 2.25}, {"share", 30.0}});
    CHECK(answer.summary.find("one frame changes at most 30.0% of the picture (at 2.25 s)") != std::string::npos);
    CHECK(listed[0].at("pictureChange") == answer.result.at("result").at("pictureChange"));

    const std::string one = rig.start(json{{"range", "2:2.1"}, {"fps", 8}, {"output", "png"}, {"path", "renders/one"}});
    const auto single = rig.call("job.wait", json{{"id", one}, {"timeoutMs", 20000}});
    CHECK(single.result.at("result").at("frames") == 1);
    CHECK(single.result.at("result").at("lightSteps").is_null());
    CHECK(single.summary.find("light steps") == std::string::npos);
    CHECK(single.summary.find("one frame changes") == std::string::npos);
}

TEST_CASE("engine host jobs: a render whose light flashes says so in its result, its summary and its warnings",
          "[api][jobs][light-repeats]") {
    Rig rig("flashing");
    rig.stats.grid = {1, 1, {}};
    for (int f = 0; f < 30; ++f) {
        rig.stats.grid.light.push_back(f % 4 == 0 ? 90.0f : 40.0f); // 3 s at 10, two and a half times a second
    }
    const auto run = [&](const char* folder) {
        const std::string id = rig.start(json{{"range", "2:5"}, {"fps", 10}, {"width", 64}, {"height", 32}, {"output", "png"}, {"path", folder}});
        return rig.call("job.wait", json{{"id", id}, {"timeoutMs", 20000}});
    };
    const auto flashing = run("renders/flash");
    const json& result = flashing.result.at("result");
    INFO(result.dump());
    CHECK(result.at("lightRepeats").at("share") == 100.0);
    CHECK(result.at("lightRepeats").at("over").at(0).at("start") == 2.0);
    CHECK(flashing.summary.find("FLASHING: 100% of the picture") != std::string::npos);
    CHECK(result.at("warnings").dump().find("the light flashes: 100% of the picture") != std::string::npos);
    CHECK(rig.call("output.list").result.at("outputs").at(0).at("lightRepeats") == result.at("lightRepeats"));

    rig.stats.grid.light.assign(30, 40.0f);
    const auto calm = run("renders/calm");
    CHECK(calm.result.at("result").at("lightRepeats").at("share") == 0.0);
    CHECK(calm.result.at("result").at("warnings").dump().find("flashes") == std::string::npos);
}

TEST_CASE("engine host jobs: output outside the write roots is refused before any GPU work", "[api][jobs]") {
    Rig rig("outside");
    const fs::path outside = freshDir("outside_target");
    for (const json& args : {json{{"frame", 0}, {"path", (outside / "x.png").string()}},
                             json{{"frame", 0}, {"path", "../../../x.png"}}}) {
        const api::CallResult r = rig.call("render.capture", args);
        INFO(r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::PermissionDenied);
    }
    const api::CallResult seq = rig.call("render.start", json{{"range", "0:1"}, {"output", "png"}, {"path", outside.string()}});
    CHECK(seq.error->code == ai::ToolErrorCode::PermissionDenied);
    CHECK(rig.stats.created == 0);
    CHECK(rig.stats.devices == 0);
    CHECK_FALSE(rig.host->jobStats().deviceCreated);
    CHECK(rig.call("job.list").result.at("jobs").empty());
}

// ADR-3385: folders of frames filled a project; a clip shows the same motion.
TEST_CASE("Studio's agents check motion on a clip: a long run of frames is refused, a short or wanted one is not", "[api][jobs][cleanup]") {
    const json longRun{{"range", "0:5"}, {"output", "png"}, {"path", "seq"}, {"fps", 30}, {"width", 16}, {"height", 16}};
    SECTION("an agent") {
        Rig rig("agent-frames", true, {}, api::ClientKind::StudioAgent);
        const api::CallResult r = rig.call("render.start", longRun);
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::InvalidArguments);
        CHECK(r.error->recovery.find("footage.look") != std::string::npos);
        CHECK(rig.stats.created == 0);
        json shorter = longRun;
        shorter["range"] = "0:4";
        CHECK(rig.call("render.start", shorter).success);
        json clip = longRun;
        clip["output"] = "video";
        clip["path"] = "seq.mp4";
        CHECK(rig.call("render.start", clip).success);
        json wanted = longRun;
        wanted["deliverFrames"] = true;
        wanted["path"] = "wanted";
        const api::CallResult w = rig.call("render.start", wanted);
        REQUIRE(w.success);
        CHECK(rig.call("job.status", json{{"id", *w.job}}).result.at("request").at("deliverFrames") == true);
    }
    SECTION("a person") {
        Rig rig("person-frames", true, {}, api::ClientKind::Studio);
        CHECK(rig.call("render.start", longRun).success);
    }
}

// ADR-3340: a take is named, the job is told its folder, and the whole performance is the range.
TEST_CASE("engine host jobs: render.start renders a take of the project by name", "[api][jobs][take]") {
    Rig rig("take-render");
    const fs::path project = rig.host->engine().projectPath();
    const fs::path takeDir = project.parent_path() / "takes" / "night one";
    fs::create_directories(takeDir);
    json header{{"format", "avgen-take"}, {"version", 1}, {"state", "complete"}, {"name", "night one"},
                {"startHostNs", 1'000'000'000ull}, {"endHostNs", 6'000'000'000ull}, {"setup", {{"startAt", 3.0}}}};
    std::ofstream(takeDir / "take.json") << header.dump();
    std::ofstream(takeDir / "events.log") << "";

    const api::CallResult none = rig.call("render.start", json{{"take", "nothing"}, {"output", "png"}, {"path", "a"}});
    CHECK_FALSE(none.success);
    const api::CallResult outside =
        rig.call("render.start", json{{"take", "../night one"}, {"output", "png"}, {"path", "a"}});
    CHECK_FALSE(outside.success);
    CHECK(rig.stats.created == 0);

    const std::string id = rig.start(json{{"take", "night one"}, {"output", "png"}, {"path", "a"}, {"fps", 10},
                                          {"offsetMs", 12.5}, {"history", "seek"}});
    const json done = rig.wait(id);
    CHECK(rig.stats.last.takeDir == takeDir);
    CHECK(rig.stats.last.takeOffsetMs == 12.5);
    CHECK(rig.stats.last.startSeconds == 0.0);
    CHECK(rig.stats.last.endSeconds == Catch::Approx(2.0));
    CHECK(rig.stats.last.history == api::RenderHistory::Play);
    CHECK(done.at("provenance").at("take").at("name") == "night one");
    CHECK(done.at("provenance").at("take").at("offsetMs") == 12.5);
}

// ADR-3279: the same for a link in the project that leads outside, to a folder or to a file.
TEST_CASE("engine host jobs: no picture is written outside through a link in the project", "[api][jobs][security][adr3279]") {
    const json still{{"frame", 0}, {"path", "renders/a.png"}};
    const json frames{{"range", "0:1"}, {"output", "png"}, {"path", "renders/seq"}};
    const json shader{{"name", "tint"},
                      {"source", "/*{\"INPUTS\": []}*/\nfn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> "
                                 "{ return vec4<f32>(uv, 0.0, 1.0); }\n"}};
    struct Row {
        const char* tool;
        json args;
        const char* link;
        bool file;
    };
    for (const Row& row : {Row{"render.capture", still, "renders", false}, Row{"render.capture", still, "renders/a.png", true},
                           Row{"render.start", frames, "renders", false}, Row{"render.start", frames, "renders/seq", false},
                           Row{"shader.check", shader, "renders/shader-checks", false}}) {
        DYNAMIC_SECTION(row.tool << " with a link at " << row.link) {
            Rig rig("links");
            const fs::path outside = freshDir("links_target");
            std::ofstream(outside / "victim") << "UNTOUCHED";
            const fs::path link = rig.root / "proj" / row.link;
            std::error_code ec;
            fs::remove_all(link, ec);
            fs::create_directories(link.parent_path());
            fs::create_symlink(row.file ? outside / "victim" : outside, link);
            const api::CallResult r = rig.call(row.tool, row.args);
            INFO(r.toWire().dump());
            REQUIRE_FALSE(r.success);
            CHECK(r.error->code == ai::ToolErrorCode::PermissionDenied);
            CHECK(r.error->message.find(std::string(row.link) + "' is a link to") != std::string::npos);
            CHECK(r.error->message.find("nothing was written") != std::string::npos);
            CHECK(fs::file_size(outside / "victim") == 9);
            CHECK(std::distance(fs::directory_iterator(outside), fs::directory_iterator{}) == 1);
            CHECK(rig.stats.created == 0);
        }
    }
}

TEST_CASE("engine host jobs: the FIFO holds four; cancel stops a queued job and a running one keeps its frames",
          "[api][jobs]") {
    Rig rig("queue");
    std::vector<std::string> ids;
    for (int i = 0; i < 4; ++i) {
        ids.push_back(rig.start(json{{"range", "0:1"}, {"fps", 10}, {"output", "png"}, {"path", fmt::format("q{}", i)}}));
    }
    const api::CallResult fifth = rig.call("render.start", json{{"range", "0:1"}, {"output", "png"}, {"path", "q5"}});
    REQUIRE_FALSE(fifth.success);
    CHECK(fifth.error->code == ai::ToolErrorCode::Busy);
    CHECK(rig.call("job.list").result.at("jobs").size() == 4); // a refused submission leaves no record
    // A queued job cancelled never starts.
    REQUIRE(rig.call("job.cancel", json{{"id", ids[3]}}).success);
    // The first runs a few slices, then is cancelled mid-sequence.
    for (int i = 0; i < 6; ++i) {
        (void)rig.host->stepJobs();
    }
    const json mid = rig.call("job.status", json{{"id", ids[0]}}).result;
    REQUIRE(mid.at("state") == "running");
    REQUIRE(rig.call("job.cancel", json{{"id", ids[0]}}).success);
    const json cancelled = rig.wait(ids[0]);
    CHECK(cancelled.at("state") == "cancelled");
    const std::size_t partial = cancelled.at("outputs").size();
    CHECK(partial > 0);
    CHECK(partial < 10);
    CHECK(cancelled.at("result").at("frameHashes").size() == partial);
    const json never = rig.wait(ids[3]);
    CHECK(never.at("state") == "cancelled");
    CHECK(never.at("outputs").empty());
    CHECK(rig.wait(ids[1]).at("state") == "succeeded");
    CHECK(rig.wait(ids[2]).at("state") == "succeeded");
    CHECK(rig.stats.started == 3); // the cancelled-in-queue job never reached the GPU
    CHECK(rig.call("job.status", json{{"id", "job-99"}}).error->code == ai::ToolErrorCode::NotFound);
}

TEST_CASE("engine host jobs: a job waits for the machine lock a live process holds, then runs", "[api][jobs][gpulock]") {
    Rig rig("lockwait");
    Child holder;
    scriptStyleLock(rig.lockDir, holder.pid, "other-agent");
    const std::string id = rig.start(json{{"range", "0:0.25"}, {"fps", 8}, {"output", "png"}, {"path", "w"}});
    // Let the host see the lock busy (its pump runs inside the calls), then read the record.
    json waiting;
    for (int i = 0; i < 50; ++i) {
        (void)rig.session->host().stepJobs(); // this test's thread is the host's: it drives the jobs
        waiting = rig.call("job.status", json{{"id", id}}).result;
        if (waiting.value("waitingForLock", false)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    CHECK(waiting.at("state") == "preparing");
    CHECK(waiting.at("phase") == "waiting for the GPU lock"); // ADR-2180: a phase of its own
    CHECK(waiting.at("waitingForLock") == true);
    CHECK(waiting.at("lockHolder").get<std::string>().find("other-agent") != std::string::npos);
    CHECK(rig.stats.devices == 0); // the device waits for the lock too
    // ADR-2180: a wait with a 400 ms timeout does not return while the job waits for somebody else's lock. The holder
    // dies (without releasing: reclaimed as stale) after 900 ms, and the wait returns the finished job.
    std::thread killer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{900});
        holder.kill();
    });
    const auto began = std::chrono::steady_clock::now();
    const json done = rig.wait(id, 400);
    const double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    killer.join();
    CHECK(done.at("timedOut") == false);
    CHECK(waited > 0.8);
    CHECK(done.at("state") == "succeeded");
    CHECK(done.at("result").at("lock").at("waited") == true);
    CHECK(done.at("result").at("lock").at("waitedSeconds").get<double>() > 0.3);
}

TEST_CASE("engine host jobs: job.wait blocks the caller, never the host; calls stay answered while a job runs",
          "[api][jobs][needs-lock]") {
    Rig rig("offhost");
    // The job cannot finish until the test lets it (a hybrid frame whose trace is held), so what is asked below is asked
    // while it runs and while the wait blocks, however slow the machine. No time limit: a slow answer is not a blocked one.
    rig.stats.traceHold = true;
    std::thread hostThread([&] { rig.host->run(*rig.session); });
    const api::CallResult started = rig.session->call(
        "render.start", json{{"range", "0:0.5"}, {"fps", 4}, {"output", "png"}, {"path", "slow"}, {"renderer", "hybrid"},
                             {"pathtrace", {{"samples", 8}}}});
    REQUIRE(started.success);
    std::atomic<bool> waitDone{false};
    json waited;
    std::thread waiter([&] {
        waited = rig.session->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 20'000}}).result;
        waitDone = true;
    });
    // While the waiter blocks and the job renders, reads are answered by the host. A host blocked by the wait answers
    // nothing until the wait has given up, and then this sees that it has.
    int answeredWhileWaiting = 0;
    for (int i = 0; i < 20; ++i) {
        const api::CallResult s = rig.session->call("job.status", json{{"id", *started.job}});
        const api::CallResult p = rig.session->call("parameter.get", json{{"paths", json::array({"camera/fov"})}});
        CHECK(s.success);
        CHECK(p.success);
        if (s.success && s.result.at("state") == "running" && !waitDone) {
            ++answeredWhileWaiting;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(answeredWhileWaiting >= 10);
    CHECK_FALSE(waitDone.load());
    rig.stats.traceHold = false;
    waiter.join();
    CHECK(waited.at("state") == "succeeded");
    rig.host->stop();
    hostThread.join();
    rig.host->bindHostThread();
}

TEST_CASE("engine host jobs: no GPU half, and the live policy, refuse render jobs", "[api][jobs]") {
    {
        Rig cpu("nogpu", false);
        CHECK_FALSE(cpu.host->canRender());
        const api::CallResult r = cpu.call("render.capture", json{{"frame", 0}, {"path", "a.png"}});
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Unavailable);
        CHECK(cpu.call("job.list").success);
    }
    // Owner decision 3: while Studio runs a show, an external client's render is Busy (the job class).
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    host.queue().bindToCurrentThread();
    host.setShowPredicate([] { return true; });
    api::SessionOptions so;
    so.client = api::ClientInfo{api::ClientKind::JsonRpc, "external", "1"};
    so.policy = api::HostPolicy::Live;
    auto session = api::Session::create(std::move(so), host);
    REQUIRE(session.has_value());
    for (const auto& [tool, args] : {std::pair{"render.capture", json{{"path", "x.png"}}},
                                     std::pair{"render.start", json{{"path", "x"}, {"range", "0:1"}, {"output", "png"}}}}) {
        const api::CallResult r = (*session)->call(tool, args);
        INFO(tool << " " << r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
    }
    CHECK((*session)->call("job.list").success); // reads stay available
}

TEST_CASE("engine host jobs: a cancelled sequence in a reused folder lists only its own frames", "[api][jobs]") {
    // UI-readiness audit (job and result lifecycle): finishActive listed every frame_%06d file in the range, so an
    // earlier render's frames were reported, with their sha256s, as a cancelled job's output.
    Rig rig("reuse");
    const json first = rig.wait(rig.start(json{{"range", "0:1"}, {"fps", 10}, {"output", "png"}, {"path", "renders/r"}}));
    REQUIRE(first.at("state") == "succeeded");
    REQUIRE(first.at("outputs").size() == 10);
    // The earlier render's files are old.
    for (const json& o : first.at("outputs")) {
        const fs::path f = o.at("path").get<std::string>();
        fs::last_write_time(f, fs::last_write_time(f) - std::chrono::hours(1));
    }
    const std::string again = rig.start(json{{"range", "0:1"}, {"fps", 10}, {"output", "png"}, {"path", "renders/r"}});
    for (int i = 0; i < 4; ++i) {
        (void)rig.host->stepJobs();
    }
    REQUIRE(rig.call("job.cancel", json{{"id", again}}).success);
    const json cancelled = rig.wait(again);
    REQUIRE(cancelled.at("state") == "cancelled");
    const std::size_t hashed = cancelled.at("result").at("frameHashes").size();
    CHECK(hashed < 10);
    CHECK(cancelled.at("outputs").size() <= hashed); // never the earlier render's leftovers
    for (const json& o : cancelled.at("outputs")) {
        CHECK(o.at("frame").get<std::uint64_t>() < hashed);
    }
}

// ---- ADR-2165/2167 (Engine API stage S10): the show, the operator's jobs, and the show's GPU lock -------------

namespace {

// A show the test switches on and off, with the reasons Studio would give.
struct ShowSwitch {
    bool on = false;
    api::ShowFacts facts{.outputsOpen = 1};
    void install(api::EngineHost& host) {
        host.local().setShowState([this] { return on ? api::showStateFor(facts) : api::ShowState{}; });
    }
};

std::string readHolderFile(const fs::path& dir) {
    std::ifstream in(dir / "holder");
    std::string text;
    std::getline(in, text);
    return text;
}

json recordOf(Rig& rig, const std::string& id) {
    const api::CallResult r = rig.call("job.status", json{{"id", id}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    return r.result;
}

// An operator job over the fake backend, as Studio's Render panel submits one.
std::string submitLocalFake(Rig& rig, const std::shared_ptr<api::JobTable>& table, bool held, double seconds = 1.0) {
    const std::string id = table->create("studio.render", "sequence", json::object(), "");
    api::RenderRequest q;
    q.jobId = id;
    q.startSeconds = 0.0;
    q.endSeconds = seconds;
    q.fps = 10.0;
    q.outputDir = rig.root / ("local-" + id);
    api::LocalJobSubmission sub;
    sub.table = table;
    sub.jobId = id;
    sub.held = held;
    sub.heldPhase = "queued: Run queue starts it";
    FakeStats* stats = &rig.stats;
    sub.prepare = [stats, q]() -> Result<std::unique_ptr<api::GpuRenderJob>> {
        ++stats->created;
        return std::unique_ptr<api::GpuRenderJob>(std::make_unique<FakeJob>(*stats, q, "local"));
    };
    REQUIRE_FALSE(rig.host->submitLocal(std::move(sub)).has_value());
    return id;
}

void stepUntilFinished(Rig& rig, const api::JobTable& table, const std::string& id, int limit = 1000) {
    for (int i = 0; i < limit; ++i) {
        const auto r = table.get(id);
        REQUIRE(r.has_value());
        if (api::jobFinished(r->state)) {
            return;
        }
        (void)rig.host->stepJobs();
    }
    FAIL("job " << id << " did not finish");
}

} // namespace

TEST_CASE("show state (ADR-2176): an audience output, a share or performance mode is a show; the transport playing and "
          "live input are not",
          "[api][show][adr2176]") {
    CHECK_FALSE(api::showStateFor({}).active);
    CHECK(api::showStateFor({}).reasons.empty());
    // The owner plays the transport all the time while editing, and live input stays plugged in: neither is a show.
    CHECK_FALSE(api::showStateFor({.transportPlaying = true}).active);
    CHECK_FALSE(api::showStateFor({.liveInput = true}).active);
    CHECK_FALSE(api::showStateFor({.transportPlaying = true, .liveInput = true, .hasAudio = true,
                                   .durationSeconds = 100.0})
                    .active);
    CHECK(api::showStateFor({.transportPlaying = true, .liveInput = true}).reasons.empty());
    const auto only = [](api::ShowFacts f, api::ShowReason r) {
        const api::ShowState s = api::showStateFor(f);
        CHECK(s.active);
        REQUIRE(s.reasons.size() == 1);
        CHECK(s.reasons[0] == r);
    };
    only({.outputsOpen = 2}, api::ShowReason::Output);
    only({.shareOpen = true}, api::ShowReason::Share);
    // Paused with a projector open is a show (the parked clock still moves the world).
    const api::ShowState both = api::showStateFor({.outputsOpen = 1, .shareOpen = true, .transportPlaying = true});
    CHECK(both.reasonsText() == "output, share");
    CHECK(both.reasonsJson() == json::array({"output", "share"}));
    // The end is known only for a show whose transport plays a file to its end.
    const api::ShowFacts file{.outputsOpen = 1, .transportPlaying = true, .hasAudio = true, .durationSeconds = 100.0,
                              .positionSeconds = 40.0};
    REQUIRE(api::showStateFor(file).remainingSeconds.has_value());
    CHECK(*api::showStateFor(file).remainingSeconds == 60.0);
    api::ShowFacts noShow = file;
    noShow.outputsOpen = 0;
    CHECK_FALSE(api::showStateFor(noShow).remainingSeconds.has_value());
    api::ShowFacts looping = file;
    looping.looping = true;
    CHECK_FALSE(api::showStateFor(looping).remainingSeconds.has_value());
    api::ShowFacts live = file;
    live.liveInput = true;
    CHECK_FALSE(api::showStateFor(live).remainingSeconds.has_value());
    api::ShowFacts paused = file;
    paused.transportPlaying = false;
    CHECK(api::showStateFor(paused).active);
    CHECK_FALSE(api::showStateFor(paused).remainingSeconds.has_value());
}

TEST_CASE("show state (ADR-2176): performance mode is a show whatever is open, reported as `performance`",
          "[api][show][adr2176]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    host.queue().bindToCurrentThread();
    // Studio's provider with the transport playing and live input: not a show.
    host.setShowState([] { return api::showStateFor({.transportPlaying = true, .liveInput = true}); });
    CHECK_FALSE(host.performanceMode());
    CHECK_FALSE(host.showRunning());
    host.setPerformanceMode(true);
    CHECK(host.showRunning());
    CHECK(host.showState().reasonsJson() == json::array({"performance"}));
    // Beside an output, both are reported.
    host.setShowState([] { return api::showStateFor({.outputsOpen = 1}); });
    CHECK(host.showState().reasonsJson() == json::array({"output", "performance"}));
    host.setPerformanceMode(false);
    CHECK(host.showState().reasonsJson() == json::array({"output"}));
    // With no provider at all (an API host) the flag alone still makes the show.
    api::LocalHost bare(engine);
    bare.setPerformanceMode(true);
    CHECK(bare.showRunning());
    // session.info reports it.
    host.setShowState({});
    host.setPerformanceMode(true);
    api::SessionOptions so;
    so.client = api::ClientInfo{api::ClientKind::Test, "performance", "1"};
    auto session = api::Session::create(std::move(so), host);
    REQUIRE(session.has_value());
    const api::CallResult info = (*session)->call("session.info", json::object());
    REQUIRE(info.success);
    CHECK(info.result.at("show").at("active") == true);
    CHECK(info.result.at("show").at("reasons") == json::array({"performance"}));
    (*session)->close();
}

TEST_CASE("show: an API render is refused Busy with the reasons, and session.info reports the show",
          "[api][jobs][show][adr2167]") {
    Rig rig("show_refuse");
    ShowSwitch show;
    show.install(*rig.host);
    show.on = true;
    show.facts = api::ShowFacts{.outputsOpen = 1, .transportPlaying = true};
    for (const auto& [tool, args] :
         {std::pair{"render.capture", json{{"frame", 0}, {"path", "c.png"}}},
          std::pair{"render.start", json{{"path", "renders/s"}, {"range", "0:1"}, {"output", "png"}}}}) {
        const api::CallResult r = rig.call(tool, args);
        INFO(tool << " " << r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
        CHECK(r.error->details.at("field") == "show");
        CHECK(r.error->details.at("reasons") == json::array({"output"})); // the transport playing is not a reason (ADR-2176)
    }
    CHECK(rig.stats.created == 0); // refused before any snapshot load or GPU work
    CHECK(rig.call("job.list").result.at("jobs").empty());
    const json info = rig.call("session.info").result;
    CHECK(info.at("show").at("active") == true);
    CHECK(info.at("show").at("reasons") == json::array({"output"}));
    CHECK(info.at("show").at("gpuLock").is_object());
    // When the show stops the same call succeeds.
    show.on = false;
    const json done = rig.wait(rig.start(json{{"range", "0:0.5"}, {"fps", 10}, {"output", "png"}, {"path", "renders/s"}}));
    CHECK(done.at("state") == "succeeded");
    CHECK(rig.call("session.info").result.at("show").at("active") == false);
}

TEST_CASE("show: a job queued before the show stays queued, a running one pauses between frames, both resume",
          "[api][jobs][show][adr2167]") {
    // The reference: the same render, uninterrupted.
    std::string reference;
    {
        Rig plain("show_reference");
        reference = plain.wait(plain.start(json{{"range", "0:1"}, {"fps", 10}, {"output", "png"}, {"path", "r"}}))
                        .at("result")
                        .at("sequenceHash");
    }
    Rig rig("show_hold");
    ShowSwitch show;
    show.install(*rig.host);
    const std::string running = rig.start(json{{"range", "0:1"}, {"fps", 10}, {"output", "png"}, {"path", "r"}});
    const std::string queued = rig.start(json{{"range", "0:0.5"}, {"fps", 10}, {"output", "png"}, {"path", "q"}});
    for (int i = 0; i < 4; ++i) { // start the first and render three of its ten frames
        (void)rig.host->stepJobs();
    }
    REQUIRE(recordOf(rig, running).at("state") == "running");
    const auto framesBefore = recordOf(rig, running).at("framesDone").get<std::uint64_t>();
    REQUIRE(framesBefore > 0);
    REQUIRE(framesBefore < 10);
    show.on = true;
    CHECK_FALSE(rig.host->jobInLoop());
    for (int i = 0; i < 20; ++i) {
        (void)rig.host->stepJobs();
    }
    const json paused = recordOf(rig, running);
    CHECK(paused.at("framesDone").get<std::uint64_t>() == framesBefore); // not one more frame during the show
    CHECK(paused.at("phase").get<std::string>().rfind("paused: show active (output)", 0) == 0);
    const json held = recordOf(rig, queued);
    CHECK(held.at("state") == "queued");
    CHECK(held.at("phase").get<std::string>().rfind("held: show active (output)", 0) == 0);
    CHECK(rig.stats.started == 1); // the second never started
    CHECK(rig.host->jobStats().pausedForShow);
    show.on = false;
    CHECK(rig.host->jobInLoop());
    const json first = rig.wait(running);
    const json second = rig.wait(queued);
    CHECK(first.at("state") == "succeeded");
    CHECK(second.at("state") == "succeeded");
    CHECK(first.at("result").at("sequenceHash") == reference); // pausing changed nothing in the output
}

TEST_CASE("show lock: the show takes the machine lock without waiting and releases it when it stops",
          "[api][jobs][show][gpulock][adr2167]") {
    Rig rig("show_lock");
    ShowSwitch show;
    show.install(*rig.host);
    rig.host->updateShow();
    CHECK_FALSE(fs::exists(rig.lockDir)); // no show, no lock
    show.on = true;
    const api::ShowLockState& s = rig.host->updateShow();
    CHECK(s.showActive);
    CHECK(s.held);
    CHECK_FALSE(s.contended);
    REQUIRE(fs::is_directory(rig.lockDir));
    CHECK(api::readLockPid(rig.lockDir) == static_cast<long>(::getpid()));
    CHECK(readHolderFile(rig.lockDir) == "avgen-studio-show");
    CHECK(s.attempts == 1);
    // Held: later frames do not touch the lock again.
    for (int i = 0; i < 10; ++i) {
        rig.host->updateShow();
    }
    CHECK(rig.host->updateShow().attempts == 1);
    show.on = false;
    rig.host->updateShow();
    CHECK_FALSE(fs::exists(rig.lockDir));
}

TEST_CASE("show lock: another process's lock never stalls the show; the contention is reported and the lock taken "
          "when it frees",
          "[api][jobs][show][gpulock][adr2167][needs-lock]") {
    Rig rig("show_contended", true, [](api::EngineHostOptions& o) { o.showLockRetrySeconds = 0.0; });
    ShowSwitch show;
    show.install(*rig.host);
    Child agent;
    scriptStyleLock(rig.lockDir, agent.pid, "an-agent");
    show.on = true;
    const auto t0 = std::chrono::steady_clock::now();
    const api::ShowLockState s = rig.host->updateShow();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms < 50.0); // one tryAcquire: no wait, whatever the lock's timeout says
    CHECK(s.showActive);
    CHECK_FALSE(s.held);
    CHECK(s.contended);
    CHECK(s.holderPid == agent.pid);
    CHECK(s.holder == "an-agent");
    CHECK(api::readLockPid(rig.lockDir) == static_cast<long>(agent.pid)); // the agent's lock is untouched
    const json info = rig.call("session.info").result.at("show").at("gpuLock");
    CHECK(info.at("contended") == true);
    CHECK(info.at("holder").at("pid") == agent.pid);
    CHECK(info.at("holder").at("name") == "an-agent");
    // The agent ends (its process dies): the next frame's retry takes the lock.
    agent.kill();
    const api::ShowLockState after = rig.host->updateShow();
    CHECK(after.held);
    CHECK_FALSE(after.contended);
    CHECK(api::readLockPid(rig.lockDir) == static_cast<long>(::getpid()));
    show.on = false;
    rig.host->updateShow();
    CHECK_FALSE(fs::exists(rig.lockDir));
}

TEST_CASE("show lock: a job that ends during the show leaves the show's lock; the show hands a paused job's lock back",
          "[api][jobs][show][gpulock][adr2167]") {
    Rig rig("show_lock_jobs");
    ShowSwitch show;
    show.install(*rig.host);
    const std::string id = rig.start(json{{"range", "0:1"}, {"fps", 10}, {"output", "png"}, {"path", "r"}});
    (void)rig.host->stepJobs();
    (void)rig.host->stepJobs();
    REQUIRE(recordOf(rig, id).at("state") == "running");
    REQUIRE(fs::is_directory(rig.lockDir)); // the job's
    // The show starts with the job paused: the lock is the show's now, under the show's name.
    show.on = true;
    REQUIRE(rig.host->updateShow().held);
    CHECK(readHolderFile(rig.lockDir) == "avgen-studio-show");
    // The operator cancels the paused job during the show: the lock stays the show's.
    REQUIRE(rig.call("job.cancel", json{{"id", id}}).success);
    (void)rig.host->stepJobs();
    CHECK(recordOf(rig, id).at("state") == "cancelled");
    CHECK(fs::is_directory(rig.lockDir));
    CHECK(api::readLockPid(rig.lockDir) == static_cast<long>(::getpid()));
    show.on = false;
    rig.host->updateShow();
    CHECK_FALSE(fs::exists(rig.lockDir));

    // A show that starts and ends while a job is paused hands the lock back to the job, which keeps it to its end.
    const std::string next = rig.start(json{{"range", "0:1"}, {"fps", 10}, {"output", "png"}, {"path", "r2"}});
    (void)rig.host->stepJobs();
    (void)rig.host->stepJobs();
    show.on = true;
    rig.host->updateShow();
    (void)rig.host->stepJobs();
    show.on = false;
    rig.host->updateShow();
    REQUIRE(fs::is_directory(rig.lockDir));
    CHECK(readHolderFile(rig.lockDir) != "avgen-studio-show");
    CHECK(rig.wait(next).at("state") == "succeeded");
    CHECK_FALSE(fs::exists(rig.lockDir));
}

TEST_CASE("operatorJobInLoop: only the operator's own jobs suspend the viewport", "[api][jobs][adr2165][adr364]") {
    Rig rig("operator_in_loop");
    CHECK_FALSE(rig.host->operatorJobInLoop());
    // An API job (an agent's render, Create's review set) is in the loop, but it is not the operator's.
    const std::string api = rig.start(json{{"range", "0:0.2"}, {"fps", 10}, {"output", "png"}, {"path", "o0"}});
    CHECK(rig.host->jobInLoop());
    CHECK_FALSE(rig.host->operatorJobInLoop());
    // A held operator job waits for Run queue: not in the loop yet.
    auto table = std::make_shared<api::JobTable>();
    const std::string held = submitLocalFake(rig, table, /*held=*/true);
    CHECK_FALSE(rig.host->operatorJobInLoop());
    CHECK(rig.wait(api).at("state") == "succeeded");
    CHECK_FALSE(rig.host->jobInLoop());
    CHECK_FALSE(rig.host->operatorJobInLoop());
    // Released, it is.
    REQUIRE(rig.host->releaseJob(*table, held));
    CHECK(rig.host->jobInLoop());
    CHECK(rig.host->operatorJobInLoop());
    stepUntilFinished(rig, *table, held);
    CHECK_FALSE(rig.host->operatorJobInLoop());
}

TEST_CASE("operator jobs: held queue entries wait for release, do not count against the API's capacity, and cancel "
          "one by one",
          "[api][jobs][adr2165]") {
    Rig rig("local_jobs");
    auto table = std::make_shared<api::JobTable>();
    const std::string a = submitLocalFake(rig, table, /*held=*/true);
    const std::string b = submitLocalFake(rig, table, /*held=*/true);
    const std::string c = submitLocalFake(rig, table, /*held=*/true);
    for (int i = 0; i < 5; ++i) {
        (void)rig.host->stepJobs();
    }
    CHECK(rig.stats.created == 0); // nothing loads before Run queue
    CHECK(table->get(a)->phase == "queued: Run queue starts it");
    CHECK(rig.host->jobStats().held == 3);
    CHECK_FALSE(rig.host->jobInLoop());
    // The API still has its four places.
    std::vector<std::string> api;
    for (int i = 0; i < 4; ++i) {
        api.push_back(rig.start(json{{"range", "0:0.2"}, {"fps", 10}, {"output", "png"}, {"path", fmt::format("p{}", i)}}));
    }
    const api::CallResult fifth = rig.call("render.start", json{{"range", "0:0.2"}, {"fps", 10}, {"output", "png"},
                                                                {"path", "p5"}});
    REQUIRE_FALSE(fifth.success);
    CHECK(fifth.error->details.at("field") == "queue");
    for (const auto& id : api) {
        CHECK(rig.wait(id).at("state") == "succeeded");
    }
    CHECK(table->get(a)->state == api::JobState::Queued); // still held after the API jobs ran
    // Run queue, one at a time; a cancelled entry never starts.
    REQUIRE(rig.host->cancelJob(*table, b));
    REQUIRE(rig.host->releaseJob(*table, a));
    CHECK_FALSE(rig.host->releaseJob(*table, a)); // released already
    stepUntilFinished(rig, *table, a);
    CHECK(table->get(a)->state == api::JobState::Succeeded);
    (void)rig.host->stepJobs();
    CHECK(table->get(b)->state == api::JobState::Cancelled);
    CHECK(table->get(c)->state == api::JobState::Queued);
    REQUIRE(rig.host->releaseJob(*table, c));
    stepUntilFinished(rig, *table, c);
    CHECK(table->get(c)->state == api::JobState::Succeeded);
    // An operator job's record carries the hashes; its files are its RenderJob's to name.
    CHECK(table->get(c)->result.at("frameHashes").size() == 10);
    CHECK(table->get(c)->outputs.empty());
}

TEST_CASE("show: the profiler starts no child process while a show runs", "[api][jobs][show][adr2167]") {
    Rig rig("show_profile");
    ShowSwitch show;
    show.install(*rig.host);
    int started = 0;
    rig.host->local().setProfileHook([&](app::Engine&, const ai::ProfileRequest&)
                                         -> Result<std::shared_ptr<ai::DeferredResult>> {
        ++started;
        return fail("the test's profiler does not run");
    });
    api::SessionOptions so;
    so.client = api::ClientInfo{api::ClientKind::Test, "profile", "1"};
    so.permissions.subprocess = true;
    so.permissions.readRoots = {rig.root};
    so.permissions.writeRoots = {rig.root};
    auto session = api::Session::create(std::move(so), *rig.host);
    REQUIRE(session.has_value());
    REQUIRE((*session)->call("project.create", json{{"path", "prof/prof.json"}, {"scene", "empty"}}).success);
    show.on = true;
    for (const char* tool : {"performance.profile_scene", "performance.optimize_scene"}) {
        const api::CallResult r = (*session)->call(tool, json::object());
        INFO(tool << " " << r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
        CHECK(r.error->details.at("field") == "show");
    }
    CHECK(started == 0);
    show.on = false;
    const api::CallResult r = (*session)->call("performance.profile_scene", json::object());
    CHECK(started == 1); // reached the hook (which refuses), so the show was the only thing in the way
    CHECK(r.error->code != ai::ToolErrorCode::Busy);
    (*session)->close();
}

namespace {

// A finished profile with a record as long as a real scene's.
class FinishedProfile final : public ai::DeferredResult {
public:
    FinishedProfile(json record, json* settled) : record_(std::move(record)), settled_(settled) {}
    [[nodiscard]] bool done() const override { return true; }
    [[nodiscard]] std::string phase() const override { return "profiling"; }
    [[nodiscard]] Result<json> take() override { return record_; }
    void cancel() override {}
    void settle(app::Engine&, const json& value) override { *settled_ = value; }

private:
    json record_;
    json* settled_;
};

json longProfile() {
    json gpu = json::array();
    json candidates = json::array();
    json entities = json::array();
    for (int c = 0; c < 12; ++c) {
        json labels = json::array();
        for (int l = 0; l < 6; ++l) {
            labels.push_back({{"label", fmt::format("pass{}_{}", c, l)}, {"medianMs", 0.1 * c + 0.01 * l}});
        }
        gpu.push_back({{"category", fmt::format("category{}", c)}, {"medianMs", 1.0 * c}, {"labels", labels}});
        candidates.push_back({{"id", c}, {"title", std::string(200, 't')}, {"suggestion", std::string(400, 's')},
                              {"lever", fmt::format("lever{}", c)}, {"estimatedSavingMs", {{"low", 0.1}, {"high", 0.2}}},
                              {"risk", "low"}, {"verified", false}});
    }
    for (int e = 0; e < 200; ++e) {
        entities.push_back({{"name", fmt::format("entity{}", e)}, {"distance", 10.0}, {"importance", "normal"}});
    }
    return json{{"schema", "avgen.liveprofile/1"},
                {"status", "below target"},
                {"headroom", false},
                {"summary", "below target (12 candidate(s))"},
                {"conditions", {{"mode", "headless"}, {"targetFps", 60.0}, {"budgetMs", 16.67},
                                {"output", {{"width", 1920}, {"height", 1080}}}}},
                {"frame", {{"basis", "max(GPU span, CPU work)"},
                           {"frameMs", {{"mean", 22.5}, {"p50", 22.0}, {"p95", 30.0}, {"max", 48.0}}},
                           {"budget", {{"frames", 300}, {"overBudget", 290}, {"percentUnder", 3.3}}}}},
                {"criticalPath", {{"verdict", "GPU"}, {"explanation", "the GPU is the longest stage"}}},
                {"worstFrames", json::array({{{"atSeconds", 1.5}, {"frameMs", 48.0}}})},
                {"gpu", gpu},
                {"candidates", candidates},
                {"entities", entities},
                {"optimization", {{"reached", true}, {"chosen", {"lever1"}}, {"lowRisk", {"lever2"}}}}};
}

} // namespace

// The record of a big scene, past what one reply carries, with the parts an agent decides from.
TEST_CASE("The profiler's answer says where the time goes and whether Studio shared the GPU", "[api][jobs][profile]") {
    json record = longProfile();
    record["frame"]["gpuMs"] = {{"mean", 24.0}, {"p50", 21.6}, {"p95", 41.0}, {"max", 60.0}};
    record["frame"]["budget"]["budgetMs"] = 33.3;
    record["contended"] = "Studio was drawing at the same time, so slow frames may come from sharing the GPU.";
    json cpu = json::array();
    for (int c = 0; c < 40; ++c) {
        cpu.push_back({{"name", fmt::format("stage{}", c)}, {"medianMs", c == 7 ? json(nullptr) : json(0.1 * c)},
                       {"basis", "measured"}, {"covers", std::string(300, 'c')}});
    }
    record["cpu"] = cpu;
    for (int c = 12; c < 60; ++c) {
        record["gpu"].push_back({{"category", fmt::format("category{}", c)}, {"medianMs", 0.001}});
    }
    record["resources"] = {{"filler", std::string(40000, 'r')}};
    REQUIRE(record.dump().size() > 50000);

    const json out = ai::summariseProfile(record);
    INFO(out.dump(1));
    CHECK(out.dump().size() < api::kMcpAnswerBudgetChars / 2);
    CHECK(out.at("status") == "below target");
    CHECK(out.at("conditions").at("targetFps") == 60.0);
    CHECK(out.at("conditions").at("budgetMs") == 16.67);
    CHECK(out.at("gpuMs").at("median") == 21.6);
    CHECK(out.at("gpuMs").at("p95") == 41.0);
    CHECK(out.at("percentUnderBudget") == 3.3);
    CHECK(out.at("slowFrames").at("count") == 290);
    CHECK(out.at("slowFrames").at("of") == 300);
    CHECK(out.at("note") == "Studio was drawing at the same time, so slow frames may come from sharing the GPU.");
    REQUIRE(out.at("gpuByCategory").size() <= 12);
    CHECK(out.at("gpuByCategory").at(0) == json{{"category", "category11"}, {"ms", 11.0}});
    REQUIRE(out.at("cpuByStage").size() == 6);
    CHECK(out.at("cpuByStage").at(0) == json{{"stage", "stage39"}, {"ms", 0.1 * 39}});
    CHECK(out.at("candidates").size() > 0);
}

TEST_CASE("The profiler's answer is short enough to be read, and the whole record is in a file",
          "[api][jobs][profile]") {
    Rig rig("short_profile");
    const json full = longProfile();
    REQUIRE(full.dump().size() > api::kMcpAnswerBudgetChars);
    json settled;
    rig.host->local().setProfileHook([&](app::Engine&, const ai::ProfileRequest&)
                                         -> Result<std::shared_ptr<ai::DeferredResult>> {
        return std::make_shared<FinishedProfile>(full, &settled);
    });
    api::SessionOptions so;
    so.client = api::ClientInfo{api::ClientKind::Test, "profile", "1"};
    so.permissions.subprocess = true;
    so.permissions.readRoots = {rig.root};
    so.permissions.writeRoots = {rig.root};
    auto session = api::Session::create(std::move(so), *rig.host);
    REQUIRE(session.has_value());
    REQUIRE((*session)->call("project.create", json{{"path", "prof/prof.json"}, {"scene", "empty"}}).success);
    for (const char* tool : {"performance.profile_scene", "performance.optimize_scene"}) {
        api::CallArtifacts artifacts;
        const api::CallResult r = (*session)->call(tool, json::object(), {}, &artifacts);
        INFO(tool << " " << r.toWire().dump());
        REQUIRE(r.success);
        REQUIRE(artifacts.deferredResult);
        const Result<json> answer = artifacts.deferredResult->take();
        REQUIRE(answer.has_value());
        INFO(answer->dump(1).substr(0, 4000));
        CHECK(answer->dump().size() < 8000);
        CHECK(answer->at("status") == "below target");
        CHECK(answer->at("verdict") == "GPU");
        CHECK(answer->at("frameMs").at("average") == 22.5);
        CHECK(answer->at("frameMs").at("worst") == 48.0);
        CHECK(answer->at("passes").at(0).at("pass") == "pass11_5");
        CHECK(answer->at("optimization").at("chosen") == json::array({"lever1"}));
        const fs::path record = answer->at("record").get<std::string>();
        REQUIRE(fs::is_regular_file(record));
        std::ifstream in(record);
        CHECK(json::parse(in) == full);
        // What the answer means for the project is still decided from the whole record.
        artifacts.deferredResult->settle(rig.host->engine(), *answer);
        CHECK(settled == full);
    }
    (*session)->close();
}

TEST_CASE("engine host over a borrowed engine leaves its clock and live control alone", "[api][jobs][adr2165]") {
    app::Engine engine(app::EngineMode::Offline);
    const app::TimePolicy before = engine.timePolicy();
    api::EngineHost host(engine, api::EngineHostOptions{});
    CHECK(&host.engine() == &engine);
    CHECK(engine.timePolicy() == before);
    CHECK(host.offeredTimePolicies() == std::vector<app::TimePolicy>{before});
    CHECK_FALSE(host.canRender());
    CHECK_FALSE(host.showRunning());
}

// ---- API level 3, phase B (ADR-2161, ADR-2163) --------------------------------------------------------------------

TEST_CASE("job ids are unique beyond the session and the process; another session's id is NOT_FOUND",
          "[api][jobs][api3][adr2161]") {
    Rig rig("ids");
    const std::string id = rig.start(json{{"range", "0:0.125"}, {"fps", 8}, {"output", "png"}, {"path", "a"}});
    const std::string uid = rig.session->uid();
    CHECK(id == uid + "/job-1");
    CHECK(uid.starts_with("s-"));
    CHECK(uid.find(std::to_string(::getpid())) != std::string::npos);
    CHECK(rig.call("session.info").result.at("uid") == uid);
    (void)rig.wait(id);
    api::SessionOptions so;
    so.client = api::ClientInfo{api::ClientKind::Test, "second", "1"};
    so.permissions.readRoots = {rig.root};
    so.permissions.writeRoots = {rig.root};
    auto second = api::Session::create(std::move(so), *rig.host);
    REQUIRE(second.has_value());
    CHECK((*second)->uid() != uid);
    const api::CallResult other = (*second)->call("job.status", json{{"id", id}});
    REQUIRE(other.error.has_value());
    CHECK(other.error->code == ai::ToolErrorCode::NotFound);
    CHECK(other.error->recovery.find("output.list") != std::string::npos);
    (*second)->close();
}

TEST_CASE("output.list reads the manifests on the caller's thread, and a show's frames never pay for the scene's hash",
          "[api][jobs][adr3362]") {
    Rig rig("list_offhost");
    const std::string first = rig.start(json{{"range", "0:0.2"}, {"fps", 8}, {"output", "png"}, {"path", "renders/a"}});
    REQUIRE(rig.wait(first).at("state") == "succeeded");
    // Many large manifests, as a project worked on for weeks has.
    json m = json::parse(std::ifstream(rig.root / "proj" / "renders" / "a" / "avgen-render.json"));
    for (int i = 0; i < 3000; ++i) {
        m["padding"].push_back(fmt::format("frame {} of a long film, with the hash of its picture", i));
    }
    for (int i = 0; i < 300; ++i) {
        const fs::path dir = rig.root / "proj" / "renders" / fmt::format("many{}", i);
        fs::create_directories(dir);
        std::ofstream(dir / "avgen-render.json") << m.dump();
    }
    struct Timed {
        api::CallResult result;
        double wholeMs = 0.0;
        double hostMs = 0.0; // what the host thread spent running this call's bodies
    };
    const auto ms = [](auto from, auto to) { return std::chrono::duration<double, std::milli>(to - from).count(); };
    // The call as Studio's panels and an agent make it: from another thread, while the host thread pumps.
    const auto list = [&] {
        Timed t;
        std::atomic<bool> done{false};
        const auto start = std::chrono::steady_clock::now();
        std::thread caller([&] {
            t.result = rig.session->call("output.list", json{{"limit", 1000}});
            t.wholeMs = ms(start, std::chrono::steady_clock::now());
            done = true;
        });
        while (!done) {
            const auto before = std::chrono::steady_clock::now();
            if (rig.host->queue().pump() > 0) {
                t.hostMs += ms(before, std::chrono::steady_clock::now());
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        caller.join();
        return t;
    };
    const Timed quiet = list();
    INFO("whole " << quiet.wholeMs << " ms, host thread " << quiet.hostMs << " ms");
    REQUIRE(quiet.result.success);
    REQUIRE(quiet.result.result.at("outputs").size() == 301);
    CHECK(quiet.result.result.at("outputs")[0].at("current") == true);
    CHECK(quiet.hostMs < 0.25 * quiet.wholeMs);

    // A show with nothing edited: the answer worked out before it still holds.
    rig.host->local().setPerformanceMode(true);
    const Timed show = list();
    REQUIRE(show.result.success);
    CHECK(show.result.result.at("outputs")[0].at("current") == true);
    // A value moved during the show: whether a render is current is not worked out until the show ends.
    REQUIRE(rig.call("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 0.5}}).success);
    const Timed moved = list();
    REQUIRE(moved.result.success);
    CHECK(moved.result.result.at("outputs")[0].at("current").is_null());
    rig.host->local().setPerformanceMode(false);
    // The show is over: worked out again. That value is not in the scene's document; the background is.
    CHECK(list().result.result.at("outputs")[0].at("current") == true);
    REQUIRE(rig.call("document.patch", json{{"document", "scene"},
                                            {"patch", json::array({{{"op", "replace"},
                                                                    {"path", "/environment/background"},
                                                                    {"value", {1.0, 0.0, 0.0}}}})}})
                .success);
    CHECK(list().result.result.at("outputs")[0].at("current") == false);
    // One caller on the host thread itself (a one-shot client) gets the same answer.
    CHECK(rig.call("output.list", json{{"limit", 1000}}).result.at("outputs").size() == 301);
}

TEST_CASE("a reviewer's capture is a new picture in its own folder, and never joins the person's results",
          "[api][jobs][reviewer][adr3371][security]") {
    Rig rig("reviewer_capture", true, {}, api::ClientKind::StudioAgent);
    const fs::path project = rig.root / "proj";
    fs::create_directories(project / "assets");
    std::ofstream(project / "assets" / "rock.png") << "the rock's texture";
    const auto capture = [&](const char* role, const std::string& path) {
        api::CallOptions o;
        o.actor = api::Actor{role, ""};
        const api::CallResult r = rig.session->call("render.capture", json{{"time", 0.0}, {"path", path}}, o);
        if (r.success) {
            REQUIRE(rig.wait(*r.job).at("state") == "succeeded");
        }
        return r;
    };
    // Its own folder, a new name.
    REQUIRE(capture("reviewer", "renders/visual-review/one.png").success);
    REQUIRE(fs::exists(project / "renders" / "visual-review" / "one.png"));
    const auto refused = [&](const std::string& path, const char* recovery = "renders/visual-review/") {
        const api::CallResult r = capture("reviewer", path);
        INFO(path);
        CHECK_FALSE(r.success);
        REQUIRE(r.error);
        CHECK(r.error->code == ai::ToolErrorCode::PermissionDenied);
        CHECK(r.error->recovery.find(recovery) != std::string::npos);
    };
    refused("renders/visual-review/one.png"); // already there
    refused("assets/rock.png");
    refused("renders/new.png");
    refused("renders/visual-review/../new.png");
    refused("renders/visual-review-2/new.png");
    refused("renders/visual-review/new.exr");
    fs::create_directory_symlink(project / "assets", project / "renders" / "visual-review" / "link");
    refused("renders/visual-review/link/rock.png", "replace the link"); // refused for everyone, before the reviewer's rule
    refused("renders/visual-review/link/new.png", "replace the link");
    std::string kept;
    std::getline(std::ifstream(project / "assets" / "rock.png") >> std::ws, kept);
    CHECK(kept == "the rock's texture");
    // Another agent's capture goes where it always could.
    REQUIRE(capture("art", "renders/art.png").success);
    REQUIRE(capture("avgen", "renders/shown.png").success);
    // The results: what the others made, not what the reviewer looked at -- unless its folder is named.
    const json listed = rig.call("output.list").result.at("outputs");
    REQUIRE(listed.size() == 2);
    for (const json& o : listed) {
        CHECK(o.at("manifest").get<std::string>().find("visual-review") == std::string::npos);
    }
    CHECK(rig.call("output.list", json{{"under", "renders/visual-review"}}).result.at("outputs").size() == 1);
}

TEST_CASE("a render says what it rendered: revisions, document hashes, the transaction and its fate",
          "[api][jobs][api3][adr2163]") {
    Rig rig("provenance");
    REQUIRE(rig.call("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 0.5}}).success);
    const json state = rig.call("project.get_state").result;
    const json sceneDoc = rig.call("document.get", json{{"document", "scene"}}).result;
    const api::CallResult capture = rig.call("render.capture", json{{"frame", 1}, {"fps", 8}, {"path", "c.png"}});
    REQUIRE(capture.success);
    const json p = capture.result.at("provenance");
    CHECK(p.at("project").at("revision") == state.at("revisions").at("project"));
    CHECK(p.at("documents").at("scene") == sceneDoc.at("hash"));
    CHECK(p.at("engine") == api::version().toJson());
    CHECK(p.at("session").at("uid") == rig.session->uid());
    CHECK(p.at("render").at("tier") == "offline");
    CHECK(p.at("render").at("tierSource") == "project");
    CHECK(p.at("transaction").is_null());
    CHECK_FALSE(capture.result.contains("snapshot"));
    const json done = rig.wait(*capture.job);
    CHECK(done.at("provenance") == p);
    CHECK_FALSE(done.at("result").contains("snapshot"));

    // Inside a transaction: the job is the transaction's, and a rollback says the state it rendered is gone.
    const std::string txn = rig.call("transaction.begin").result.at("id").get<std::string>();
    api::CallOptions in;
    in.transaction = txn;
    REQUIRE(rig.session->call("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}}, in).success);
    const api::CallResult inside =
        rig.session->call("render.capture", json{{"frame", 1}, {"fps", 8}, {"path", "d.png"}}, in);
    INFO(inside.toWire().dump());
    REQUIRE(inside.success);
    CHECK(inside.result.at("provenance").at("transaction").at("id") == txn);
    CHECK(inside.result.at("provenance").at("transaction").at("state") == "open");
    CHECK(inside.result.at("provenance").at("documents").at("project") != p.at("documents").at("project"));
    (void)rig.wait(*inside.job);
    const api::CallResult rolled = rig.call("transaction.rollback", json{{"id", txn}});
    REQUIRE(rolled.success);
    CHECK(rolled.result.at("affected").at("jobs") == json::array({*inside.job}));
    CHECK(rig.call("job.status", json{{"id", *inside.job}}).result.at("provenance").at("transaction").at("state") ==
          "rolled-back");
}

TEST_CASE("every output has an avgen-render manifest, and output.list finds it from a fresh session",
          "[api][jobs][api3][adr2163]") {
    Rig rig("manifest");
    const std::string seq = rig.start(json{{"range", "0:0.5"}, {"fps", 8}, {"output", "png"}, {"path", "renders/seq"}});
    const json seqDone = rig.wait(seq);
    REQUIRE(seqDone.at("state") == "succeeded");
    const fs::path folder = rig.root / "proj" / "renders" / "seq";
    const fs::path seqManifest = folder / "avgen-render.json";
    REQUIRE(fs::exists(seqManifest));
    std::ifstream in(seqManifest);
    const json m = json::parse(in);
    CHECK(m.at("format") == "avgen-render");
    CHECK(m.at("version") == 1);
    CHECK(m.at("id") == seq);
    CHECK(m.at("provenance") == seqDone.at("provenance"));
    REQUIRE(m.at("outputs").size() == 4);
    for (const json& o : m.at("outputs")) {
        const auto sha = sha256File(folder / o.at("path").get<std::string>());
        REQUIRE(sha);
        CHECK(o.at("sha256") == *sha);
    }
    const api::CallResult capture = rig.call("render.capture", json{{"frame", 1}, {"fps", 8}, {"path", "still.png"}});
    REQUIRE(capture.success);
    REQUIRE(rig.wait(*capture.job).at("state") == "succeeded");
    CHECK(fs::exists(rig.root / "proj" / "still.png.avgen-render.json"));

    // A fresh session, with no jobs in its table, finds both, newest first.
    api::SessionOptions so;
    so.client = api::ClientInfo{api::ClientKind::Test, "later", "1"};
    so.permissions.readRoots = {rig.root};
    so.permissions.writeRoots = {rig.root};
    auto later = api::Session::create(std::move(so), *rig.host);
    REQUIRE(later.has_value());
    const api::CallResult listed = (*later)->call("output.list", json{{"under", (rig.root / "proj").string()}});
    INFO(listed.toWire().dump());
    REQUIRE(listed.success);
    const json outputs = listed.result.at("outputs");
    REQUIRE(outputs.size() == 2);
    CHECK(outputs[0].at("job") == *capture.job);
    CHECK(outputs[1].at("job") == seq);
    CHECK(outputs[0].at("current") == true); // the session's scene is still the one rendered
    // A changed scene is no longer current; an edited file no longer matches.
    REQUIRE((*later)->call("document.patch", json{{"document", "scene"},
                                                   {"patch", json::array({{{"op", "replace"},
                                                                           {"path", "/environment/background"},
                                                                           {"value", {1.0, 0.0, 0.0}}}})}})
                .success);
    std::ofstream(folder / "frame_000002.png") << "edited";
    const json verified =
        (*later)->call("output.list", json{{"under", (rig.root / "proj").string()}, {"job", seq}, {"verify", true}})
            .result.at("outputs");
    REQUIRE(verified.size() == 1);
    CHECK(verified[0].at("current") == false);
    int mismatches = 0;
    for (const json& f : verified[0].at("files")) {
        mismatches += f.at("matches").get<bool>() ? 0 : 1;
    }
    CHECK(mismatches == 1);
    const api::CallResult outside = (*later)->call("output.list", json{{"under", "/private/var"}});
    REQUIRE(outside.error.has_value());
    CHECK(outside.error->code == ai::ToolErrorCode::PermissionDenied);
    (*later)->close();
}

// ---- ADR-3448: Final, or a Preview and why ------------------------------------------------------------------------

TEST_CASE("a render says Final or Preview and why, in its answer, its record and output.list", "[api][jobs][verdict]") {
    Rig rig("verdict");
    rig.stats.missing = {"mist"};
    // Nothing skipped: Final, known when it is asked for.
    auto r = rig.call("render.capture", json{{"time", 2.0}, {"history", "seek"}, {"path", "full.png"}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("final") == true);
    json done = rig.wait(*r.job);
    CHECK(done.at("result").at("final") == true);
    CHECK(done.at("result").at("previewReasons").empty());
    CHECK(done.at("result").at("fullRender").is_null());

    // A quick one: not known until the job has seen the scene, then a Preview that names what is missing.
    r = rig.call("render.capture", json{{"time", 2.0}, {"history", "seek"}, {"preRoll", false}, {"path", "quick.png"}});
    REQUIRE(r.success);
    CHECK(r.result.at("final").is_null());
    const api::CallResult waited = rig.call("job.wait", json{{"id", *r.job}, {"timeoutMs", 10000}});
    REQUIRE(waited.success);
    CHECK(waited.result.at("result").at("final") == false);
    CHECK(waited.result.at("result").at("previewReasons") == json::array({"mist not fully formed"}));
    CHECK(waited.summary.find("Preview: mist not fully formed. Before you show it to the person, render it in full: render.capture") !=
          std::string::npos);
    const json manifest = json::parse(std::ifstream(rig.root / "proj" / "quick.png.avgen-render.json"));
    CHECK(manifest.at("preRoll") == "skipped");
    CHECK(manifest.at("missing") == json::array({"mist"}));
    CHECK(manifest.at("provenance").at("render").at("projectTier") == "offline");
    CHECK(manifest.at("provenance").at("render").at("projectSize").contains("width"));

    // A quality below the project's, and a small picture: said when it is asked for.
    r = rig.call("render.start", json{{"range", "0:0.2"}, {"fps", 10}, {"output", "video"}, {"path", "low.mp4"},
                                      {"tier", "realtime"}, {"width", 160}, {"height", 90}});
    REQUIRE(r.success);
    CHECK(r.result.at("previewReasons") == json::array({"lower quality", "small picture"}));
    done = rig.wait(*r.job);
    CHECK(done.at("result").at("final") == false);

    const json listed = rig.call("output.list").result.at("outputs");
    REQUIRE(listed.size() == 3);
    std::map<std::string, json> by;
    for (const json& o : listed) {
        by[fs::path(o.at("manifest").get<std::string>()).filename().string()] = o;
    }
    CHECK(by.at("full.png.avgen-render.json").at("final") == true);
    CHECK(by.at("quick.png.avgen-render.json").at("previewReasons") == json::array({"mist not fully formed"}));
    CHECK(by.at("low.mp4.avgen-render.json").at("final") == false);

    // What the person approved was a Preview: recorded, and said.
    r = rig.call("project.approve", json{{"thing", "the mist"}, {"words", "love it"}, {"picture", "quick.png"}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("note").get<std::string>().starts_with("Preview: mist not fully formed"));
    r = rig.call("project.approve", json{{"thing", "the dome"}, {"words", "love it"}, {"picture", "full.png"}});
    REQUIRE(r.success);
    CHECK_FALSE(r.result.contains("note"));
}

TEST_CASE("sameAs renders the moment and view of an earlier render in full", "[api][jobs][verdict]") {
    Rig rig("same_as");
    rig.stats.missing = {"mist"};
    const json pose{{"eye", {1.0, 2.0, 3.0}}, {"aim", {0.0, 1.0, 0.0}}, {"fovDegrees", 40.0}};
    auto r = rig.call("render.capture", json{{"time", 2.5}, {"history", "seek"}, {"preRoll", false}, {"tier", "preview"},
                                             {"width", 160}, {"height", 90}, {"camera", pose}, {"path", "renders/quick.png"}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    const json full = rig.wait(*r.job).at("result").at("fullRender");
    REQUIRE(full.is_object());
    r = rig.call(full.at("tool"), full.at("arguments")); // the call the Preview named, as it stands
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(rig.wait(*r.job).at("result").at("final") == true);
    CHECK(rig.stats.last.startSeconds == 2.5);
    CHECK(rig.stats.last.history == api::RenderHistory::Seek);
    CHECK(rig.stats.last.preRoll);
    CHECK(rig.stats.last.tier.empty());
    CHECK(rig.stats.last.width == 1920);
    CHECK(rig.stats.last.height == 1080);
    REQUIRE(rig.stats.last.camera.kind == app::RenderCamera::Kind::Pose);
    CHECK(rig.stats.last.camera.eye[2] == 3.0f);
    CHECK(fs::exists(rig.root / "proj" / "renders" / "quick-full.png"));

    // A moment of a clip whose camera moves: where the camera was then.
    const json move{{"move", {{"type", "path"}, {"interpolation", "linear"},
                              {"keys", json::array({{{"time", 0.0}, {"eye", {0.0, 1.0, 10.0}}, {"aim", {0.0, 1.0, 0.0}}},
                                                    {{"time", 2.0}, {"eye", {4.0, 1.0, 10.0}}, {"aim", {0.0, 1.0, 0.0}}}})}}}};
    r = rig.call("render.start", json{{"range", "3:5"}, {"fps", 10}, {"output", "video"}, {"path", "clip.mp4"}, {"tier", "realtime"},
                                      {"history", "seek"}, {"camera", move}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    const json again = rig.wait(*r.job).at("result").at("fullRender");
    r = rig.call("render.capture", json{{"sameAs", "clip.mp4"}, {"time", 4.0}, {"path", "moment.png"}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    (void)rig.wait(*r.job);
    CHECK(rig.stats.last.startSeconds == 4.0);
    REQUIRE(rig.stats.last.camera.kind == app::RenderCamera::Kind::Pose);
    CHECK(std::abs(rig.stats.last.camera.eye[0] - 2.0f) < 1e-3f);
    // The whole clip keeps its move.
    r = rig.call(again.at("tool"), again.at("arguments"));
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(rig.wait(*r.job).at("result").at("final") == true);
    CHECK(rig.stats.last.camera.kind == app::RenderCamera::Kind::Move);
    CHECK(rig.stats.last.startSeconds == 3.0);
    CHECK(rig.stats.last.endSeconds == 5.0);

    // Another shape keeps its shape, at the project's size or more.
    r = rig.call("render.capture", json{{"time", 1.0}, {"width", 100}, {"height", 100}, {"path", "square.png"}});
    REQUIRE(r.success);
    (void)rig.wait(*r.job);
    r = rig.call("render.capture", json{{"sameAs", "square.png"}, {"path", "square-full.png"}});
    REQUIRE(r.success);
    CHECK(rig.wait(*r.job).at("result").at("final") == true);
    CHECK(rig.stats.last.width == rig.stats.last.height);

    // A file with no record is refused by name.
    std::ofstream(rig.root / "proj" / "found.png") << "x";
    r = rig.call("render.capture", json{{"sameAs", "found.png"}, {"path", "z.png"}});
    REQUIRE(r.error);
    CHECK(r.error->code == ai::ToolErrorCode::NotFound);
}

// ---- ADR-2206 (the Session half): camera and view on render.capture / render.start -------------------------------

TEST_CASE("render.capture and render.start name their camera and view; a Draft result is never a final",
          "[api][jobs][adr2206]") {
    Rig rig("camera_view");
    // the defaults: the film's camera, the Full view, a final
    auto r = rig.call("render.capture", json{{"frame", 0}, {"path", "a.png"}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("view") == "full");
    CHECK(r.result.at("final") == true);
    CHECK(r.result.at("camera").at("source") == "shot");
    CHECK_FALSE(r.result.at("provenance").at("render").contains("final")); // the record keeps facts, not the answer
    json done = rig.wait(*r.job);
    REQUIRE(done.at("state") == "succeeded");
    CHECK(done.at("result").at("view").at("mode") == "full");
    CHECK(done.at("result").at("final") == true);
    CHECK(rig.stats.last.view == rendering::ViewMode::Full);
    CHECK(rig.stats.last.camera.film());

    // Draft through a pose: carried to the backend, and the result says it is not a final
    r = rig.call("render.capture", json{{"frame", 0},
                                        {"path", "b.png"},
                                        {"view", "draft"},
                                        {"camera", {{"eye", {1.0, 2.0, 3.0}}, {"aim", {0.0, 1.0, 0.0}}, {"fovDegrees", 40.0}}}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("view") == "draft");
    CHECK(r.result.at("final") == false);
    CHECK(r.result.at("camera").at("source") == "pose");
    CHECK(r.result.at("camera").at("pose").at("eye") == json::array({1.0, 2.0, 3.0}));
    done = rig.wait(*r.job);
    REQUIRE(done.at("state") == "succeeded");
    CHECK(done.at("result").at("view").at("mode") == "draft");
    CHECK(done.at("result").at("final") == false);
    CHECK(rig.stats.last.view == rendering::ViewMode::Draft);
    REQUIRE(rig.stats.last.camera.kind == app::RenderCamera::Kind::Pose);
    CHECK(rig.stats.last.camera.eye[2] == 3.0f);
    CHECK(rig.stats.last.camera.fovDegrees == 40.0f);

    // a sequence takes them too
    const std::string seq = rig.start(json{{"range", "0:0.2"}, {"fps", 10}, {"output", "png"}, {"path", "renders/d"},
                                           {"view", "draft"}});
    done = rig.wait(seq);
    CHECK(done.at("result").at("final") == false);

    CHECK(done.at("result").at("previewReasons") == json::array({"Draft view"}));

    // "viewport" on a host with no viewport: refused, nothing queued
    const int created = rig.stats.created;
    r = rig.call("render.capture", json{{"frame", 0}, {"path", "c.png"}, {"camera", "viewport"}});
    CHECK_FALSE(r.success);
    REQUIRE(r.error);
    CHECK(r.error->code == ai::ToolErrorCode::Unavailable);
    CHECK(r.error->details.at("field") == "camera");
    // a name in a project with no authored cameras: refused at once
    r = rig.call("render.capture", json{{"frame", 0}, {"path", "c.png"}, {"camera", {{"name", "Nope"}}}});
    CHECK_FALSE(r.success);
    REQUIRE(r.error);
    CHECK(r.error->code == ai::ToolErrorCode::NotFound);
    for (int i = 0; i < 4; ++i) {
        (void)rig.host->stepJobs();
    }
    CHECK(rig.stats.created == created);
}

// ---- ADR-2770: a camera move that belongs to one render ------------------------------------------------------------

TEST_CASE("a render with a camera move leaves the project byte-identical and clean, and records the move",
          "[api][jobs][adr2770]") {
    Rig rig("camera_move");
    app::Engine& engine = rig.host->engine();
    // An unsaved change first, so "clean" is not what a fresh project is: dirty must stay exactly as it was.
    REQUIRE(rig.call("parameter.set", json{{"path", "camera/fov"}, {"value", 47.0}}).success);
    const std::string documentBefore = ai::SnapshotStore::captureDocument(engine).dump();
    const json infoBefore = rig.call("session.info").result.at("revisions");

    const json move{{"type", "orbit"}, {"pivot", {0.0, 4.2, 0.0}}, {"distance", 12.0}, {"height", 2.0}, {"laps", 1}};
    const api::CallResult started = rig.call("render.start", json{{"range", "0:20"},
                                                                    {"fps", 1},
                                                                    {"output", "png"},
                                                                    {"path", "renders/tree_orbit_20s"},
                                                                    {"camera", {{"move", move}}}});
    INFO(started.toWire().dump());
    REQUIRE(started.success);
    CHECK(started.result.at("camera").at("source") == "move");
    const json normalised = started.result.at("camera").at("move");
    CHECK(normalised.at("type") == "orbit");
    CHECK(normalised.at("degrees") == 360.0);
    CHECK(normalised.at("pivot") == json::array({0.0, 4.2, 0.0})); // as typed, not as a float widened
    CHECK(normalised.at("direction") == "counterclockwise");
    const json done = rig.wait(*started.job);
    REQUIRE(done.at("state") == "succeeded");

    // the backend was handed the move; the render's own engine applies it
    REQUIRE(rig.stats.last.camera.kind == app::RenderCamera::Kind::Move);
    CHECK(rig.stats.last.cameraSource == "move");
    CHECK(rig.stats.last.camera.move.distance == 12.0f);
    CHECK(rig.stats.last.camera.move.sweepDegrees == 360.0f);

    // the session's project: byte-identical, and nothing became unsaved or newer
    CHECK(ai::SnapshotStore::captureDocument(engine).dump() == documentBefore);
    CHECK(rig.call("session.info").result.at("revisions") == infoBefore);
    CHECK(done.at("result").at("camera") == started.result.at("camera"));

    // provenance round-trips: the manifest beside the output carries a move that parses back to the one rendered, and
    // submitting that very request again renders the same move
    std::ifstream in(rig.root / "proj" / "renders" / "tree_orbit_20s" / "avgen-render.json");
    const json manifest = json::parse(in);
    CHECK(manifest.at("request").at("camera") == started.result.at("camera"));
    CHECK(manifest.at("provenance").at("render").at("camera") == started.result.at("camera"));
    const auto parsed = scene::cameraMoveFromJson(manifest.at("request").at("camera").at("move"));
    REQUIRE(parsed.has_value());
    CHECK(*parsed == rig.stats.last.camera.move);
    const api::CallResult again = rig.call("render.capture", json{{"frame", 5},
                                                                    {"fps", 1},
                                                                    {"path", "again.png"},
                                                                    {"camera", {{"move", manifest.at("request").at("camera").at("move")}}}});
    REQUIRE(again.success);
    REQUIRE(rig.wait(*again.job).at("state") == "succeeded");
    CHECK(rig.stats.last.camera.move == *parsed);

    // a path move, and a refused one that queues nothing
    const json path{{"type", "path"},
                    {"interpolation", "linear"},
                    {"keys", json::array({{{"time", 0.0}, {"eye", {0, 2, 10}}, {"aim", {0, 1, 0}}},
                                          {{"time", 2.0}, {"eye", {6, 2, 6}}, {"aim", {0, 1, 0}}, {"fovDegrees", 35}}})}};
    const api::CallResult p = rig.call("render.capture", json{{"frame", 0}, {"path", "p.png"}, {"camera", {{"move", path}}}});
    INFO(p.toWire().dump());
    REQUIRE(p.success);
    CHECK(p.result.at("camera").at("move").at("keys").size() == 2);
    REQUIRE(rig.wait(*p.job).at("state") == "succeeded");
    const int created = rig.stats.created;
    const api::CallResult bad = rig.call("render.capture", json{{"frame", 0},
                                                                  {"path", "bad.png"},
                                                                  {"camera", {{"move", {{"type", "orbit"}, {"pivot", {0, 0, 0}}, {"distance", 5}, {"degrees", 90}, {"laps", 1}}}}}});
    CHECK_FALSE(bad.success);
    REQUIRE(bad.error);
    CHECK(bad.error->code == ai::ToolErrorCode::InvalidArguments);
    CHECK(bad.error->details.at("field") == "camera.move");
    for (int i = 0; i < 4; ++i) {
        (void)rig.host->stepJobs();
    }
    CHECK(rig.stats.created == created);
    CHECK(ai::SnapshotStore::captureDocument(engine).dump() == documentBefore);
}

// ---- ADR-2341: renderer "hybrid" through the API -------------------------------------------------------------------

namespace {

// Steps the host (this thread is the host's) until `done` says so about the job's record, or about 5 s pass.
json stepUntil(Rig& rig, const std::string& id, const std::function<bool(const json&)>& done) {
    json record;
    for (int i = 0; i < 250; ++i) {
        (void)rig.host->stepJobs();
        record = rig.call("job.status", json{{"id", id}}).result;
        if (done(record)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    return record;
}

bool tracing(const json& r) { return r.at("trace").is_object() && r.at("trace").value("active", false); }

} // namespace

TEST_CASE("hybrid jobs: the machine lock is held for the whole job, the CPU trace included",
          "[api][jobs][gpulock][adr2341]") {
    Rig rig("hybrid_lock");
    rig.stats.traceHold = true;
    const std::string id = rig.start(json{{"range", "0:0.5"}, {"fps", 4}, {"output", "png"}, {"path", "h"},
                                          {"renderer", "hybrid"}, {"pathtrace", {{"samples", 8}}}});
    const json traced = stepUntil(rig, id, tracing);
    INFO(traced.dump());
    REQUIRE(tracing(traced));
    CHECK(traced.at("state") == "running");
    CHECK(traced.at("phase") == "tracing frame 1 of 2: rendering, 3 of 8 samples");
    CHECK(traced.at("progress").get<double>() == 3.0 / 8.0 / 2.0); // a traced frame counts by its samples
    CHECK(traced.at("trace").at("stage") == "rendering");
    CHECK(traced.at("trace").at("frame") == 0);
    CHECK(traced.at("trace").at("samplesTotal") == 8);
    CHECK(traced.at("waitingForLock") == false);
    // The lock is the job's throughout: nothing else's GPU job or timing run starts beside the CPU trace.
    CHECK(api::readLockPid(rig.lockDir) == static_cast<long>(::getpid()));
    CHECK(rig.host->jobStats().lockHeld);
    CHECK(rig.host->jobStats().tracing);
    for (int i = 0; i < 5; ++i) { // the host keeps polling a held trace; the job never lets the lock go
        (void)rig.host->stepJobs();
        CHECK(api::readLockPid(rig.lockDir) == static_cast<long>(::getpid()));
    }
    rig.stats.traceHold = false;
    const json done = rig.wait(id);
    INFO(done.dump());
    CHECK(done.at("state") == "succeeded");
    CHECK(done.at("trace").at("active") == false);
    CHECK(done.at("request").at("renderer") == "hybrid");
    CHECK(done.at("request").at("pathtrace").at("samples") == 8);
    CHECK(done.at("provenance").at("render").at("renderer") == "hybrid");
    CHECK(done.at("result").at("renderer") == "hybrid");
    CHECK(done.at("result").at("trace").at("framesTraced") == 2);
    CHECK_FALSE(done.at("result").at("lock").contains("releasedForTrace"));
    CHECK(done.at("result").at("lock").at("waited") == false);
    CHECK_FALSE(fs::exists(rig.lockDir)); // released at the end, as every job's
}

TEST_CASE("hybrid jobs: a cancel during a trace ends the job and releases the lock at once", "[api][jobs][adr2341]") {
    Rig rig("hybrid_cancel");
    rig.stats.traceHold = true;
    const std::string id = rig.start(json{{"range", "0:1"}, {"fps", 4}, {"output", "png"}, {"path", "c"},
                                          {"renderer", "hybrid"}});
    REQUIRE(tracing(stepUntil(rig, id, tracing)));
    REQUIRE(fs::exists(rig.lockDir));
    REQUIRE(rig.call("job.cancel", json{{"id", id}}).success);
    (void)rig.host->stepJobs(); // one step: the trace stops and the job finishes
    const json done = recordOf(rig, id);
    INFO(done.dump());
    CHECK(done.at("state") == "cancelled");
    CHECK(done.at("outputs").empty());
    CHECK(done.at("trace").at("active") == false);
    CHECK_FALSE(fs::exists(rig.lockDir));
    CHECK_FALSE(rig.host->jobStats().lockHeld);
}

TEST_CASE("hybrid jobs: a show stops a running trace at its next check and the frame is traced again after it",
          "[api][jobs][show][adr2341][adr2167]") {
    Rig rig("hybrid_show");
    ShowSwitch show;
    show.install(*rig.host);
    rig.stats.traceHold = true;
    const std::string id = rig.start(json{{"range", "0:0.25"}, {"fps", 4}, {"output", "png"}, {"path", "s"},
                                          {"renderer", "hybrid"}});
    REQUIRE(tracing(stepUntil(rig, id, tracing)));
    show.on = true;
    for (int i = 0; i < 5; ++i) {
        (void)rig.host->stepJobs();
    }
    const json paused = recordOf(rig, id);
    INFO(paused.dump());
    CHECK(paused.at("phase").get<std::string>().rfind("paused: show active (output)", 0) == 0);
    CHECK(paused.at("framesDone") == 0);
    CHECK_FALSE(rig.host->jobStats().tracing); // the show does not run beside a CPU trace
    CHECK(rig.host->jobStats().pausedForShow);
    show.on = false;
    const json again = stepUntil(rig, id, tracing); // the same frame, traced again from its start
    INFO(again.dump());
    REQUIRE(tracing(again));
    CHECK(again.at("trace").at("frame") == 0);
    rig.stats.traceHold = false;
    const json done = rig.wait(id);
    INFO(done.dump());
    CHECK(done.at("state") == "succeeded");
    CHECK(done.at("result").at("trace").at("interruptions") == 1);
    CHECK(done.at("result").at("trace").at("framesTraced") == 1);
}

TEST_CASE("hybrid jobs: a model drawn plain is named in the result, its warnings and the file beside the output",
          "[api][jobs][surface-shader]") {
    Rig rig("hybrid_plain");
    const json args{{"range", "0:0.25"}, {"fps", 4}, {"output", "png"}, {"path", "p"}, {"renderer", "hybrid"}};
    json done = rig.wait(rig.start(args));
    CHECK(done.at("result").at("warnings").empty()); // none worn, none named
    rig.stats.drawnPlain = {"shell/body (skin)", "stone (rock)"};
    done = rig.wait(rig.start(args));
    INFO(done.dump());
    REQUIRE(done.at("state") == "succeeded");
    CHECK(done.at("result").at("trace").at("drawnPlain") == json(rig.stats.drawnPlain));
    REQUIRE(done.at("result").at("warnings").size() == 1);
    const std::string warning = done.at("result").at("warnings").at(0);
    CHECK(warning.find("shell/body (skin), stone (rock)") != std::string::npos);
    CHECK(warning.find("surface shader") != std::string::npos);
    bool beside = false;
    for (const auto& f : fs::recursive_directory_iterator(rig.root / "proj")) {
        if (f.path().extension() == ".json" && f.path().filename().string().find("avgen-render") != std::string::npos) {
            std::ifstream in(f.path());
            const json manifest = json::parse(in);
            beside = beside || manifest.at("warnings").dump().find("stone (rock)") != std::string::npos;
        }
    }
    CHECK(beside);
}

TEST_CASE("hybrid jobs: renderer and pathtrace arguments -- the project's block, the request's on top, validated",
          "[api][jobs][adr2341]") {
    Rig rig("hybrid_args");
    const auto refused = [&](const json& extra) {
        json args{{"range", "0:0.25"}, {"fps", 4}, {"output", "png"}, {"path", "a"}};
        args.update(extra);
        return rig.call("render.start", args);
    };
    // A raster job takes no trace settings; the tracer alone is not a job renderer; an unknown renderer is refused.
    api::CallResult r = refused(json{{"pathtrace", {{"samples", 8}}}});
    REQUIRE_FALSE(r.success);
    CHECK(r.error->code == ai::ToolErrorCode::InvalidArguments);
    r = refused(json{{"renderer", "pathtrace"}});
    REQUIRE_FALSE(r.success);
    CHECK(r.error->code == ai::ToolErrorCode::Unsupported);
    r = refused(json{{"renderer", "cycles"}});
    REQUIRE_FALSE(r.success);
    CHECK(r.error->code == ai::ToolErrorCode::InvalidArguments);
    r = refused(json{{"renderer", "hybrid"}, {"pathtrace", {{"samples", 0}}}});
    REQUIRE_FALSE(r.success);
    CHECK((r.error->code == ai::ToolErrorCode::OutOfRange || r.error->code == ai::ToolErrorCode::InvalidArguments));
    r = refused(json{{"renderer", "hybrid"}, {"pathtrace", {{"bounces", 65}}}});
    REQUIRE_FALSE(r.success);
    // ADR-2340: traced-opaque mode is refused in the Draft view (ADR-2206's `view`), at submit.
    r = refused(json{{"renderer", "hybrid"}, {"view", "draft"}});
    REQUIRE_FALSE(r.success);
    CHECK(r.error->code == ai::ToolErrorCode::InvalidArguments);
    CHECK(r.error->details.at("field") == "view");
    if (!pathtrace::denoiseAvailable()) {
        r = refused(json{{"renderer", "hybrid"}, {"pathtrace", {{"denoise", true}}}});
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Unavailable);
    }
    CHECK(rig.call("job.list").result.at("jobs").empty()); // a refusal leaves no record

    // The defaults are the project's "pathtrace" block (ADR-366); the request's keys go on top of it.
    const json defaults = api::traceSettingsJson(app::PathTraceSettings{}, false);
    r = rig.call("render.start", json{{"range", "0:0.25"}, {"fps", 4}, {"output", "png"}, {"path", "b"},
                                      {"renderer", "hybrid"}, {"pathtrace", {{"samples", 6}, {"threads", 2}}}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("renderer") == "hybrid");
    const json trace = r.result.at("pathtrace");
    CHECK(trace.at("samples") == 6);
    CHECK(trace.at("threads") == 2);
    CHECK(trace.at("bounces") == defaults.at("bounces"));
    CHECK(trace.at("seed") == defaults.at("seed"));
    // ADR-2490: a block that does not name denoise gives a hybrid that denoises when the build can.
    CHECK(trace.at("denoise") == pathtrace::denoiseAvailable());
    // A request's written `denoise: false` keeps the hybrid raw.
    r = rig.call("render.start", json{{"range", "0:0.25"}, {"fps", 4}, {"output", "png"}, {"path", "b2"},
                                      {"renderer", "hybrid"},
                                      {"pathtrace", {{"samples", 2}, {"threads", 2}, {"denoise", false}}}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("pathtrace").at("denoise") == false);
    // A raster job says so, with no trace settings.
    r = rig.call("render.start", json{{"range", "0:0.25"}, {"fps", 4}, {"output", "png"}, {"path", "c"}});
    REQUIRE(r.success);
    CHECK(r.result.at("renderer") == "raster");
    CHECK(r.result.at("pathtrace").is_null());
    CHECK(rig.wait(*r.job).at("trace").is_null());
}

TEST_CASE("hybrid jobs: capability.list and render.renderers publish one renderer table", "[api][adr2341]") {
    Rig rig("renderers", false);
    const api::CallResult caps = rig.call("capability.list");
    REQUIRE(caps.success);
    CHECK(caps.result.at("renderers") == api::rendererList());
    std::vector<std::string> ids;
    for (const json& r : caps.result.at("renderers")) {
        ids.push_back(r.at("id"));
        CHECK(r.at("supported") == true);
    }
    CHECK(ids == std::vector<std::string>{"raster", "pathtrace", "hybrid"});
    CHECK(caps.result.at("renderers").at(1).at("jobs") == false);
    CHECK(caps.result.at("renderers").at(2).at("denoise").at("available") == pathtrace::denoiseAvailable());

    const api::CallResult listed = rig.call("render.renderers");
    INFO(listed.toWire().dump());
    REQUIRE(listed.success);
    const json renderers = listed.result.at("renderers");
    REQUIRE(renderers.size() == 3);
    const json hybrid = renderers.at(2);
    CHECK(hybrid.at("id") == "hybrid");
    CHECK(hybrid.at("argument") == "pathtrace");
    // ADR-2490: the hybrid's defaults give the denoise it will use; the pure trace's stay the authored (off) one.
    CHECK(hybrid.at("defaults") == api::traceSettingsJson(app::PathTraceSettings{}, pathtrace::denoiseAvailable()));
    CHECK(renderers.at(1).at("defaults").at("denoise") == false);
    const json samples = hybrid.at("settings").at("properties").at("samples");
    CHECK(samples.at("minimum") == 1);
    CHECK(samples.at("maximum") == 65536);
    CHECK(hybrid.at("settings").at("properties").at("bounces").at("maximum") == 64);
}

TEST_CASE("hybrid jobs: coverage rows carry their finding codes; render.coverage answers for this project, CPU only",
          "[api][adr2341]") {
    pathtrace::CapabilityReport report;
    report.note("meshes", pathtrace::Support::Full, "traced", 3);
    report.note("fog", pathtrace::Support::Degraded, "approximated", 1);
    report.note("particles", pathtrace::Support::Unsupported, "not traced", 2);
    report.note("water", pathtrace::Support::Composited, "the raster draws it", 1);
    report.caveat("no caustics");
    const json c = api::traceCoverageJson(report);
    REQUIRE(c.at("rows").size() == 4);
    CHECK(c.at("rows").at(0).at("code").is_null());
    CHECK(c.at("rows").at(1).at("code") == "trace.degraded");
    CHECK(c.at("rows").at(2).at("code") == "trace.unsupported");
    CHECK(c.at("rows").at(3).at("code") == "trace.composited");
    CHECK(c.at("caveats") == json::array({"no caustics"}));
    REQUIRE(c.at("findings").size() == 4); // the three that are not full, and the caveat
    CHECK(c.at("findings").at(0).at("severity") == "warning");
    CHECK(c.at("findings").at(2).at("severity") == "info");
    CHECK(c.at("findings").at(3).at("code") == "trace.caveat");
    CHECK(c.at("findings").at(3).at("feature").is_null());

    Rig rig("coverage", false); // no GPU half: coverage needs none
    const api::CallResult r = rig.call("render.coverage", json{{"time", 0.5}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("renderer") == "hybrid");
    CHECK(r.result.at("time").get<double>() == 0.5);
    CHECK(r.result.at("rows").is_array());
    CHECK_FALSE(r.result.at("caveats").empty()); // the tracer's own, true of every trace
    for (const json& f : r.result.at("findings")) {
        const std::string code = f.at("code");
        CHECK(code.rfind("trace.", 0) == 0);
    }
    CHECK(r.result.at("cached") == false);
    const api::CallResult raster = rig.call("render.coverage", json{{"renderer", "raster"}});
    REQUIRE_FALSE(raster.success);
    CHECK(raster.error->code == ai::ToolErrorCode::InvalidArguments);

    // The same frame of the unchanged project again: a lookup. An edit (a new revision) evaluates afresh.
    const api::CallResult again = rig.call("render.coverage", json{{"time", 0.5}});
    REQUIRE(again.success);
    CHECK(again.result.at("cached") == true);
    CHECK(again.result.at("rows") == r.result.at("rows"));
    REQUIRE(rig.call("parameter.set", json{{"path", "camera/fov"}, {"value", 70.0}}).success);
    const api::CallResult edited = rig.call("render.coverage", json{{"time", 0.5}});
    REQUIRE(edited.success);
    CHECK(edited.result.at("cached") == false);

    // A private project load competes with a show: refused BUSY, for every client kind.
    ShowSwitch show;
    show.install(*rig.host);
    show.on = true;
    const api::CallResult during = rig.call("render.coverage", json{{"time", 0.5}});
    REQUIRE_FALSE(during.success);
    CHECK(during.error->code == ai::ToolErrorCode::Busy);
    show.on = false;
    CHECK(rig.call("render.coverage", json{{"time", 0.5}}).success);
}

TEST_CASE("A capture asked for a width alone keeps the project's aspect", "[api][render][preview-size]") {
    using json = nlohmann::json;
    CHECK(api::requestedSize(json::object(), 1920, 1080) == std::pair<std::uint32_t, std::uint32_t>{1920, 1080});
    CHECK(api::requestedSize(json{{"width", 1280}}, 1920, 1080) == std::pair<std::uint32_t, std::uint32_t>{1280, 720});
    CHECK(api::requestedSize(json{{"width", 1280}}, 1080, 1080) == std::pair<std::uint32_t, std::uint32_t>{1280, 1280});
    CHECK(api::requestedSize(json{{"height", 720}}, 1920, 1080) == std::pair<std::uint32_t, std::uint32_t>{1280, 720});
    CHECK(api::requestedSize(json{{"width", 640}, {"height", 640}}, 1920, 1080) ==
          std::pair<std::uint32_t, std::uint32_t>{640, 640});
    CHECK(api::requestedSize(json{{"width", 1}}, 1920, 1080).second == 1); // never zero
}

// The capture-freeze fix: Studio's host loads an API job's snapshot on a worker thread and polls it, so the frame loop
// that steps the jobs never runs the load; what the load logs still reaches the job's record, and a job cancelled while
// it loads is dropped at once, its worker left to finish on its own.
TEST_CASE("engine host jobs: with prepareOnWorker the snapshot loads off the host thread, its warnings reach the record, "
          "and a cancel while it loads does not wait for it",
          "[api][jobs][capture-freeze]") {
    Rig rig("prepare-worker", true, [](api::EngineHostOptions& o) { o.prepareOnWorker = true; });
    rig.stats.hostThread = std::this_thread::get_id();
    rig.stats.createSleepMs = 300;
    rig.stats.createWarning = "capture-freeze: the snapshot's load warns";
    const std::string id = rig.start(json{{"range", "0:0.25"}, {"fps", 8}, {"width", 64}, {"height", 32},
                                          {"output", "png"}, {"path", "renders/w"}});
    // No step runs the load: each returns while the worker is busy.
    double worstMs = 0.0;
    int steps = 0;
    while (rig.stats.created == 0 || rig.session->jobs().get(id)->state == api::JobState::Preparing) {
        const auto t0 = std::chrono::steady_clock::now();
        (void)rig.host->stepJobs();
        worstMs = std::max(worstMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        ++steps;
        if (steps > 100000) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const json done = rig.wait(id);
    INFO(done.dump());
    CHECK(done.at("state") == "succeeded");
    CHECK(rig.stats.createdOnHost == 0);
    CHECK(rig.stats.createdElsewhere == 1);
    CHECK(worstMs < 250.0); // the load takes 300 ms; a step that ran it would take that long
    CHECK(steps > 5);
    CHECK(done.at("result").at("timing").at("loadSeconds").get<double>() >= 0.25);
    bool warned = false;
    for (const json& w : done.at("result").at("warnings")) {
        warned = warned || w.get<std::string>().find("the snapshot's load warns") != std::string::npos;
    }
    CHECK(warned);

    // A job cancelled while its snapshot loads: the cancel lands at the next step, which does not wait for the worker.
    rig.stats.createSleepMs = 1500;
    rig.stats.createWarning.clear();
    const std::string slow = rig.start(json{{"range", "0:0.25"}, {"fps", 8}, {"output", "png"}, {"path", "renders/c"}});
    (void)rig.host->stepJobs(); // the worker starts
    REQUIRE(rig.call("job.cancel", json{{"id", slow}}).success);
    const auto t0 = std::chrono::steady_clock::now();
    (void)rig.host->stepJobs();
    CHECK(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() < 500.0);
    CHECK(rig.session->jobs().get(slow)->state == api::JobState::Cancelled);
    // Without the option the load runs in the step, on the host thread (avgen serve, avgen call).
    Rig inline_("prepare-inline");
    inline_.stats.hostThread = std::this_thread::get_id();
    const std::string here = inline_.start(json{{"range", "0:0.25"}, {"fps", 8}, {"output", "png"}, {"path", "renders/i"}});
    CHECK(inline_.wait(here).at("state") == "succeeded");
    CHECK(inline_.stats.createdOnHost == 1);
    CHECK(inline_.stats.createdElsewhere == 0);
}

TEST_CASE("the whole-piece contact scan does not wait for the machine's GPU lock", "[api][jobs][gpulock][contact]") {
    Rig rig("contact_scan_no_lock");
    Child holder; // another process holds the lock for the whole test
    scriptStyleLock(rig.lockDir, holder.pid, "another-agent");
    // A render is asked for first and waits for that lock: the scan must not queue behind it.
    const std::string render =
        rig.start(json{{"range", "0:0.25"}, {"fps", 8}, {"width", 64}, {"height", 32}, {"output", "png"}, {"path", "renders/waits"}});
    for (int i = 0; i < 20; ++i) {
        rig.session->pump();
    }
    const auto began = std::chrono::steady_clock::now();
    api::CallResult asked = rig.call("contact.summary", json{{"end", 2.0}});
    INFO(asked.toWire().dump());
    REQUIRE(asked.success);
    if (asked.result.value("state", std::string{}) == "scanning") {
        const api::CallResult done = rig.call("job.wait", json{{"id", asked.result.at("job")}, {"timeoutMs", 20000}});
        INFO(done.toWire().dump());
        REQUIRE(done.success);
        CHECK(done.result.value("state", std::string{}) == "succeeded");
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    INFO("the scan answered after " << seconds << " s with the lock held elsewhere");
    CHECK(seconds < 15.0);
    CHECK(rig.call("contact.summary", json{{"end", 2.0}}).success);
    (void)rig.call("job.cancel", json{{"id", render}});
    holder.kill();
}

TEST_CASE("rehearsal.run: one at a time, and a show stops it and frees its copy (ADR-3360)", "[api][jobs][rehearsal]") {
    Rig rig("rehearsal_show", true, [](api::EngineHostOptions& o) { o.prepareOnWorker = true; });
    ShowSwitch show;
    show.install(*rig.host);
    rig.stats.createSleepMs = 400; // the load, still running when the show starts
    const api::CallResult first = rig.call("rehearsal.run", json{{"sweep", true}});
    INFO(first.toWire().dump());
    REQUIRE(first.success);
    REQUIRE(first.job.has_value());
    const api::CallResult second = rig.call("rehearsal.run", json{{"sweep", true}});
    CHECK_FALSE(second.success);
    CHECK(second.toWire().dump().find("already running") != std::string::npos);
    (void)rig.host->stepJobs();
    show.on = true;
    const auto began = std::chrono::steady_clock::now();
    (void)rig.host->stepJobs();
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::milliseconds(200)); // not waited for
    const json record = recordOf(rig, *first.job);
    CHECK(record.value("state", "") == "cancelled");
    // Still loading, so its copy still exists.
    show.on = false;
    CHECK_FALSE(rig.call("rehearsal.run", json{{"sweep", true}}).success);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    REQUIRE(rig.stats.last.stop != nullptr);
    CHECK(rig.stats.last.stop->load()); // the load under way was told
    (void)rig.host->stepJobs(); // the retired load is dropped
    rig.stats.last = {};
    const api::CallResult third = rig.call("rehearsal.run", json{{"sweep", true}});
    INFO(third.toWire().dump());
    CHECK(third.success);
}

TEST_CASE("rehearsal.run takes the ordinary playing with no notes, and a time budget (ADR-3360)",
          "[api][jobs][rehearsal]") {
    Rig rig("rehearsal_ordinary");
    rig.stats.last = {};
    const api::CallResult r = rig.call("rehearsal.run", json{{"phrase", "ordinary"}, {"maxSeconds", 120}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    REQUIRE(rig.wait(*r.job).value("state", "") == "succeeded");
    REQUIRE(rig.stats.last.rehearsal != nullptr);
    CHECK(rig.stats.last.rehearsal->value("phrase", "") == "ordinary");
    CHECK(rig.stats.last.rehearsal->value("maxSeconds", 0) == 120);
}

TEST_CASE("a job being prepared shows what it says it is doing (ADR-3360)", "[api][jobs][rehearsal]") {
    Rig rig("rehearsal_said", true, [](api::EngineHostOptions& o) { o.prepareOnWorker = true; });
    rig.stats.createSleepMs = 600;
    rig.stats.createSays = "playing: 3 of 24 notes";
    const api::CallResult r = rig.call("rehearsal.run", json{{"sweep", true}});
    REQUIRE(r.success);
    (void)rig.host->stepJobs();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    (void)rig.host->stepJobs();
    const json record = recordOf(rig, *r.job);
    INFO(record.dump());
    CHECK(record.value("phase", "") == "playing: 3 of 24 notes");
    CHECK(record.value("progress", 0.0) > 0.2);
    REQUIRE(rig.wait(*r.job).value("state", "") == "succeeded");
}

TEST_CASE("rehearsal.run takes a sound file from the project's folder only (ADR-3360)", "[api][jobs][rehearsal]") {
    Rig rig("rehearsal_sound");
    const auto file = [&](const std::string& at) {
        fs::create_directories((rig.root / at).parent_path());
        std::ofstream(rig.root / at) << "x";
    };
    file("proj/inside.wav");
    file("outside.wav"); // readable by the session, and not the project's
    file("proj/takes/one/audio.wav");
    const auto with = [&](const std::string& name) {
        rig.stats.last = {};
        const api::CallResult r = rig.call("rehearsal.run", json{{"sweep", true}, {"sound", {{"file", name}}}});
        if (r.success && r.job) {
            REQUIRE(rig.wait(*r.job).value("state", "") == "succeeded");
        }
        return r;
    };
    const api::CallResult inside = with("inside.wav");
    INFO(inside.toWire().dump());
    CHECK(inside.success);
    REQUIRE(rig.stats.last.rehearsal != nullptr);
    CHECK(fs::path(rig.stats.last.rehearsal->at("sound").at("file").get<std::string>()) ==
          fs::weakly_canonical(rig.root / "proj" / "inside.wav"));
    CHECK_FALSE(with("../outside.wav").success);
    CHECK_FALSE(with((rig.root / "outside.wav").string()).success);
    CHECK_FALSE(with("takes/one/audio.wav").success);
}

TEST_CASE("project.changes says a live project's keys are not rehearsed until they are (ADR-3360)",
          "[api][jobs][rehearsal]") {
    Rig rig("rehearsal_owed");
    const auto ok = [&](const std::string& tool, const json& args) {
        const api::CallResult r = rig.call(tool, args);
        INFO(tool << " " << r.toWire().dump());
        REQUIRE(r.success);
        return r.result;
    };
    const auto owed = [&] {
        const json r = ok("project.changes", json::object());
        return r.value("liveRehearsal", std::string{});
    };
    ok("project.set_live_mode", {{"live", true}});
    CHECK(owed().empty()); // no key is mapped: there is nothing to play
    ok("signal.create_source",
       {{"kind", "macro"}, {"name", "k"}, {"settings", {{"knobs", json::array({{{"name", "a"}, {"default", 0.0}}})}}}});
    ok("midi.add_mapping", {{"kind", "note"}, {"number", 60}, {"parameter", "macros/a"}});
    CHECK(owed().find("not been rehearsed") != std::string::npos);
    const auto rehearse = [&](int dead) {
        rig.stats.last = {}; // the fake keeps a request, and with it the job's token
        rig.stats.rehearsal = {{"keys", {{"dead", {{"count", dead}}}, {"weak", {{"count", 0}}}}}};
        const api::CallResult r = rig.call("rehearsal.run", json{{"sweep", true}});
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        REQUIRE(rig.wait(*r.job).value("state", "") == "succeeded");
    };
    rehearse(1);
    CHECK(owed().find("1 dead") != std::string::npos);
    rehearse(0);
    CHECK(owed().empty());
    const std::string txn = ok("transaction.begin", {{"label", "one more key"}}).value("id", "");
    api::CallOptions within;
    within.transaction = txn;
    const auto inTxn = [&](const std::string& tool, const json& args) {
        const api::CallResult r = rig.session->call(tool, args, within);
        INFO(tool << " " << r.toWire().dump());
        REQUIRE(r.success);
        return r.result;
    };
    inTxn("midi.add_mapping", {{"kind", "note"}, {"number", 61}, {"parameter", "macros/a"}});
    CHECK(inTxn("project.changes", json::object()).value("liveRehearsal", "").find("not been rehearsed") !=
          std::string::npos);
    inTxn("transaction.rollback", json{{"id", txn}});
    CHECK(owed().empty()); // undone: the rehearsal is of this scene again
}

TEST_CASE("a full render queue says what is running and what to wait for", "[api][jobs][queue]") {
    Rig rig("queue_full");
    std::vector<std::string> ids;
    for (int i = 0; i < 4; ++i) {
        ids.push_back(rig.start(json{{"range", "0:0.2"}, {"fps", 10}, {"output", "png"}, {"path", fmt::format("p{}", i)}}));
    }
    (void)rig.host->stepJobs();
    const api::CallResult fifth =
        rig.call("render.start", json{{"range", "0:0.2"}, {"fps", 10}, {"output", "png"}, {"path", "p5"}});
    REQUIRE_FALSE(fifth.success);
    INFO(fifth.toWire().dump());
    CHECK(fifth.error->message.find(ids[0]) != std::string::npos);
    CHECK(fifth.error->message.find("render.start") != std::string::npos);
    CHECK(fifth.error->recovery.find("job.wait") != std::string::npos);
    CHECK(fifth.error->recovery.find(ids[0]) != std::string::npos);
    CHECK(fifth.error->recovery.find("do not send it again") != std::string::npos);
    REQUIRE(fifth.error->details.at("jobs").size() == 4);
    CHECK(fifth.error->details.at("jobs").at(0).at("id") == ids[0]);
    CHECK(fifth.error->details.at("jobs").at(0).at("tool") == "render.start");
    for (const auto& id : ids) {
        CHECK(rig.wait(id).at("state") == "succeeded");
    }
}

// ---- ADR-3414: the open project is renamed while its renders wait

TEST_CASE("renders that wait go along when the project is renamed, and their records too", "[api][jobs][moved][adr3414]") {
    Rig rig("moved_jobs");
    const std::string sequence = rig.start(json{{"range", "0:0.25"}, {"fps", 8}, {"output", "png"}, {"path", "renders/a"}});
    const api::CallResult still = rig.call("render.capture", json{{"time", 0.0}, {"path", "renders/still.png"}});
    INFO(still.toWire().dump());
    REQUIRE(still.job.has_value());
    const fs::path old = rig.root / "proj";
    const fs::path first = rig.root / "first";
    const fs::path now = rig.root / "second";
    fs::rename(old, first);
    SECTION("before the project is followed") {
        rig.host->stepJobs();
        fs::rename(first, now); // and once more
    }
    SECTION("after it is followed") {
        fs::rename(first, now);
        const auto move = rig.host->engine().followRename();
        REQUIRE(move.has_value());
        rig.session->jobTable()->projectMoved(*move);
    }
    CHECK(rig.wait(sequence).at("state") == "succeeded");
    const json done = rig.wait(*still.job);
    CHECK(done.at("state") == "succeeded");
    CHECK(fs::exists(now / "renders" / "still.png"));
    CHECK_FALSE(fs::exists(old));
    CHECK_FALSE(fs::exists(first));
    if (const auto move = rig.host->engine().followRename()) {
        rig.session->jobTable()->projectMoved(*move);
    }
    json record = rig.call("job.status", json{{"id", *still.job}}).result;
    record.erase("provenance"); // what the project was when the job was sent, its path too
    INFO(record.dump());
    CHECK(record.dump().find(old.string() + "/") == std::string::npos);
    CHECK(record.at("outputs").at(0).at("path").get<std::string>() == (fs::canonical(now) / "renders" / "still.png").string());
}

TEST_CASE("Studio's own host finishes a still, a clip, an image sequence and an export of a package project",
          "[api][jobs][studio-host][package]") {
    // Set up as Application sets it up: a host over Studio's engine, the CPU half on a worker, and no pump of its own while it
    // compiles. `avgen serve`'s host owns its engine, so what works there says nothing about this one.
    const fs::path root = fs::canonical(freshDir("studio_host"));
    FakeStats stats;
    app::Engine engine(app::EngineMode::Offline);
    api::EngineHostOptions o;
    o.renderBackend = [&] { return std::make_unique<FakeBackend>(stats); };
    o.gpuLockPath = root / "lock" / "avgen-gpu.lock";
    fs::create_directories(root / "lock");
    o.sliceMs = 10.0;
    o.pumpWhileCompiling = false;
    o.prepareOnWorker = true;
    api::EngineHost host(engine, std::move(o));
    host.bindHostThread();
    api::SessionOptions so;
    so.client = api::ClientInfo{api::ClientKind::Test, "jobs", "1"};
    so.permissions.readRoots = {root};
    so.permissions.writeRoots = {root};
    auto session = api::Session::create(std::move(so), host);
    REQUIRE(session.has_value());
    REQUIRE((*session)->call("project.create", json{{"path", (root / "Tide.avgen").string()}, {"scene", "empty"}}).success);
    const fs::path project = root / "Tide.avgen";
    const auto finish = [&](const std::string& tool, const json& args) {
        const api::CallResult started = (*session)->call(tool, args);
        INFO(started.toWire().dump());
        REQUIRE(started.job.has_value());
        const api::CallResult done = (*session)->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 20000}});
        INFO(done.toWire().dump());
        REQUIRE(done.success);
        CHECK(done.result.at("state") == "succeeded");
        return done.result;
    };
    SECTION("a still") {
        const json done = finish("render.capture", json{{"time", 0.0}, {"path", "renders/still.png"}});
        CHECK(fs::exists(project / "renders" / "still.png"));
        CHECK(done.at("outputs").size() == 1);
    }
    SECTION("a clip") {
        const json done = finish("render.start", json{{"range", "0:0.5"}, {"fps", 8}, {"output", "video"}, {"path", "renders/clip.mp4"}});
        CHECK(fs::exists(project / "renders" / "clip.mp4"));
        CHECK(done.at("outputs").size() == 1);
    }
    SECTION("an image sequence") {
        const json done = finish("render.start", json{{"range", "0:0.5"}, {"fps", 8}, {"output", "png"}, {"path", "renders/frames"}});
        CHECK(fs::exists(project / "renders" / "frames" / "frame_000003.png"));
        CHECK(done.at("outputs").size() == 4);
    }
    SECTION("an export") {
        namespace exporting = app::exporting;
        exporting::Exporter::shared().setRunner([](const exporting::Order& order, const exporting::Hooks& h) { return exporting::run(order, h); });
        (void)finish("project.export", json::object());
        exporting::Exporter::shared().setRunner({});
        CHECK(fs::exists(root / "Tide (shared).avgen" / "Tide (shared).json"));
    }
    (*session)->close();
}

// ---- ADR-3455: what a quit would cut short --------------------------------------------------------------------------

TEST_CASE("engine host jobs: a quit counts the person's jobs and anyone's sequence or video, not another's capture",
          "[api][jobs][quit]") {
    Rig rig("quit_counts");
    const api::JobTable* mine = rig.session->jobTable().get();
    CHECK(rig.host->unfinishedAtQuit(mine).running + rig.host->unfinishedAtQuit(mine).waiting == 0);
    const api::CallResult shot = rig.call("render.capture", json{{"path", "renders/still.png"}, {"time", 0.0}});
    INFO(shot.toWire().dump());
    REQUIRE(shot.success);
    CHECK(rig.host->unfinishedAtQuit(mine).waiting == 1);
    CHECK(rig.host->unfinishedAtQuit(nullptr).waiting == 0); // someone else's still
    const std::string seq = rig.start(json{{"range", "0:0.5"}, {"fps", 8}, {"output", "png"}, {"path", "renders/seq"}});
    CHECK(rig.host->unfinishedAtQuit(mine).waiting == 2);
    CHECK(rig.host->unfinishedAtQuit(nullptr).waiting == 1);
    REQUIRE(rig.call("job.cancel", json{{"id", seq}}).success);
    CHECK(rig.host->unfinishedAtQuit(mine).waiting == 1);
}

TEST_CASE("engine host jobs: quitting mid-render leaves no manifest that says an output is there", "[api][jobs][quit]") {
    Rig rig("quit_manifest");
    const json args{{"range", "0:0.5"}, {"fps", 8}, {"output", "png"}, {"path", "renders/seq"}};
    CHECK(rig.wait(rig.start(args)).at("state") == "succeeded");
    const fs::path manifest = rig.root / "proj" / "renders" / "seq" / "avgen-render.json";
    REQUIRE(fs::exists(manifest));
    // The same folder again, and the app goes while it renders.
    rig.stats.frameSleepMs = 20;
    const std::string again = rig.start(args);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (rig.call("job.status", json{{"id", again}}).result.at("state") != "running") {
        REQUIRE(std::chrono::steady_clock::now() < until);
        (void)rig.host->stepJobs();
    }
    CHECK(rig.host->unfinishedAtQuit(nullptr).running == 1);
    rig.session->close();
    rig.session.reset();
    rig.host.reset();
    CHECK_FALSE(fs::exists(manifest));
}
