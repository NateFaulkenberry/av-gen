// A project that came from someone else (ADR-3500), on the page: the line under the top bar and Overview's rows, each
// pressed with REAL ImGui mouse events through the real StudioShell, the real ProjectController and a real session on a
// real engine. No window, no GPU; no shader is run. `[.arrived-look]` (hidden) draws it into pictures:
// AVGEN_LOOK_DIR=<folder>.

#include "app/project_arrival.hpp"
#include "rendering/studio_pages.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/shell/commands.hpp"
#include "ui/shell/shell.hpp"

#include <algorithm>
#include <cstdlib>

using namespace testui;

namespace {

constexpr const char* kUnbounded = R"(/*{
"INPUTS": []}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    var n = 0;
    loop { n = n + 1; if (n > 0) { break; } }
    return vec4<f32>(uv, f32(n), 1.0);
}
)";
constexpr const char* kPlain = R"(/*{
"INPUTS": []}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return vec4<f32>(uv, 0.0, 1.0); }
)";

// The whole of Studio's window over a project that someone else made, or the same one without the mark.
struct Arrived {
    Studio s{ImVec2(1440.0f, 900.0f), WorkspaceId::Overview};
    ui::shell::CommandRegistry commands;
    ui::shell::StudioShell shell;
    ui::shell::ShellHost host;
    ui::shell::FrameFacts facts;
    fs::path file;

    Arrived() {
        app::arrival::setRecordFile(s.rig.root / "prefs" / "from-elsewhere.json");
        ui::shell::Command perform;
        perform.id = ui::shell::cmd::kPerform;
        perform.label = "Perform";
        perform.category = "View";
        perform.run = [] {};
        REQUIRE(commands.add(std::move(perform)).has_value());
        host.store = &s.rig.store;
        host.commands = &commands;
        host.drawWorkspace = [this](WorkspaceId id, ImGuiID dock, bool) {
            return st::drawProjectWorkspace(*s.rig.controller, s.rig.store, s.ui, s.host, id, dock);
        };
        facts.fps = 60.0f;
        facts.playhead = "01:23.40";
        s.page.body = [this] {
            s.rig.service();
            host.now = std::chrono::steady_clock::now();
            host.banners = st::projectBanners(*s.rig.controller, s.rig.store, s.ui);
            shell.draw(host, facts);
            st::drawProjectSurfaces(*s.rig.controller, s.rig.store, s.ui, s.host);
        };
    }
    ~Arrived() { app::arrival::setRecordFile({}); }
    Arrived(const Arrived&) = delete;
    Arrived& operator=(const Arrived&) = delete;

    fs::path make(const std::string& folder, bool fromElsewhere, bool songs = true, bool effect = true, bool sends = true) {
        const fs::path dir = s.rig.projects / folder;
        fs::create_directories(dir / "shaders");
        fs::create_directories(dir / "assets");
        std::ofstream(dir / "shaders" / "ripple.wgsl") << kUnbounded;
        std::ofstream(dir / "shaders" / "glow.wgsl") << kPlain;
        json doc{{"format", "avgen-project"}, {"version", 4}, {"shaders", json::array({{{"path", "shaders/glow.wgsl"}, {"stage", "background"}}})}};
        if (songs) {
            for (const char* name : {"tide.wav", "low.wav", "high.wav"}) {
                writeWav(s.rig.songs / name, 220.0);
            }
            doc["assets"]["audio"] = "../../songs/tide.wav";
            doc["assets"]["stems"] = json::array({{{"key", "low"}, {"label", "Low"}, {"file", "../../songs/low.wav"}},
                                                  {{"key", "high"}, {"label", "High"}, {"file", "../../songs/high.wav"}}});
        }
        if (effect) {
            doc["shaders"].push_back({{"path", "shaders/ripple.wgsl"}, {"stage", "post"}});
        }
        if (sends) {
            doc["control"]["osc"] = {{"feedback", true}, {"feedbackHost", "127.0.0.1"}, {"feedbackPort", 9}};
        }
        if (fromElsewhere) {
            doc["arrived"] = {{"from", "elsewhere"}, {"id", "made-up-project"}};
        }
        const fs::path at = dir / (folder + ".json");
        std::ofstream(at) << doc.dump(2);
        return at;
    }
    void open(const fs::path& project) {
        file = project;
        REQUIRE(s.rig.controller->open(project));
        s.opened();
    }
    [[nodiscard]] bool banner() {
        s.page.frames(2);
        return !host.banners.empty();
    }
    [[nodiscard]] std::size_t allows() {
        s.page.frames(2);
        std::size_t n = 0;
        while (s.page.find("Allow", static_cast<int>(n)) != nullptr) {
            ++n;
        }
        return n;
    }
    void allow(int index) {
        s.page.click("Allow", index);
        s.page.frames(3);
    }
    [[nodiscard]] app::Engine& engine() { return s.rig.engine; }
};

} // namespace

TEST_CASE("A project from someone else says so under the top bar, and Review shows what is off", "[ui][arrived][adr3500]") {
    Arrived a;
    a.open(a.make("Night Harbour", true));
    (void)a.s.rig.store.setWorkspace(WorkspaceId::Create);
    a.s.page.frames(3);
    REQUIRE(a.host.banners.size() == 1);
    CHECK(a.host.banners[0].text == "This project came from someone else. 3 things in it are off.");
    a.s.page.click("Review");
    CHECK(a.s.rig.store.workspace.current == WorkspaceId::Overview);
    CHECK(a.allows() == 3);
    CHECK(a.banner()); // until it is dismissed, or something is allowed
    // At the right end of the line, as the drawing has them.
    const auto* dismiss = a.s.page.find("Dismiss");
    REQUIRE(dismiss != nullptr);
    CHECK(dismiss->rect.x1 > 1440.0f - 30.0f);
}

TEST_CASE("Dismiss takes the line away and leaves the rows", "[ui][arrived][adr3500]") {
    Arrived a;
    a.open(a.make("Night Harbour", true));
    REQUIRE(a.banner());
    a.s.page.click("Dismiss");
    CHECK_FALSE(a.banner());
    CHECK(a.allows() == 3);
    CHECK(a.engine().leftOut().size() == 5); // three files, a shader, sending: nothing was allowed by it
}

TEST_CASE("Each Allow puts its own kind in place and no other", "[ui][arrived][adr3500]") {
    Arrived a;
    a.open(a.make("Night Harbour", true));
    a.engine().control().setLiveOsc(true);
    REQUIRE(a.allows() == 3);
    const auto rows = st::buildOverview(a.s.rig.controller->appState(), a.s.rig.controller->projectState(), a.s.rig.root, false).attention;
    REQUIRE(rows.size() == 3);
    CHECK(rows[0].title == "It wants 3 other files on this Mac");
    CHECK(rows[0].under.ends_with(" and 2 more"));
    CHECK(rows[1].title == "An effect could freeze this Mac");
    CHECK(rows[1].under == "shaders/ripple.wgsl");
    CHECK(rows[2].title == "It wants to send to another device");
    CHECK(rows[2].under == "127.0.0.1, port 9");
    CHECK_FALSE(a.engine().hasAudio());

    a.allow(0);
    CHECK(a.engine().hasAudio());
    CHECK(a.engine().shaderLayers().layers().size() == 1);
    CHECK_FALSE(a.engine().control().status().feedbackOpen);
    CHECK(a.allows() == 2);
    CHECK_FALSE(a.banner()); // the person is at the list

    a.allow(1); // sending
    CHECK(a.engine().control().status().feedbackOpen);
    CHECK(a.engine().shaderLayers().layers().size() == 1);
    CHECK(a.allows() == 1);

    a.allow(0);
    CHECK(a.engine().shaderLayers().layers().size() == 2);
    CHECK(a.allows() == 0);
    CHECK(a.engine().leftOut().empty());
    CHECK(a.engine().projectPath().filename() == "Night Harbour.json");
}

TEST_CASE("In a show nothing is said over it and nothing can be allowed", "[ui][arrived][adr3500]") {
    Arrived a;
    a.open(a.make("Night Harbour", true));
    a.s.rig.inShow = true;
    CHECK_FALSE(a.banner());
    REQUIRE(a.allows() == 3);
    for (int i = 0; i < 3; ++i) {
        a.allow(i);
    }
    CHECK_FALSE(a.engine().hasAudio());
    CHECK(a.engine().leftOut().size() == 5);
    const auto rows = st::buildOverview(a.s.rig.controller->appState(), a.s.rig.controller->projectState(), a.s.rig.root, false).attention;
    REQUIRE(rows.size() == 4);
    CHECK(rows[3].title == "A new effect is waiting for the show to end");
    CHECK(rows[3].under == "shaders/glow.wgsl");
    CHECK(rows[3].allow.empty());
    // The show ends: the same buttons work.
    a.s.rig.inShow = false;
    REQUIRE(a.allows() == 3);
    a.allow(0);
    CHECK(a.engine().hasAudio());
}

TEST_CASE("The person's own project says nothing of this and has everything", "[ui][arrived][adr3500]") {
    Arrived a;
    a.open(a.make("Mine", false));
    CHECK_FALSE(a.banner());
    CHECK(a.allows() == 0);
    CHECK(a.engine().hasAudio());
    CHECK(a.engine().shaderLayers().layers().size() == 2);
    CHECK(st::buildOverview(a.s.rig.controller->appState(), a.s.rig.controller->projectState(), a.s.rig.root, false).attention.empty());
}

TEST_CASE("Allow is remembered for that project, and asked again for what is new in it", "[ui][arrived][adr3500]") {
    Arrived a;
    const fs::path first = a.make("Night Harbour", true);
    a.open(first);
    while (a.allows() > 0) {
        a.allow(0);
    }
    REQUIRE(a.engine().leftOut().empty());
    a.s.close();
    a.open(first);
    CHECK_FALSE(a.banner());
    CHECK(a.allows() == 0);
    CHECK(a.engine().hasAudio());
    a.s.close();

    // Another project in another folder that says it is the same one.
    a.open(a.make("Other Harbour", true));
    CHECK(a.banner());
    CHECK(a.allows() == 3);
    a.s.close();

    // The effect is not the one that was allowed, and there is one more file.
    std::ofstream(first.parent_path() / "shaders" / "ripple.wgsl", std::ios::app) << "// changed\n";
    writeWav(a.s.rig.songs / "new.wav", 330.0);
    json doc = json::parse(std::ifstream(first));
    doc["assets"]["stems"].push_back({{"key", "new"}, {"label", "New"}, {"file", "../../songs/new.wav"}});
    std::ofstream(first) << doc.dump(2);
    a.open(first);
    CHECK(a.banner());
    CHECK(a.host.banners[0].text == "This project came from someone else. 2 things in it are off.");
    CHECK(a.allows() == 2);
    const auto left = a.engine().leftOut();
    REQUIRE(left.size() == 2);
    CHECK(left[0].name == "new.wav");
    CHECK(left[1].name == "ripple.wgsl");
    CHECK(a.engine().hasAudio()); // what was allowed still is
}

TEST_CASE("A project from someone else: pictures", "[.arrived-look]") {
    const char* dir = std::getenv("AVGEN_LOOK_DIR");
    if (dir == nullptr) {
        SKIP("AVGEN_LOOK_DIR is not set");
    }
    const fs::path out(dir);
    fs::create_directories(out);
    for (const bool light : {false, true}) {
        for (const int which : {1, 2, 3}) {
            Arrived a;
            a.open(a.make("Night Harbour", true));
            if (which == 2) {
                a.allow(0);
            }
            a.s.rig.inShow = which == 3;
            a.s.page.look.open(light);
            a.s.page.frames(20);
            a.s.page.look.save(out / (std::string(which == 1 ? "01-just-opened" : which == 2 ? "02-files-allowed" : "03-during-a-show") +
                                      (light ? "-light.png" : "-dark.png")));
        }
    }
}
