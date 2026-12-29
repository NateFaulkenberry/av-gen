// The automatic clean-up starting by itself (ADR-3385), without a window: the real engine, edit history, render host,
// control plane and fake `claude`, and the same CleanupHost Studio's frame drives, over a small made-up project in a
// temporary folder. Only the renderer behind the host is a stand-in: its job runs until the test lets it end.

#include "ai/control_plane.hpp"
#include "ai/agent_task.hpp"
#include "api/engine_host.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/cleanup_host.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/e2e/cleanup_fixture.hpp"
#include "app/job_system.hpp"
#include "app/workspace_journal.hpp"
#include "assets/texture_cache_store.hpp"
#include "core/hash.hpp"
#include "assets/small_copies.hpp"
#include "integration/fake_claude_rig.hpp"
#include "ui/workspace/create_logic.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
namespace cleanup = avgen::app::cleanup;

namespace {

constexpr int kPictures = 1500; // of round 1: enough that something can start while they are being removed

class HeldJob final : public api::GpuRenderJob {
public:
    explicit HeldJob(const std::atomic<bool>& end) : end_(end) {}
    Result<void> start(const api::CompileWaitFn&) override { return {}; }
    bool step(double) override { return end_ || cancelled_; }
    void cancel() override { cancelled_ = true; }
    api::GpuJobProgress progress() const override { return {}; }
    api::GpuJobOutcome outcome() const override { return {}; }

private:
    const std::atomic<bool>& end_;
    bool cancelled_ = false;
};
class HeldBackend final : public api::RenderBackend {
public:
    explicit HeldBackend(const std::atomic<bool>& end) : end_(end) {}
    Result<void> ensureDevice() override { return {}; }
    bool deviceCreated() const override { return true; }
    Result<std::unique_ptr<api::GpuRenderJob>> create(const api::RenderRequest&) override {
        return std::unique_ptr<api::GpuRenderJob>(std::make_unique<HeldJob>(end_));
    }

private:
    const std::atomic<bool>& end_;
};

struct Studio {
    fake::Rig rig;
    fs::path project, textures;
    std::atomic<bool> endRender{false};
    std::unique_ptr<api::EngineHost> host;
    app::JobSystem jobs{2};
    std::unique_ptr<ai::ControlPlane> plane;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    std::unique_ptr<cleanup::CleanupHost> cleaner;
    std::shared_ptr<ai::AgentTask> task;
    bool enabled = true;
    bool away = false; // a take is being watched
    double skipped = 0.0; // seconds the test's clock is ahead of the real one

    // The project is made here, or `made`: a finished one, by its file.
    explicit Studio(const std::function<fs::path(const fs::path&)>& made = {}) {
        const fs::path file = made ? made(rig.root) : fs::path{};
        project = made ? file.parent_path() : rig.root / "cave";
        textures = assets::sharedTextureCacheDir(rig.root / "cache");
        for (int n = 1; !made && n <= 3; ++n) {
            round(n, fmt::format("2026-01-0{}T08:00:00Z", n));
        }
        for (int i = 0; !made && i < kPictures; ++i) {
            picture(fmt::format("renders/checks/a{}.png", i), "2026-01-01T09:00:00Z");
        }
        if (!made) {
            write("renders/mine.png", "a picture of the person's own");
        }
        write(".avgen/gpu-textures/0123456789abcdef0123456789abcdef.astc", "a prepared texture");

        api::EngineHostOptions o;
        o.renderBackend = [this] { return std::make_unique<HeldBackend>(endRender); };
        o.gpuLockPath = rig.root / "avgen-gpu.lock";
        host = std::make_unique<api::EngineHost>(std::move(o));
        host->bindHostThread();
        app::Engine& engine = host->engine();
        REQUIRE((made ? engine.loadProject(file) : engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json")).has_value());
        api::SessionOptions options = ai::studioSessionOptions();
        options.permissions.readRoots = options.permissions.writeRoots = {rig.root};
        plane = std::make_unique<ai::ControlPlane>(*host, &jobs, std::move(options));
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane->transactionSink());
        plane->setTransactionSink(sink.get());
        rig.apply(*plane);
        plane->session().pump();
        if (!made) {
            REQUIRE(engine.saveProject(project / "cave.json").has_value());
        }
        edits.attach(&engine);
        cleaner = std::make_unique<cleanup::CleanupHost>(engine, edits, textures, nullptr);
    }
    ~Studio() {
        cleaner.reset();
        plane->shutdown();
    }

    void write(const std::string& path, const std::string& text) const {
        fs::create_directories((project / path).parent_path());
        std::ofstream(project / path, std::ios::binary) << text;
    }
    void round(int n, const std::string& at) const {
        const auto r = app::appendJournalRecord(project / ".avgen/studio/journal.jsonl",
                                                {{"v", 1}, {"type", "iteration"}, {"id", fmt::format("s/task-{}", n)}, {"n", n}, {"request", "go"}, {"at", at}});
        REQUIRE(r);
    }
    // A picture an agent rendered in round 1, with its record. Dated then: a file touched since is the current round's.
    void picture(const std::string& path, const std::string& at) const {
        const std::string text = "picture " + path;
        write(path, text);
        write(path + ".avgen-render.json",
              json{{"format", "avgen-render"}, {"version", 1}, {"id", "s/job-" + path}, {"kind", "capture"}, {"created", at}, {"finished", at},
                   {"outputs", {{{"path", fs::path(path).filename().string()}, {"bytes", text.size()}, {"sha256", sha256Hex(text)}}}},
                   {"request", {{"start", 0.0}, {"end", 0.04}}},
                   {"provenance", {{"actor", {{"role", "art"}}}, {"session", {{"client", {{"kind", "studio-agent"}}}}}}}}
                  .dump());
        for (const std::string& p : {path, path + ".avgen-render.json"}) {
            fs::last_write_time(project / p, std::chrono::file_clock::from_sys(std::chrono::sys_days(std::chrono::year(2026) / 1 / 1) + std::chrono::hours(9)));
        }
    }
    [[nodiscard]] int left() const {
        int n = 0;
        for (const auto& e : fs::directory_iterator(project / "renders/checks")) {
            n += e.path().extension() == ".png" ? 1 : 0;
        }
        return n;
    }

    // What Studio's frame does, as far as the clean-up is concerned.
    void frame() {
        (void)host->stepJobs();
        plane->pump();
        cleanup::CleanupHost::Frame f;
        f.enabled = enabled;
        f.now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() + skipped;
        f.writable = true;
        f.busyWith = host->hasJobs() ? "a render is running" : "";
        f.away = away;
        f.task = plane->currentTask();
        cleaner->frame(f);
    }
    template <class F> bool until(F done, double seconds = 60.0) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!done()) {
            if (std::chrono::steady_clock::now() > end) {
                return false;
            }
            frame();
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        return true;
    }
    [[nodiscard]] bool running() const { return cleaner->cleaner().running(); }
    // The first look at a project just opened, which moves the prepared textures.
    void open() {
        frame();
        skipped += 60.0;
        frame();
        REQUIRE(until([&] { return !running(); }));
    }
    // One request, played by the fake `claude`: it changes a parameter, and Studio saves the project when it ends.
    void playRound(bool journal = true) {
        if (journal) {
            round(4, "2026-01-04T08:00:00Z");
        }
        rig.script({fake::Turn{"Widening the view.", {fake::Call{"c1", "parameter.set", json{{"path", "camera/fov"}, {"value", 41.25}}}}}, fake::Turn{"Done."}});
        task = plane->submit("widen the view");
        REQUIRE(task != nullptr);
        REQUIRE(until([&] { return task->finished(); }));
        REQUIRE(task->state() == ai::TaskState::Completed);
        REQUIRE(host->engine().revisions().dirty());
    }
    void save() { REQUIRE(host->engine().saveProject(project / "cave.json").has_value()); }
};

} // namespace

TEST_CASE("A saved round starts the clean-up by itself, and the project's textures move out of it", "[integration][ai][cleanup]") {
    Studio s;
    s.open();
    CHECK(fs::exists(s.textures / "0123456789abcdef0123456789abcdef.astc"));
    CHECK_FALSE(fs::exists(s.project / ".avgen/gpu-textures"));
    s.skipped += 600.0;
    s.frame();
    CHECK_FALSE(s.running()); // no round has ended here
    CHECK(s.left() == kPictures);

    s.playRound();
    s.frame();
    s.skipped += 600.0;
    s.frame();
    CHECK_FALSE(s.running()); // the round is not saved yet
    s.save();

    // Nothing else is asked for: the frames go on, on the real clock.
    s.skipped += 60.0;
    REQUIRE(s.until([&] { return s.running(); }));
    REQUIRE(s.until([&] { return !s.running(); }));
    const auto report = s.cleaner->cleaner().takeReport();
    REQUIRE(report);
    CHECK_FALSE(report->stopped);
    CHECK(s.left() == 0);
    CHECK(fs::exists(s.project / "renders/mine.png"));
    CHECK(fs::exists(s.project / "cave.json"));
    s.skipped += 600.0;
    s.frame();
    CHECK_FALSE(s.running()); // once a round
}

TEST_CASE("The clean-up waits ten quiet seconds after the round, by the real clock", "[integration][ai][cleanup]") {
    Studio s;
    s.open();
    s.playRound();
    s.save();
    const auto from = std::chrono::steady_clock::now();
    REQUIRE(s.until([&] { return s.running(); }));
    const double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
    CHECK(waited > cleanup::ProjectCleaner::kQuietSeconds - 1.0);
    CHECK(waited < cleanup::ProjectCleaner::kQuietSeconds + 5.0);
    REQUIRE(s.until([&] { return !s.running(); }));
    CHECK(s.left() == 0);
}

TEST_CASE("A render or the switch stops a clean-up under way", "[integration][ai][cleanup]") {
    Studio s;
    s.open();
    s.playRound();
    s.save();
    s.frame();
    s.skipped += 60.0;
    REQUIRE(s.until([&] { return s.left() < kPictures; }));
    REQUIRE(s.running());

    SECTION("a render starts") {
        const api::CallResult r = s.plane->session().call(
            "render.start", json{{"range", "0:1"}, {"output", "video"}, {"path", (s.project / "renders/new.mp4").string()}});
        INFO(r.toWire().dump(2));
        REQUIRE(r.success);
        REQUIRE(s.host->hasJobs());
        REQUIRE(s.until([&] { return !s.running(); }));
        const auto report = s.cleaner->cleaner().takeReport();
        REQUIRE(report);
        CHECK(report->stopped);
        const int left = s.left();
        CHECK(left > 0);
        s.skipped += 600.0;
        s.frame();
        CHECK_FALSE(s.running()); // not while it renders
        CHECK(s.left() == left);

        s.endRender = true;
        REQUIRE(s.until([&] { return !s.host->hasJobs(); }));
        s.frame();
        s.skipped += 60.0;
        REQUIRE(s.until([&] { return s.left() == 0; })); // and then it goes on by itself
    }
    SECTION("the person switches it off") {
        s.enabled = false;
        REQUIRE(s.until([&] { return !s.running(); }));
        const int left = s.left();
        CHECK(left > 0);
        s.skipped += 600.0;
        s.frame();
        CHECK_FALSE(s.running());
        s.enabled = true;
        s.frame();
        s.skipped += 600.0;
        s.frame();
        CHECK_FALSE(s.running()); // not before another round
        CHECK(s.left() == left);
    }
}

TEST_CASE("A clean-up that is due waits while a take is watched, and starts after it", "[integration][ai][cleanup]") {
    Studio s;
    s.open();
    s.playRound();
    s.save();
    s.away = true;
    s.frame();
    s.skipped += 600.0;
    s.frame();
    CHECK_FALSE(s.running());
    CHECK(s.left() == kPictures);
    s.away = false;
    s.frame();
    s.skipped += 60.0;
    REQUIRE(s.until([&] { return s.left() == 0 && !s.running(); }));
}

namespace {
// The project the Studio E2E tests open (tests_cleanup.cpp), with the round written to its history as Create writes it.
void cleanMadeProject(bool clips) {
    namespace fixture = app::e2e::cleanup_fixture;
    Studio s([clips](const fs::path& root) {
        std::string why;
        fs::path file = fixture::make(AVGEN_SOURCE_DIR, root / "made", why, clips);
        INFO(why);
        REQUIRE(why.empty());
        return file;
    });
    const fs::path journal = s.project / ".avgen/studio/journal.jsonl";
    ui::workspace::IterationLog log;
    auto past = app::readJournal(journal);
    REQUIRE(past);
    log.reset(std::move(*past), "s-now");
    s.open();
    s.playRound(false);
    for (const json& r : log.sync({s.task}, app::journalTime(std::chrono::system_clock::now()))) {
        REQUIRE(app::appendJournalRecord(journal, r));
    }
    CHECK(log.newestWork()->n == 4);
    REQUIRE(s.host->engine().saveProject(s.host->engine().projectPath()).has_value());
    CHECK(fixture::picturesLeft(s.project) == fixture::kPictures);
    s.frame();
    s.skipped += 60.0;
    REQUIRE(s.until([&] { return s.running(); }));
    REQUIRE(s.until([&] { return !s.running(); }));
    CHECK(fixture::picturesLeft(s.project) == 0);
    CHECK(fs::exists(s.project / fixture::kMine));
    if (clips) {
        CHECK_FALSE(fs::exists(s.project / fixture::kClip));
        CHECK(fs::exists(s.project / "renders/clips/long.mp4"));
        CHECK(fs::exists(s.project / "renders/clips/longest.mp4"));
        const auto kept = assets::smallCopiesOf(s.project, s.project / fixture::kClip);
        REQUIRE(kept.size() == fixture::kMarks.size());
        for (std::size_t i = 0; i < kept.size(); ++i) {
            const auto picture = assets::loadImage(kept[i], true);
            REQUIRE(picture);
            CHECK(std::abs(static_cast<int>(picture->data[(std::size_t{picture->height} / 2 * picture->width + picture->width / 2) * 4]) -
                           fixture::grey(fixture::kMarks[i])) <= 6);
        }
    }
}
} // namespace

TEST_CASE("The project of Studio's clean-up tests is cleaned up after a round", "[integration][ai][cleanup]") { cleanMadeProject(false); }
TEST_CASE("The project of Studio's clean-up tests keeps a picture of each marked moment", "[integration][ai][cleanup][needs-lock]") {
    cleanMadeProject(true);
}
