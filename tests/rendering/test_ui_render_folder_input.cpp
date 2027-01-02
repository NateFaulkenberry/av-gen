// Render page: a render goes where the person says, also outside the project. Real pointer and keyboard input on the real
// page, over the person's own session and a real render host; only the native dialog and the renderer are stand-ins.

#include "rendering/imgui_errors.hpp"
#include "api/engine_host.hpp"
#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "ui/e2e/item_registry.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/render_workspace.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using namespace avgen::ui::workspace;
namespace fs = std::filesystem;
namespace us = avgen::ui::session;
using nlohmann::json;

namespace {

class EndedJob final : public api::GpuRenderJob {
public:
    Result<void> start(const api::CompileWaitFn&) override { return {}; }
    bool step(double) override { return true; }
    void cancel() override {}
    api::GpuJobProgress progress() const override { return {}; }
    api::GpuJobOutcome outcome() const override { return {}; }
};
class LongJob final : public api::GpuRenderJob { // goes on until it is stopped
public:
    explicit LongJob(bool& stopped) : stopped_(stopped) {}
    Result<void> start(const api::CompileWaitFn&) override { return {}; }
    bool step(double) override { return stopped_; }
    void cancel() override { stopped_ = true; }
    api::GpuJobProgress progress() const override { return {}; }
    api::GpuJobOutcome outcome() const override { return {}; }

private:
    bool& stopped_;
};
class NoRenderer final : public api::RenderBackend { // keeps what it was asked for
public:
    NoRenderer(std::vector<fs::path>& asked, const bool& goesOn, bool& stopped) : asked_(asked), goesOn_(goesOn), stopped_(stopped) {}
    Result<void> ensureDevice() override { return {}; }
    bool deviceCreated() const override { return true; }
    Result<std::unique_ptr<api::GpuRenderJob>> create(const api::RenderRequest& request) override {
        asked_.push_back(request.file.empty() ? request.outputDir : request.file);
        if (goesOn_) {
            return std::unique_ptr<api::GpuRenderJob>(std::make_unique<LongJob>(stopped_));
        }
        return std::unique_ptr<api::GpuRenderJob>(std::make_unique<EndedJob>());
    }

private:
    std::vector<fs::path>& asked_;
    const bool& goesOn_;
    bool& stopped_;
};

struct Page {
    fs::path root;
    fs::path desktop;
    std::vector<fs::path> rendered;
    bool goesOn = false; // the renders run until they are stopped
    bool stopped = false;
    std::unique_ptr<api::EngineHost> host;
    app::EditSystem edits;
    std::unique_ptr<us::OperatorSession> person;
    std::unique_ptr<api::Session> agent;
    std::unique_ptr<us::SessionClient> client;
    ui::studio::StudioStore store;
    std::unique_ptr<RenderWorkspace> page;
    ImGuiContext* imgui = nullptr;
    std::string picks; // what the native dialog answers
    bool askedForVideo = false;
    ui::studio::Clock::time_point now = ui::studio::Clock::now();
    bool logging = false;
    std::string words;

    Page() {
        std::string name = (fs::temp_directory_path() / "avgen-render-folder-XXXXXX").string();
        root = fs::weakly_canonical(::mkdtemp(name.data()));
        desktop = root / "Desktop";
        fs::create_directories(desktop);
        fs::create_directories(root / "film");
        api::EngineHostOptions o;
        o.renderBackend = [this] { return std::make_unique<NoRenderer>(rendered, goesOn, stopped); };
        o.gpuLockPath = root / "avgen-gpu.lock";
        host = std::make_unique<api::EngineHost>(std::move(o));
        host->bindHostThread();
        app::Engine& engine = host->engine();
        REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
        REQUIRE(engine.saveProject(root / "film" / "film.json").has_value());
        edits.attach(&engine);
        auto made = us::OperatorSession::create(*host, engine, edits, us::operatorSessionOptions({}));
        REQUIRE(made.has_value());
        person = std::move(*made);
        api::SessionOptions a;
        a.client = api::ClientInfo{api::ClientKind::StudioAgent, "agent", "1"};
        auto second = api::Session::create(std::move(a), *host);
        REQUIRE(second.has_value());
        agent = std::move(*second);
        client = std::make_unique<us::SessionClient>(person->session());
        store.availability = us::AvailabilityCache(person->session()); // as Studio does
        page = std::make_unique<RenderWorkspace>(*client, store);
        page->host.facts = [] {
            ProjectRenderFacts f;
            f.width = 64;
            f.height = 36;
            f.fps = 10.0;
            f.codec = "h264";
            return f;
        };
        page->host.chooseOutput = [this](bool video, std::function<void(std::string)> done) {
            askedForVideo = video;
            done(picks);
        };
        page->host.allowFolder = [this](const fs::path& folder) {
            const auto r = person->session().grantWriteRoot(folder);
            return r ? std::string() : r.error().message;
        };
        imgui = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1500.0f, 1000.0f);
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(ui::kit::loadFonts());
        ui::e2e::ItemRegistry::get().enable(true);
        frames(4);
        page->form().wholeSong = false;
        page->form().end = 1.0;
        frames(2);
    }
    ~Page() {
        ui::e2e::ItemRegistry::get().enable(false);
        ImGui::DestroyContext(imgui);
        page.reset();
        client.reset();
        agent.reset();
        person.reset();
        host.reset();
        std::error_code ec;
        fs::permissions(desktop, fs::perms::owner_all, ec);
        fs::remove_all(root, ec);
    }
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;

    void frame() {
        (void)host->stepJobs();
        person->session().pump();
        client->beginFrame();
        const api::CallResult info = person->session().call("session.info", json::object());
        REQUIRE(info.success);
        (void)store.applyInfo(us::parseSessionInfo(info.result));
        now += std::chrono::milliseconds(100); // the page waits seconds for a job to be listed
        page->update(now);
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        if (logging) {
            ImGui::LogToBuffer();
        }
        page->draw(ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None));
        if (logging) {
            words = ImGui::GetCurrentContext()->LogBuffer.c_str();
            ImGui::LogFinish();
        }
        ImGui::Render();
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            } else if (t->Status == ImTextureStatus_WantDestroy) {
                t->SetTexID(ImTextureID_Invalid);
                t->SetStatus(ImTextureStatus_Destroyed);
            }
        }
    }
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            frame();
        }
    }
    // Every word the page draws.
    std::string shown() {
        logging = true;
        frame();
        logging = false;
        std::string line; // as read: where the page wraps depends on how long the path is
        for (const char c : words) {
            const bool space = c == ' ' || c == '\n';
            if (!space || (!line.empty() && line.back() != ' ')) {
                line += space ? ' ' : c;
            }
        }
        return line;
    }
    void click(const char* label) { press({.window = "###render.body", .label = label, .exact = true, .fullLabel = true}); }
    void pick(const char* choice) { press({.window = "##Combo_", .label = choice, .exact = true}); }
    void press(const ui::e2e::Query& q) {
        const ui::e2e::Item* item = ui::e2e::ItemRegistry::get().find(q);
        INFO("looking for " << q.label << " among " << ui::e2e::ItemRegistry::get().near("", 80));
        REQUIRE(item != nullptr);
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(item->centre().x, item->centre().y);
        frames(2);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frames(2);
    }
    void typePath(const std::string& path) {
        click("##path");
        ImGui::GetIO().AddInputCharactersUTF8(path.c_str());
        frames(3);
    }
    void choose(const fs::path& answer) {
        picks = answer.string();
        click("Choose...");
        frames(2);
    }
    // A render is asked for on a thread of its own: frames, until `ready` or ten seconds have gone.
    template <class Ready> bool wait(Ready ready) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!ready() && std::chrono::steady_clock::now() < until) {
            frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return ready();
    }
    bool renders(std::size_t n) {
        (void)wait([&] { return rendered.size() >= n; });
        return rendered.size() == n;
    }
    void answered() {
        REQUIRE(wait([&] { return client->inFlight() == 0; }));
        frames(2);
    }
    // The person's jobs, as Studio's job feed gives them to the page.
    void listJobs() {
        store.jobs.jobs.clear();
        const api::CallResult r = person->session().call("job.list", json::object());
        REQUIRE(r.success);
        for (const json& j : r.result.at("jobs")) {
            store.jobs.jobs.push_back({us::JobOrigin::Operator, "You", us::parseJob(j)});
        }
    }
    std::vector<fs::path> agentMayWrite() const { return agent->permissions().writeRoots; }
};

void plain(const std::string& words) {
    INFO(words);
    for (const char* dev : {"session", "write root", "PERMISSION", "_DENIED", "INVALID_", "ADR"}) {
        CHECK(words.find(dev) == std::string::npos);
    }
}

} // namespace

TEST_CASE("Render page: a video goes to the file the person chose outside the project", "[ui][render][render-folder][real-input]") {
    Page p;
    p.page->form().output = RenderOutputKind::Video;
    const fs::path file = p.desktop / "Untitled.mov";
    p.choose(file);
    CHECK(p.askedForVideo);
    p.click("Render");
    INFO(p.shown());
    REQUIRE(p.renders(1));
    CHECK(p.rendered[0] == file);
    CHECK(p.agentMayWrite().empty()); // the person's choice is theirs alone
    CHECK_FALSE(p.agent->call("render.start", json{{"range", "0:1"}, {"output", "video"}, {"path", (p.desktop / "agent.mp4").string()}}).success);
}

TEST_CASE("Render page: frames go to the folder the person chose, and only that folder is opened", "[ui][render][render-folder][real-input]") {
    Page p;
    const fs::path folder = p.desktop / "frames";
    fs::create_directories(folder);
    p.choose(folder);
    CHECK_FALSE(p.askedForVideo);
    p.click("Render");
    INFO(p.shown());
    REQUIRE(p.renders(1));
    CHECK(p.rendered[0] == folder);
    CHECK(p.person->session().permissions().writeRoots == std::vector<fs::path>{folder});
}

TEST_CASE("Render page: a path typed by hand works as one chosen", "[ui][render][render-folder][real-input]") {
    Page p;
    SECTION("a video") {
        p.page->form().output = RenderOutputKind::Video;
        p.typePath((p.desktop / "typed.mp4").string());
        p.click("Render");
        INFO(p.shown());
        REQUIRE(p.renders(1));
        CHECK(p.rendered[0] == p.desktop / "typed.mp4");
    }
    SECTION("a folder for frames that is not there yet") {
        p.typePath((p.desktop / "new frames").string());
        p.click("Render");
        INFO(p.shown());
        REQUIRE(p.renders(1));
        CHECK(p.rendered[0] == p.desktop / "new frames");
        CHECK(p.person->session().permissions().writeRoots == std::vector<fs::path>{p.desktop / "new frames"});
    }
    SECTION("inside the project, as before: nothing is opened") {
        p.typePath("renders/inside");
        p.click("Render");
        INFO(p.shown());
        REQUIRE(p.renders(1));
        CHECK(p.rendered[0] == p.root / "film/renders/inside");
        CHECK(p.person->session().permissions().writeRoots.empty());
    }
}

TEST_CASE("Render page: queued renders go outside the project too", "[ui][render][render-folder][real-input]") {
    Page p;
    p.page->form().output = RenderOutputKind::Video;
    p.choose(p.desktop / "one.mp4");
    p.click("Add to queue");
    fs::create_directories(p.root / "Movies");
    p.choose(p.root / "Movies" / "two.mp4");
    p.click("Add to queue");
    p.choose(p.root / "film" / "renders" / "last.mp4"); // what the page says now is not what the queue was given
    CHECK(p.rendered.empty());
    p.page->runQueue();
    INFO(p.shown());
    REQUIRE(p.renders(2));
    CHECK(p.rendered == std::vector<fs::path>{p.desktop / "one.mp4", p.root / "Movies" / "two.mp4"});
}

TEST_CASE("Render page: a take goes to the file the person chose outside the project", "[ui][render][render-folder][take][real-input]") {
    Page p;
    const fs::path take = p.root / "film" / "takes" / "night one";
    fs::create_directories(take);
    std::ofstream(take / "take.json") << json{{"format", "avgen-take"}, {"version", 1}, {"state", "complete"}, {"name", "night one"},
                                              {"startHostNs", 1'000'000'000ull}, {"endHostNs", 6'000'000'000ull},
                                              {"setup", {{"startAt", 3.0}}}}.dump();
    std::ofstream(take / "events.log") << "";
    p.page->useTake("night one");
    p.frames(2);
    p.choose(p.desktop / "night one.mov");
    p.click("Render");
    INFO(p.shown());
    REQUIRE(p.renders(1));
    CHECK(p.rendered[0] == p.desktop / "night one.mov");
}

TEST_CASE("Render page: a take chosen on another page is in sight, wherever this one was scrolled", "[ui][render][render-page][take]") {
    Page p;
    ImGui::GetIO().DisplaySize = ImVec2(900.0f, 420.0f);
    p.frames(3);
    const fs::path take = p.root / "film" / "takes" / "night one";
    fs::create_directories(take);
    std::ofstream(take / "take.json") << json{{"format", "avgen-take"}, {"version", 1}, {"state", "complete"}, {"name", "night one"},
                                              {"startHostNs", 1'000'000'000ull}, {"endHostNs", 6'000'000'000ull},
                                              {"setup", {{"startAt", 3.0}}}}.dump();
    std::ofstream(take / "events.log") << "";
    const ui::e2e::Query what{.window = "###render.body", .label = "##what", .exact = true, .fullLabel = true};
    REQUIRE(ui::e2e::ItemRegistry::get().find(what) != nullptr);
    ImGui::GetIO().AddMousePosEvent(300.0f, 300.0f);
    for (int i = 0; i < 20; ++i) {
        ImGui::GetIO().AddMouseWheelEvent(0.0f, -5.0f);
        p.frame();
    }
    REQUIRE(ui::e2e::ItemRegistry::get().find(what) == nullptr); // scrolled away
    p.page->useTake("night one");
    p.frames(3);
    CHECK(ui::e2e::ItemRegistry::get().find(what) != nullptr);
}

TEST_CASE("Render page: only a path the person picked or typed there opens its folder", "[ui][render][render-folder][real-input]") {
    Page p;
    p.page->form().output = RenderOutputKind::Video;
    SECTION("filled in by something else") { p.page->form().path = (p.desktop / "again.mp4").string(); }
    SECTION("filled in by something else after the person chose") {
        p.choose(p.root / "film" / "renders" / "mine.mp4");
        p.page->form().path = (p.desktop / "again.mp4").string();
    }
    p.click("Render");
    p.answered();
    const std::string words = p.shown();
    plain(words);
    INFO(words);
    CHECK(words.find("can't save") != std::string::npos);
    CHECK(p.rendered.empty());
    CHECK(p.person->session().permissions().writeRoots.empty());
}

TEST_CASE("Render page: a place that cannot be written says so in plain words", "[ui][render][render-folder][real-input]") {
    Page p;
    p.page->form().output = RenderOutputKind::Video;
    SECTION("a folder that is not there") {
        p.typePath((p.desktop / "nowhere" / "film.mp4").string());
        p.click("Render");
        const std::string words = p.shown();
        plain(words);
        INFO(words);
        CHECK(words.find("There is no folder") != std::string::npos);
        CHECK_FALSE(fs::exists(p.desktop / "nowhere"));
    }
    SECTION("a folder this person may not write") {
        fs::permissions(p.desktop, fs::perms::owner_read | fs::perms::owner_exec);
        p.choose(p.desktop / "film.mp4");
        p.click("Render");
        const std::string words = p.shown();
        plain(words);
        INFO(words);
        CHECK(words.find("can't save") != std::string::npos);
    }
    SECTION("a link in the way") {
        fs::create_symlink(p.root / "elsewhere.mp4", p.desktop / "film.mp4");
        p.choose(p.desktop / "film.mp4");
        p.click("Render");
        p.answered();
        const std::string words = p.shown();
        plain(words);
        INFO(words);
        CHECK(words.find("can't save") != std::string::npos);
    }
    CHECK(p.rendered.empty());
}

TEST_CASE("Render page: the running render is named in the bar, and its mark there stops it", "[ui][render][render-page][real-input]") {
    Page p;
    p.goesOn = true;
    p.page->form().output = RenderOutputKind::Video;
    p.typePath("renders/long.mp4");
    CHECK(p.shown().find("Nothing is rendering") != std::string::npos);
    p.click("Render");
    REQUIRE(p.renders(1));
    REQUIRE(p.wait([&] {
        p.listJobs();
        return !p.store.jobs.jobs.empty() && p.store.jobs.jobs.front().job.state == api::JobState::Running;
    }));
    p.answered();
    p.listJobs();
    const std::string words = p.shown();
    INFO(words);
    CHECK(words.find("Rendering 0:00 to 0:01") != std::string::npos);
    CHECK(words.find("0:00 to 0:01, video, Raster") != std::string::npos); // and in the queue
    CHECK(words.find("1 rendering") != std::string::npos);
    CHECK_FALSE(p.stopped);
    p.click("##stop");
    p.answered();
    CHECK(p.wait([&] { return p.stopped; }));
}

TEST_CASE("Render page: a render in the queue can be taken out of it", "[ui][render][render-page][real-input]") {
    Page p;
    p.page->form().output = RenderOutputKind::Video;
    p.typePath("renders/one.mp4");
    p.click("Add to queue");
    p.click("Add to queue");
    CHECK(p.page->queue().entries().size() == 2);
    CHECK(p.shown().find("2 waiting") != std::string::npos);
    p.click("##remove");
    CHECK(p.page->queue().entries().size() == 1);
    p.click("Run queue###run-queue");
    REQUIRE(p.renders(1));
    CHECK(p.page->queue().empty());
}

TEST_CASE("Render page: a number typed is this render's, and the mark beside it takes it back to the project's", "[ui][render][render-page][real-input]") {
    Page p;
    p.click("##width");
    ImGui::GetIO().AddInputCharactersUTF8("1280");
    p.frames(3);
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true); // a number field gives its number when it is entered or left
    p.frames(2);
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
    p.frames(2);
    CHECK(p.page->form().width == 1280);
    p.click("##height");
    ImGui::GetIO().AddInputCharactersUTF8("720");
    p.frames(3);
    p.click("Add to queue");
    CHECK(p.page->form().height == 720);
    p.click("##size.project");
    CHECK(p.page->form().width == 0);
    CHECK(p.page->form().height == 0);
}

TEST_CASE("Render page: a take is picked from the list, and the project again", "[ui][render][render-page][take][real-input]") {
    Page p;
    p.page->host.takes = [] {
        TakesView v;
        v.rows = {{.name = "Take 1", .length = "0:42", .canPlay = false}, {.name = "Take 2", .length = "4:12", .canPlay = true}};
        return v;
    };
    p.frames(2);
    p.click("##what");
    p.pick("Take 1"); // it has nothing to play
    CHECK(p.page->form().take.empty());
    p.pick("Take 2");
    CHECK(p.page->form().take == "Take 2");
    CHECK(p.page->form().output == RenderOutputKind::Video);
    CHECK(p.shown().find("4:12") != std::string::npos);
    p.click("##what");
    p.pick("The project");
    CHECK(p.page->form().take.empty());
    CHECK(p.page->form().path.empty());
}
