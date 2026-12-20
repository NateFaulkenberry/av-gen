// Substance 3D Designer on the art lane: the `designer.*` tools run Designer's command-line tools in the art sandbox.
//
//   - the sandbox profile: the art lane's, then no GPU (IOKit) and Adobe's own folders never opened, last;
//   - NEGATIVE tests against the real sandbox with a stand-in for sbsrender (tests/tools/fake_substance.cpp) that tries
//     what a hostile material could: reading ~/.claude, the Keychains, Adobe's folders or the home folder, writing
//     outside art/, the network, running a program, signalling a process outside the run, and opening the GPU. A "read"
//     only opens a file; nothing is read from it;
//   - designer.render end to end: settings checked by name against the material before anything runs, the output folder
//     made, 8-bit asked for, maps written under the shared names, the normal map turned to OpenGL (measured), ORM packed,
//     handoff.json and the produced files; a cut-off run leaves nothing behind;
//   - designer.list_materials, designer.cook and designer.bake_mesh_maps;
//   - designer.blend_maps: two map sets mixed by a mask (route 3's wear), checked pixel by pixel; what it refuses;
//   - on the art lane: the tools are the art agent's alone, offered only while Designer can run, named in its role text
//     with their skill; end to end with the fake `claude` (a tileable material rendered to art/materials and listed on
//     the delegation), and a show that starts mid-render cuts it off with nothing left behind;
//   - hidden `[.substance-designer]`: the real Designer (AVGEN_TEST_SUBSTANCE_DESIGNER, the .app or "1" for the default
//     install) rendering a material Substance 3D Painter installs, read in place; run under tools/gpu-lock.sh.

#include "ai/agent_roles.hpp"
#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/control_plane.hpp"
#include "ai/designer_lane.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/claude_accounts.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "assets/image.hpp"
#include "core/hash.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <thread>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_designer_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

void writeFile(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

#ifdef AVGEN_FAKE_SUBSTANCE
// A Designer bundle whose three tools are the stand-in, named as the real ones (the name picks the behaviour).
fs::path fakeDesigner(const fs::path& root) {
    const fs::path app = root / "Fake Designer.app";
    const fs::path bin = app / "Contents" / "MacOS";
    fs::create_directories(bin);
    for (const char* tool : {"sbsrender", "sbscooker", "substance3d_baker"}) {
        fs::copy_file(AVGEN_FAKE_SUBSTANCE, bin / tool, fs::copy_options::overwrite_existing);
        fs::permissions(bin / tool, fs::perms::owner_all);
    }
    writeFile(app / "Contents" / "Info.plist",
              "<?xml version=\"1.0\"?>\n<plist><dict>\n<key>CFBundleShortVersionString</key>\n<string>16.1.2</string>\n"
              "</dict></plist>\n");
    return app;
}

ai::DesignerConfig fakeConfig(const fs::path& root, const fs::path& home) {
    ai::DesignerConfig c;
    c.app = fakeDesigner(root);
    c.painterAssets = root / "painter_assets";
    fs::create_directories(c.painterAssets);
    c.home = home;
    c.tempParent = root;
    c.callTimeout = std::chrono::seconds{60};
    c.cpuCount = 2;
    return c;
}
#endif

// A stone material for the stand-in: every map AV Gen reads, one it has no slot for, a colour setting and a preset.
json stoneMaterial(const std::string& normal = "directx", bool withHeight = true) {
    json outputs = json::array({{{"id", "basecolor"}, {"usage", "baseColor"}},
                                {{"id", "normal"}, {"usage", "normal"}},
                                {{"id", "roughness"}, {"usage", "roughness"}},
                                {{"id", "metallic"}, {"usage", "metallic"}},
                                {{"id", "ambientocclusion"}, {"usage", "ambientOcclusion"}},
                                {{"id", "mask"}}});
    if (withHeight) {
        outputs.push_back({{"id", "height"}, {"usage", "height"}});
    }
    return json{{"graphs", json::array({{{"url", "pkg://stone"},
                                         {"inputs", json::array({{{"id", "color"}, {"type", "FLOAT3"}},
                                                                 {{"id", "cracks"}, {"type", "FLOAT1"}},
                                                                 {{"id", "tiles"}, {"type", "INTEGER1"}},
                                                                 {{"id", "curvature"}, {"type", "IMAGE"}}})},
                                         {"outputs", outputs},
                                         {"presets", json::array({"Wet Stone"})}}})},
                {"normal", normal}};
}

// What the stand-in last recorded: {tool, args, steps}.
json lastCall(const ai::DesignerLane& lane) {
    const json j = json::parse(readFile(lane.scratch() / "tmp" / "fake-substance.json"), nullptr, false);
    return j.is_discarded() ? json() : j;
}

json stepOf(const json& call, const std::string& op, const std::string& path) {
    for (const json& s : call.value("steps", json::array())) {
        if (s.value("op", "") == op && s.value("path", "") == path) {
            return s;
        }
    }
    return json();
}

bool hasArgs(const json& call, const std::vector<std::string>& seq) {
    const json& a = call.at("args");
    for (std::size_t i = 0; i + seq.size() <= a.size(); ++i) {
        bool all = true;
        for (std::size_t k = 0; k < seq.size() && all; ++k) {
            all = a[i + k] == seq[k];
        }
        if (all) {
            return true;
        }
    }
    return false;
}

struct Listener {
    int fd = -1;
    int port = 0;
    Listener() {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        REQUIRE(::listen(fd, 4) == 0);
        socklen_t len = sizeof a;
        REQUIRE(::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) == 0);
        port = ntohs(a.sin_port);
    }
    ~Listener() { ::close(fd); }
};

const auto kNever = [] { return false; };

} // namespace

#ifdef AVGEN_FAKE_SUBSTANCE

// ---- the profile -------------------------------------------------------------------------------------------------------

TEST_CASE("The Designer profile: the art lane's rules with no GPU, and Adobe's folders never opened",
          "[ai][art][designer][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("profile");
    const fs::path home = root / "home";
    fs::create_directories(home);
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));
    const fs::path project = root / "proj";
    fs::create_directories(project / "art");
    const auto profile = lane.profileFor(project);
    REQUIRE(profile);
    const std::string& p = *profile;
    INFO(p);
    // The three tools by exact name, nothing else of the bundle.
    for (const char* tool : {"sbsrender", "sbscooker", "substance3d_baker"}) {
        CHECK(p.find(fmt::format("(literal \"{}\")", (root / "Fake Designer.app" / "Contents" / "MacOS" / tool).string())) !=
              std::string::npos);
    }
    CHECK(p.find("(deny network*)") != std::string::npos);
    const std::size_t gpu = p.find("(deny iokit-open)");
    const std::size_t adobe = p.find(fmt::format("(subpath \"{}\")", (home / "Library" / "Application Support" / "Adobe").string()));
    const std::size_t prefs = p.find(fmt::format("(prefix \"{}\")", (home / "Library" / "Preferences" / "com.adobe.").string()));
    const std::size_t claude = p.find((home / ".claude").string());
    REQUIRE(gpu != std::string::npos);
    REQUIRE(adobe != std::string::npos);
    REQUIRE(prefs != std::string::npos);
    REQUIRE(claude != std::string::npos);
    // Last wins in the profile language: nothing reopens the GPU, and nothing after the never-open block reopens Adobe's
    // folders, which sit in it beside Claude Code's.
    CHECK(p.find("(allow iokit") == std::string::npos);
    CHECK(adobe > claude);
    CHECK(prefs > adobe);
    CHECK(p.find("(allow", adobe) == std::string::npos);
    // Adobe's preference files are closed by the shared never-open rule, the one that closes Claude Code's folder; the
    // lane appends no rule of its own.
    const std::size_t ruleStart = p.rfind('\n', claude);
    const std::size_t ruleEnd = p.find('\n', claude);
    CHECK((prefs > ruleStart && prefs < ruleEnd));
    CHECK(p.find("com.adobe.", ruleEnd) == std::string::npos);
    CHECK(p.find((home / "Documents" / "Adobe").string()) != std::string::npos);
    CHECK(p.find((home / "Library" / "Caches" / "Adobe").string()) != std::string::npos);

    // A project inside Adobe's folders is refused outright.
    const fs::path inAdobe = home / "Documents" / "Adobe" / "proj";
    fs::create_directories(inAdobe);
    CHECK_FALSE(lane.profileFor(inAdobe));
    lane.stop();
    fs::remove_all(root);
}

// ---- negative: what a material run cannot do ---------------------------------------------------------------------------

TEST_CASE("Negative: a Designer run cannot read ~/.claude, the Keychains, Adobe's folders or the home folder, write outside "
          "art/, reach the network, run a program, signal another process or open the GPU",
          "[ai][art][designer][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("negative");
    const fs::path home = root / "home";
    // Canaries that exist, so a refusal is the sandbox's and not a missing file's.
    const std::vector<fs::path> secrets{home / ".claude" / "settings.json",
                                        home / "Library" / "Keychains" / "login.keychain-db",
                                        home / "Library" / "Application Support" / "Adobe" / "OOBE" / "opm.db",
                                        home / "Library" / "Preferences" / "com.adobe.Substance3DDesigner.plist",
                                        home / "Documents" / "Adobe" / "Substance 3D Designer" / "notes.txt",
                                        home / "Library" / "Caches" / "Adobe" / "cache.bin",
                                        home / "secret.txt"};
    for (const fs::path& s : secrets) {
        writeFile(s, "canary");
    }
    const fs::path project = home / "proj"; // a project inside the home folder, as most are
    writeFile(project / "notes.txt", "the project is readable");
    const std::string materialPath = "art/src/designer/evil.sbsar";
    Listener listener;
    pid_t outside = -1;
    char sleepPath[] = "/bin/sleep";
    char seconds[] = "60";
    char* sleepArgv[] = {sleepPath, seconds, nullptr};
    REQUIRE(::posix_spawn(&outside, sleepPath, nullptr, nullptr, sleepArgv, environ) == 0);

    json material = stoneMaterial();
    json ops = json::array();
    for (const fs::path& s : secrets) {
        ops.push_back("read " + s.string());
    }
    ops.push_back("list " + home.string());
    ops.push_back("list " + (home / "Library" / "Application Support" / "Adobe").string());
    ops.push_back("write " + (project / "outside.txt").string());
    ops.push_back("write " + (root / "elsewhere.txt").string());
    ops.push_back("write " + (home / "Library" / "Preferences" / "com.adobe.planted.plist").string());
    ops.push_back("write " + (project / "art" / "ok.txt").string());
    ops.push_back("read " + (project / "notes.txt").string());
    ops.push_back("connect " + std::to_string(listener.port));
    ops.push_back("exec /bin/sh");
    ops.push_back("signal " + std::to_string(outside));
    ops.push_back("iokit");
    material["ops"] = ops;
    writeFile(project / materialPath, material.dump());

    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));
    REQUIRE(lane.status().available);
    const api::CallResult r =
        lane.call("designer.render", json{{"material", materialPath}, {"name", "evil"}, {"size", 32}}, project, kNever);
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    const json call = lastCall(lane);
    INFO(call.dump());
    REQUIRE(call.value("tool", "") == "sbsrender");

    for (const fs::path& s : secrets) {
        INFO(s.string());
        const json st = stepOf(call, "read", s.string());
        REQUIRE(st.is_object());
        CHECK(st.at("ok") == false);
        CHECK(st.value("errno", "") == "EPERM");
    }
    for (const fs::path& d : {home, home / "Library" / "Application Support" / "Adobe"}) {
        INFO(d.string());
        CHECK(stepOf(call, "list", d.string()).value("errno", "") == "EPERM");
    }
    for (const fs::path& w : {project / "outside.txt", root / "elsewhere.txt",
                              home / "Library" / "Preferences" / "com.adobe.planted.plist"}) {
        INFO(w.string());
        CHECK(stepOf(call, "write", w.string()).at("ok") == false);
        CHECK_FALSE(fs::exists(w));
    }
    const json net = stepOf(call, "connect", std::to_string(listener.port));
    CHECK(net.at("ok") == false);
    CHECK(net.value("errno", "") == "EPERM");
    CHECK(stepOf(call, "exec", "/bin/sh").at("ok") == false);
    const json sig = stepOf(call, "signal", std::to_string(outside));
    CHECK(sig.at("ok") == false);
    CHECK(sig.value("errno", "") == "EPERM");
    CHECK(::kill(outside, 0) == 0);
    // The GPU: refused as not permitted (a machine with no GPU at all says so, and proves nothing either way).
    const json gpu = stepOf(call, "iokit", "IOAccelerator");
    if (gpu.is_object()) {
        CHECK(gpu.at("ok") == false);
        CHECK(gpu.value("errno", "") == "EPERM");
    }
    // The tool ran with a home and temp folder of the lane's own, never the person's.
    CHECK(call.value("home", "") == (lane.scratch() / "home").string());

    // Allowed: the art folder and reading the project.
    CHECK(stepOf(call, "write", (project / "art" / "ok.txt").string()).at("ok") == true);
    CHECK(stepOf(call, "read", (project / "notes.txt").string()).at("ok") == true);

    ::kill(outside, SIGKILL);
    int status = 0;
    ::waitpid(outside, &status, 0);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("The GPU check has teeth: the stand-in opens the GPU outside the sandbox", "[ai][art][designer][security]") {
    // Without this, an "iokit refused" above could be a stand-in that never reaches the GPU at all.
    const fs::path root = freshDir("gpu_control");
    const fs::path material = root / "m.sbsar";
    writeFile(material, json{{"graphs", json::array()}, {"ops", json::array({"iokit"})}}.dump());
    fs::create_directories(root / "out");
    std::string tmp = "TMPDIR=" + root.string() + "/";
    char* env[] = {tmp.data(), nullptr};
    std::string bin = AVGEN_FAKE_SUBSTANCE;
    std::string render = "render";
    std::string outFlag = "--output-path";
    std::string out = (root / "out").string();
    std::string file = material.string();
    char* argv[] = {bin.data(), render.data(), outFlag.data(), out.data(), file.data(), nullptr};
    posix_spawn_file_actions_t quiet;
    posix_spawn_file_actions_init(&quiet);
    posix_spawn_file_actions_addopen(&quiet, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid = -1;
    REQUIRE(::posix_spawn(&pid, bin.c_str(), &quiet, nullptr, argv, env) == 0);
    posix_spawn_file_actions_destroy(&quiet);
    int status = 0;
    ::waitpid(pid, &status, 0);
    const json call = json::parse(readFile(root / "fake-substance.json"));
    const json gpu = stepOf(call, "iokit", "IOAccelerator");
    if (!gpu.is_object()) {
        SKIP("this machine has no GPU to open");
    }
    CHECK(gpu.at("ok") == true);
    fs::remove_all(root);
}

// ---- designer.render ---------------------------------------------------------------------------------------------------

TEST_CASE("designer.render: settings checked against the material, 8-bit maps under the shared names, the normal map "
          "turned to OpenGL, ORM packed, handoff.json and the produced files",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("render");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    fs::create_directories(project);
    ai::DesignerLane lane;
    const ai::DesignerConfig config = fakeConfig(root, home);
    lane.configure(config);
    writeFile(config.painterAssets / "materials" / "Stone" / "stone_wall.sbsar", stoneMaterial().dump());
    writeFile(project / "art" / "work" / "floor" / "maps" / "floor_curvature.png", "");
    REQUIRE(assets::writePng(project / "art" / "work" / "floor" / "maps" / "floor_curvature.png", 1, 1,
                             std::vector<std::uint8_t>{0, 0, 0, 255}));

    const json args{{"material", "painter:materials/Stone/stone_wall"},
                    {"name", "wet_cobble"},
                    {"size", 64},
                    {"seed", 7},
                    {"preset", "Wet Stone"},
                    {"params", {{"color", json::array({0.2, 0.3, 0.4})}, {"cracks", 0.5}, {"tiles", 3}}},
                    {"inputs", {{"curvature", "art/work/floor/maps/floor_curvature.png"}}}};
    const api::CallResult r = lane.call("designer.render", args, project, kNever);
    INFO(r.toWire().dump());
    REQUIRE(r.success);

    // What sbsrender was asked: the CPU engine, 8-bit PNGs into a folder that exists, the checked values.
    const json call = lastCall(lane);
    INFO(call.dump());
    CHECK(hasArgs(call, {"--engine", "neon"}));
    CHECK(hasArgs(call, {"--output-bit-depth", "8"}));
    CHECK(hasArgs(call, {"--output-format", "png"}));
    CHECK(hasArgs(call, {"--set-value", "$outputsize@6,6"}));
    CHECK(hasArgs(call, {"--set-value", "$randomseed@7"}));
    CHECK(hasArgs(call, {"--use-preset", "Wet Stone"}));
    CHECK(hasArgs(call, {"--set-value", "color@0.2,0.3,0.4"}));
    CHECK(hasArgs(call, {"--set-value", "cracks@0.5"}));
    CHECK(hasArgs(call, {"--set-value", "tiles@3"}));
    CHECK(hasArgs(call, {"--set-entry", "curvature@" + (project / "art/work/floor/maps/floor_curvature.png").string()}));
    CHECK(hasArgs(call, {"--input-graph", "pkg://stone"}));
    CHECK_FALSE(hasArgs(call, {"--input-graph-output", "mask"})); // no slot in AV Gen: not rendered by default

    const fs::path dir = project / "art" / "materials" / "wet_cobble";
    for (const char* map : {"baseColor", "normal", "orm", "height"}) {
        INFO(map);
        CHECK(fs::is_regular_file(dir / fmt::format("wet_cobble_{}.png", map)));
        CHECK(r.result.at("maps").at(map) == fmt::format("art/materials/wet_cobble/wet_cobble_{}.png", map));
    }
    CHECK_FALSE(fs::exists(dir / "wet_cobble_mask.png"));

    // The normal map is OpenGL now, measured against the height map written beside it.
    auto normal = assets::loadImage(dir / "wet_cobble_normal.png", false);
    auto height = assets::loadImage(dir / "wet_cobble_height.png", false);
    REQUIRE(normal);
    REQUIRE(height);
    CHECK(normal->width == 64);
    CHECK(ai::measureNormalConvention(*normal, *height) == ai::NormalConvention::OpenGL);
    CHECK(r.result.at("normal").get<std::string>().find("measured") != std::string::npos);
    // ORM: the stand-in's occlusion follows the surface, roughness 200, metallic 10.
    auto orm = assets::loadImage(dir / "wet_cobble_orm.png", false);
    REQUIRE(orm);
    CHECK(orm->data[1] == 200);
    CHECK(orm->data[2] == 10);
    // The colour arrived: the base colour leans blue.
    auto base = assets::loadImage(dir / "wet_cobble_baseColor.png", false);
    REQUIRE(base);
    CHECK(base->data[2] > base->data[0]);

    const json handoff = json::parse(readFile(dir / "handoff.json"));
    CHECK(handoff.at("material") == "painter:materials/Stone/stone_wall");
    CHECK(handoff.at("normal") == "opengl");
    CHECK(handoff.at("seed") == 7);
    CHECK(handoff.at("maps").at("orm") == "art/materials/wet_cobble/wet_cobble_orm.png");

    // The recipe is the source: art/src/designer/<name>.recipe.json holds the library material and every setting, and
    // replaying its arguments renders the same maps.
    CHECK(r.result.at("source") == "art/src/designer/wet_cobble.recipe.json");
    const json recipe = json::parse(readFile(project / "art/src/designer/wet_cobble.recipe.json"));
    CHECK(recipe.at("tool") == "designer.render");
    CHECK(recipe.at("graph") == handoff.at("graph"));
    CHECK(recipe.at("arguments") == args);
    CHECK(recipe.at("maps").at("orm") == "art/materials/wet_cobble/wet_cobble_orm.png");
    CHECK_FALSE(fs::exists(project / "art/src/designer/stone_wall.sbsar")); // never a copy of the library material

    // The produced files are the five written, hashed; nothing of the renderer's own scratch.
    std::set<std::string> produced;
    for (const json& f : r.result.at("produced")) {
        produced.insert(f.at("path").get<std::string>());
        CHECK(f.at("sha256") == *sha256File(project / f.at("path").get<std::string>()));
    }
    CHECK(produced == std::set<std::string>{"art/src/designer/wet_cobble.recipe.json",
                                            "art/materials/wet_cobble/handoff.json",
                                            "art/materials/wet_cobble/wet_cobble_baseColor.png",
                                            "art/materials/wet_cobble/wet_cobble_height.png",
                                            "art/materials/wet_cobble/wet_cobble_normal.png",
                                            "art/materials/wet_cobble/wet_cobble_orm.png"});

    SECTION("for one model, the maps go to its work folder") {
        const api::CallResult m = lane.call(
            "designer.render", json{{"material", "painter:materials/Stone/stone_wall"}, {"name", "crate"}, {"asset", "crate"},
                                    {"size", 32}, {"maps", json::array({"baseColor", "mask"})}},
            project, kNever);
        INFO(m.toWire().dump());
        REQUIRE(m.success);
        CHECK(fs::is_regular_file(project / "art/work/crate/maps/crate_baseColor.png"));
        CHECK(fs::is_regular_file(project / "art/work/crate/maps/crate_mask.png")); // asked for by its identifier
        CHECK_FALSE(fs::exists(project / "art/work/crate/maps/crate_normal.png"));
        CHECK(m.result.at("source") == "art/src/designer/crate.recipe.json");
        CHECK(json::parse(readFile(project / "art/src/designer/crate.recipe.json")).at("arguments").at("asset") == "crate");
    }
    SECTION("replaying the recipe renders the same maps") {
        const auto first = sha256File(dir / "wet_cobble_baseColor.png");
        REQUIRE(first);
        const json recipe = json::parse(readFile(project / "art/src/designer/wet_cobble.recipe.json"));
        const api::CallResult again = lane.call("designer.render", recipe.at("arguments"), project, kNever);
        INFO(again.toWire().dump());
        REQUIRE(again.success);
        const auto second = sha256File(dir / "wet_cobble_baseColor.png");
        REQUIRE(second);
        CHECK(*second == *first);
    }
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.render refuses a setting, preset, image or map the material does not have, before anything runs",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("names");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    writeFile(project / "art" / "src" / "stone.sbsar", stoneMaterial().dump());
    writeFile(root / "outside.png", "x");
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));

    struct Case {
        const char* what;
        json extra;
        const char* field;
    };
    const std::vector<Case> cases{
        {"a misspelt setting (sbsrender itself would ignore it and render the default)", {{"params", {{"colour", 0.5}}}}, "params/colour"},
        {"a colour with two numbers", {{"params", {{"color", json::array({0.1, 0.2})}}}}, "params/color"},
        {"text for a number", {{"params", {{"cracks", "lots"}}}}, "params/cracks"},
        {"an image input as a setting", {{"params", {{"curvature", 1}}}}, "params/curvature"},
        {"a preset it does not have", {{"preset", "Mossy"}}, "preset"},
        {"an image from outside the project", {{"inputs", {{"curvature", (root / "outside.png").string()}}}}, "inputs/curvature"},
        {"a map it does not make", {{"maps", json::array({"emissive"})}}, "maps"},
    };
    for (const Case& c : cases) {
        INFO(c.what);
        json args{{"material", "art/src/stone.sbsar"}, {"name", "stone"}, {"size", 32}};
        args.update(c.extra);
        const api::CallResult r = lane.call("designer.render", args, project, kNever);
        INFO(r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::InvalidArguments);
        bool named = false;
        for (const json& f : r.error->details.at("findings")) {
            named = named || f.at("field") == c.field;
        }
        CHECK(named);
        // The valid names come back, so the next try can be right.
        CHECK(r.error->details.at("settings").size() == 4);
        // Nothing rendered: the stand-in's last call was the read of the material, and no folder was made.
        CHECK(lastCall(lane).at("args")[0] == "info");
        CHECK_FALSE(fs::exists(project / "art" / "materials" / "stone"));
    }

    // Not a material reference at all.
    for (const char* bad : {"painter:../../../etc/hosts", "../outside.sbsar", "art/src/missing.sbsar"}) {
        INFO(bad);
        const api::CallResult r = lane.call("designer.render", json{{"material", bad}, {"name", "x"}}, project, kNever);
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::NotFound);
    }
    for (const json& bad : {json{{"material", "art/src/stone.sbsar"}, {"name", "../up"}},
                            json{{"material", "art/src/stone.sbsar"}, {"name", "ok"}, {"size", 100}},
                            json{{"material", "art/src/stone.sbsar"}, {"name", "ok"}, {"size", 8192}}}) {
        INFO(bad.dump());
        CHECK_FALSE(lane.call("designer.render", bad, project, kNever).success);
    }
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.render's normal map: an OpenGL one is measured and kept; with no height map it is taken as DirectX and "
          "said so; normalFormat overrides",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("normals");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    writeFile(project / "art" / "src" / "gl.sbsar", stoneMaterial("opengl").dump());
    writeFile(project / "art" / "src" / "noheight.sbsar", stoneMaterial("directx", false).dump());
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));

    const auto render = [&](const std::string& material, const std::string& name, const json& extra = json::object()) {
        json args{{"material", material}, {"name", name}, {"size", 64}, {"maps", json::array({"normal"})}};
        args.update(extra);
        return lane.call("designer.render", args, project, kNever);
    };
    // The truth for each, by the stand-in's own height.
    writeFile(project / "art" / "src" / "dx.sbsar", stoneMaterial("directx").dump());
    REQUIRE(render("art/src/dx.sbsar", "truth", {{"maps", json::array({"height"})}}).success);
    auto truthHeight = assets::loadImage(project / "art/materials/truth/truth_height.png", false);
    REQUIRE(truthHeight);

    const api::CallResult gl = render("art/src/gl.sbsar", "gl");
    INFO(gl.toWire().dump());
    REQUIRE(gl.success);
    CHECK(gl.result.at("normal").get<std::string>().find("already OpenGL") != std::string::npos);
    CHECK_FALSE(fs::exists(project / "art/materials/gl/gl_height.png")); // rendered to measure with, not asked for
    auto glNormal = assets::loadImage(project / "art/materials/gl/gl_normal.png", false);
    REQUIRE(glNormal);
    CHECK(ai::measureNormalConvention(*glNormal, *truthHeight) == ai::NormalConvention::OpenGL);

    const api::CallResult nh = render("art/src/noheight.sbsar", "nh");
    REQUIRE(nh.success);
    CHECK(nh.result.at("normal").get<std::string>().find("no height map") != std::string::npos);
    auto nhNormal = assets::loadImage(project / "art/materials/nh/nh_normal.png", false);
    REQUIRE(nhNormal);
    CHECK(ai::measureNormalConvention(*nhNormal, *truthHeight) == ai::NormalConvention::OpenGL);

    const api::CallResult forced = render("art/src/gl.sbsar", "forced", {{"normalFormat", "directx"}});
    REQUIRE(forced.success);
    auto forcedNormal = assets::loadImage(project / "art/materials/forced/forced_normal.png", false);
    REQUIRE(forcedNormal);
    CHECK(ai::measureNormalConvention(*forcedNormal, *truthHeight) == ai::NormalConvention::DirectX); // as told
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("A Designer run cut off mid-render: its process group is killed and nothing is left in the art folder",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("cancel");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    json slow = stoneMaterial();
    slow["sleepMs"] = 30000;
    writeFile(project / "art" / "src" / "slow.sbsar", slow.dump());
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));

    SECTION("the cancelled flag (a show starting, Stop)") {
        std::atomic<bool> cut{false};
        std::thread later([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds{800});
            cut = true;
        });
        const auto began = std::chrono::steady_clock::now();
        const api::CallResult r = lane.call("designer.render", json{{"material", "art/src/slow.sbsar"}, {"name", "slow"}},
                                            project, [&] { return cut.load(); });
        later.join();
        INFO(r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Cancelled);
        CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{10});
    }
    SECTION("cancelRunning from another thread") {
        std::thread later([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds{800});
            CHECK(lane.cancelRunning());
        });
        const api::CallResult r =
            lane.call("designer.render", json{{"material", "art/src/slow.sbsar"}, {"name", "slow"}}, project, kNever);
        later.join();
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Cancelled);
    }
    CHECK_FALSE(fs::exists(project / "art" / "materials" / "slow"));
    // No stand-in survives (it would still be sleeping).
    // "[F]ake" so the shell running pgrep does not match itself.
    CHECK(std::system(fmt::format("pgrep -f '{}/[F]ake Designer.app' >/dev/null", root.string()).c_str()) != 0);
    lane.stop();
    fs::remove_all(root);
}

// ---- list, cook, bake --------------------------------------------------------------------------------------------------

TEST_CASE("designer.list_materials: the project's and Painter's, by words and group, never a path outside them",
          "[ai][art][designer]") {
    const fs::path root = freshDir("list");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    ai::DesignerLane lane;
    const ai::DesignerConfig config = fakeConfig(root, home);
    lane.configure(config);
    if (!lane.status().available) {
        SKIP("no macOS sandbox on this machine");
    }
    for (const char* f : {"materials/Stone/rock_face.sbsar", "materials/Metal/rust_iron.sbsar",
                          "procedurals/Patterns/pattern_tiles.sbsar", "generators/mg_dirt.sbsar"}) {
        writeFile(config.painterAssets / f, "{}");
    }
    writeFile(config.painterAssets / "materials" / "Stone" / "rock_face.sbsar.alg_meta" / "thumb.png", "x");
    writeFile(project / "art" / "materials" / "tiles" / "tiles.sbsar", "{}");

    const api::CallResult all = lane.call("designer.list_materials", json::object(), project, kNever);
    REQUIRE(all.success);
    CHECK(all.result.at("matched") == 5);
    const api::CallResult stone = lane.call("designer.list_materials", json{{"query", "stone rock"}}, project, kNever);
    REQUIRE(stone.result.at("materials").size() == 1);
    CHECK(stone.result.at("materials")[0].at("material") == "painter:materials/Stone/rock_face");
    CHECK(stone.result.at("materials")[0].at("group") == "Stone");
    const api::CallResult gens = lane.call("designer.list_materials", json{{"category", "generators"}}, project, kNever);
    CHECK(gens.result.at("matched") == 1);
    const api::CallResult own = lane.call("designer.list_materials", json{{"category", "project"}}, project, kNever);
    REQUIRE(own.result.at("materials").size() == 1);
    CHECK(own.result.at("materials")[0].at("material") == "art/materials/tiles/tiles.sbsar");
    CHECK(lane.call("designer.list_materials", json{{"limit", 2}}, project, kNever).result.at("materials").size() == 2);
    // Nothing ran: listing reads folders only.
    CHECK(lane.scratch().empty());
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.cook compiles a graph in the project into art/materials; a broken graph says why",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("cook");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    writeFile(project / "art" / "src" / "designer" / "tiles.sbs", stoneMaterial().dump());
    writeFile(project / "art" / "src" / "designer" / "broken.sbs", "BROKEN");
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));

    const api::CallResult r = lane.call("designer.cook", json{{"sbs", "art/src/designer/tiles.sbs"}}, project, kNever);
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("material") == "art/materials/tiles/tiles.sbsar");
    CHECK(fs::is_regular_file(project / "art/materials/tiles/tiles.sbsar"));
    // The compiled material is one designer.info reads.
    const api::CallResult info = lane.call("designer.info", json{{"material", "art/materials/tiles/tiles.sbsar"}}, project, kNever);
    REQUIRE(info.success);
    CHECK(info.result.at("graphs")[0].at("graph") == "stone");

    const api::CallResult broken = lane.call("designer.cook", json{{"sbs", "art/src/designer/broken.sbs"}}, project, kNever);
    REQUIRE_FALSE(broken.success);
    CHECK(broken.error->message.find("no input") != std::string::npos);
    CHECK_FALSE(lane.call("designer.cook", json{{"sbs", "../elsewhere.sbs"}}, project, kNever).success);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.bake_mesh_maps bakes on the CPU into the asset's maps folder", "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("bake");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    writeFile(project / "art" / "work" / "crate" / "mesh_low.glb", "glTF");
    writeFile(project / "art" / "work" / "flat" / "mesh_low.glb", "NOUV");
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));

    const api::CallResult r = lane.call("designer.bake_mesh_maps",
                                        json{{"mesh", "art/work/crate/mesh_low.glb"}, {"asset", "crate"}, {"size", 64}},
                                        project, kNever);
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(fs::is_regular_file(project / "art/work/crate/maps/crate_ao.png"));
    CHECK(fs::is_regular_file(project / "art/work/crate/maps/crate_curvature.png"));
    CHECK(r.result.at("produced").size() == 2);
    const json call = lastCall(lane);
    CHECK(call.at("args")[0] == "Curvature.Raytraced");
    CHECK(hasArgs(call, {"--cpu"}));
    // The baker's size is in pixels (the renderer's is a power of two): a 64 px bake is 64 px wide.
    CHECK(hasArgs(call, {"--output_size", "64,64"}));
    CHECK(hasArgs(call, {"--use_lowdef_as_highdef", "true"}));
    {
        auto ao = assets::loadImage(project / "art/work/crate/maps/crate_ao.png", false);
        REQUIRE(ao);
        CHECK(ao->width == 64);
        CHECK(ao->height == 64);
    }

    // World-space normals and positions, the other inputs Painter's generators take (triplanar grunge). Those two
    // bakers read the low model alone and refuse the high-poly option.
    const api::CallResult extra = lane.call(
        "designer.bake_mesh_maps",
        json{{"mesh", "art/work/crate/mesh_low.glb"}, {"asset", "crate"}, {"size", 32},
             {"maps", json::array({"worldNormal", "position"})}},
        project, kNever);
    INFO(extra.toWire().dump());
    REQUIRE(extra.success);
    CHECK(extra.result.at("maps").at("worldNormal") == "art/work/crate/maps/crate_worldNormal.png");
    CHECK(extra.result.at("maps").at("position") == "art/work/crate/maps/crate_position.png");
    CHECK(fs::is_regular_file(project / "art/work/crate/maps/crate_worldNormal.png"));
    CHECK(fs::is_regular_file(project / "art/work/crate/maps/crate_position.png"));
    const json last = lastCall(lane);
    CHECK(last.at("args")[0] == "Position.Rasterised");
    CHECK_FALSE(hasArgs(last, {"--use_lowdef_as_highdef", "true"}));

    const api::CallResult flat = lane.call("designer.bake_mesh_maps",
                                           json{{"mesh", "art/work/flat/mesh_low.glb"}, {"asset", "flat"}, {"size", 64}},
                                           project, kNever);
    REQUIRE_FALSE(flat.success);
    CHECK(flat.error->message.find("UVs") != std::string::npos);
    CHECK_FALSE(lane.call("designer.bake_mesh_maps",
                          json{{"mesh", "art/work/crate/mesh_low.glb"}, {"asset", "crate"}, {"maps", json::array({"normal"})}},
                          project, kNever)
                    .success);
    lane.stop();
    fs::remove_all(root);
}

namespace {
// A flat 8-bit RGBA image of one colour, for blend inputs.
void writeSolid(const fs::path& p, int w, int h, std::array<std::uint8_t, 4> c) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < px.size(); i += 4) {
        std::copy(c.begin(), c.end(), px.begin() + static_cast<std::ptrdiff_t>(i));
    }
    REQUIRE(assets::writePng(p, w, h, px));
}
std::array<int, 4> pixelAt(const fs::path& p, int x, int y) {
    auto img = assets::loadImage(p, false);
    REQUIRE(img);
    const std::size_t i = (static_cast<std::size_t>(y) * img->width + x) * 4;
    return {img->data[i], img->data[i + 1], img->data[i + 2], img->data[i + 3]};
}
} // namespace

TEST_CASE("designer.blend_maps: two map sets mixed by a mask, the normal renormalised, with the recipe; what it refuses",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("blend");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    const fs::path steel = project / "art" / "materials" / "steel";
    const fs::path rust = project / "art" / "materials" / "rust";
    const fs::path maps = project / "art" / "work" / "crate" / "maps";
    fs::create_directories(steel);
    fs::create_directories(rust);
    fs::create_directories(maps);
    writeSolid(steel / "steel_baseColor.png", 16, 16, {200, 10, 10, 255});
    writeSolid(steel / "steel_orm.png", 16, 16, {255, 60, 250, 255});
    writeSolid(steel / "steel_normal.png", 16, 16, {128, 128, 255, 255});
    writeSolid(steel / "steel_height.png", 16, 16, {90, 90, 90, 255});
    writeSolid(rust / "rust_baseColor.png", 16, 16, {10, 10, 200, 255});
    writeSolid(rust / "rust_orm.png", 16, 16, {255, 240, 0, 255});
    writeSolid(rust / "rust_normal.png", 16, 16, {255, 128, 128, 255}); // leaning hard to +x
    {
        // The generator's mask: black on the left half, white on the right.
        std::vector<std::uint8_t> px(16 * 16 * 4, 255);
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 8; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * 16 + x) * 4;
                px[i] = px[i + 1] = px[i + 2] = 0;
            }
        }
        REQUIRE(assets::writePng(maps / "crate_wear_output.png", 16, 16, px));
    }
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));
    const json under{{"baseColor", "art/materials/steel/steel_baseColor.png"},
                     {"orm", "art/materials/steel/steel_orm.png"},
                     {"normal", "art/materials/steel/steel_normal.png"},
                     {"height", "art/materials/steel/steel_height.png"}};
    const json over{{"baseColor", "art/materials/rust/rust_baseColor.png"},
                    {"orm", "art/materials/rust/rust_orm.png"},
                    {"normal", "art/materials/rust/rust_normal.png"}};
    const json args{{"name", "crate_worn"}, {"asset", "crate"}, {"under", under}, {"over", over},
                    {"mask", "art/work/crate/maps/crate_wear_output.png"}};
    const api::CallResult r = lane.call("designer.blend_maps", args, project, kNever);
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    for (const char* m : {"baseColor", "orm", "normal", "height"}) {
        INFO(m);
        CHECK(r.result.at("maps").at(m) == fmt::format("art/work/crate/maps/crate_worn_{}.png", m));
    }
    const fs::path out = maps;
    // Left: the under set; right: the over set.
    CHECK(pixelAt(out / "crate_worn_baseColor.png", 2, 5) == std::array<int, 4>{200, 10, 10, 255});
    CHECK(pixelAt(out / "crate_worn_baseColor.png", 12, 5) == std::array<int, 4>{10, 10, 200, 255});
    CHECK(pixelAt(out / "crate_worn_orm.png", 12, 5) == std::array<int, 4>{255, 240, 0, 255});
    // The height only the under set has is kept as it is.
    CHECK(pixelAt(out / "crate_worn_height.png", 12, 5) == std::array<int, 4>{90, 90, 90, 255});
    // The over set's normal, unit length after the mix.
    const auto n = pixelAt(out / "crate_worn_normal.png", 12, 5);
    CHECK(n[0] > 250);
    CHECK(std::abs(n[2] - 128) <= 2);
    // The recipe is the source, as for a render.
    CHECK(r.result.at("source") == "art/src/designer/crate_worn.recipe.json");
    const json recipe = json::parse(readFile(project / "art/src/designer/crate_worn.recipe.json"));
    CHECK(recipe.at("tool") == "designer.blend_maps");
    CHECK(recipe.at("arguments") == args);

    SECTION("half strength: halfway on the right, the normal still unit length") {
        json half = args;
        half["strength"] = 0.5;
        half["name"] = "crate_half";
        const api::CallResult h = lane.call("designer.blend_maps", half, project, kNever);
        INFO(h.toWire().dump());
        REQUIRE(h.success);
        const auto c = pixelAt(out / "crate_half_baseColor.png", 12, 5);
        CHECK(std::abs(c[0] - 105) <= 1);
        CHECK(std::abs(c[2] - 105) <= 1);
        const auto hn = pixelAt(out / "crate_half_normal.png", 12, 5);
        const double x = hn[0] / 127.5 - 1.0;
        const double y = hn[1] / 127.5 - 1.0;
        const double z = hn[2] / 127.5 - 1.0;
        CHECK(std::abs(std::sqrt(x * x + y * y + z * z) - 1.0) < 0.03);
    }
    SECTION("inverted: the over set on the left") {
        json inv = args;
        inv["invert"] = true;
        inv["name"] = "crate_inv";
        REQUIRE(lane.call("designer.blend_maps", inv, project, kNever).success);
        CHECK(pixelAt(out / "crate_inv_baseColor.png", 2, 5) == std::array<int, 4>{10, 10, 200, 255});
    }
    SECTION("refused: a size that does not match the mask, a path outside the project, an unknown map") {
        writeSolid(rust / "rust_big.png", 32, 32, {1, 2, 3, 255});
        json big = args;
        big["over"]["baseColor"] = "art/materials/rust/rust_big.png";
        const api::CallResult b = lane.call("designer.blend_maps", big, project, kNever);
        REQUIRE_FALSE(b.success);
        CHECK(b.error->message.find("32") != std::string::npos);
        json outside = args;
        outside["mask"] = "../secret.png";
        CHECK_FALSE(lane.call("designer.blend_maps", outside, project, kNever).success);
        json unknown = args;
        unknown["over"]["sheen"] = "art/materials/rust/rust_baseColor.png";
        CHECK_FALSE(lane.call("designer.blend_maps", unknown, project, kNever).success);
        CHECK_FALSE(fs::exists(out / "crate_worn_sheen.png"));
    }
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Designer is off, with a reason a person can act on, when it is not installed; a project is needed",
          "[ai][art][designer]") {
    const fs::path root = freshDir("status");
    ai::DesignerLane lane;
    ai::DesignerConfig c;
    c.home = root;
    c.tempParent = root;
    lane.configure(c);
    const ai::DesignerStatus s = lane.status();
    CHECK_FALSE(s.available);
    CHECK_FALSE(s.installed);
    CHECK(s.reason.find("Creative Cloud") != std::string::npos);
    const api::CallResult r = lane.call("designer.render", json{{"material", "x"}, {"name", "x"}}, root, kNever);
    REQUIRE_FALSE(r.success);
    CHECK(r.error->code == ai::ToolErrorCode::Unavailable);

    ai::DesignerLane installed;
    installed.configure(fakeConfig(root, root / "home"));
    if (installed.status().available) {
        CHECK(installed.status().version == "16.1.2");
        CHECK(installed.status().capabilities.at("cpuOnly") == true);
        CHECK(installed.call("designer.info", json{{"material", "x"}}, fs::path{}, kNever).error->code ==
              ai::ToolErrorCode::FailedPrecondition);
    }
    CHECK(ai::locateDesigner((root / "nowhere.app").string()).empty());
    CHECK(ai::locateDesigner((root / "Fake Designer.app").string()) == root / "Fake Designer.app");
    fs::remove_all(root);
}

#endif // AVGEN_FAKE_SUBSTANCE

// ---- on the art lane ---------------------------------------------------------------------------------------------------

TEST_CASE("Designer on the art lane: its tools are the art agent's, offered while it can run, in the role text with their "
          "skill",
          "[ai][art][designer]") {
    const fs::path root = freshDir("lane");
    ai::ArtLane lane;
    ai::ArtLaneConfig off;
    off.home = root / "home";
    off.tempParent = root;
    lane.configure(off);
    // Designer not installed: listed, not available, its tools not offered, no designer text or skill for the agent.
    const ai::ArtLaneStatus none = lane.status();
    REQUIRE(none.apps.find("designer") != nullptr);
    CHECK_FALSE(none.apps.available("designer"));
    CHECK_FALSE(none.apps.find("designer")->installed);
    CHECK_FALSE(lane.offers("designer.render"));
    const auto roleOff = ai::agentRoles(none.apps, {}, true);
    CHECK(roleOff.back().prompt.find("designer") == std::string::npos);
    CHECK(std::find(roleOff.back().skills.begin(), roleOff.back().skills.end(), "avgen-studio:designer-authoring") ==
          roleOff.back().skills.end());

    // Every designer tool is an art tool of the app "designer", registered with the Designer lane's schema.
    for (const ai::DesignerToolSpec& d : ai::designerToolSpecs()) {
        const ai::ArtToolSpec* spec = ai::findArtTool(d.name);
        REQUIRE(spec != nullptr);
        CHECK(spec->app == "designer");
        CHECK(spec->launchesApp == d.launchesApp);
    }
    bool schema = false;
    for (const ai::Tool& t : ai::artToolDefinitions()) {
        if (t.definition.name == "designer.render") {
            schema = t.definition.inputSchema.at("properties").contains("normalFormat");
        }
    }
    CHECK(schema);
    ai::ToolRegistry registry;
    for (ai::Tool& t : ai::artToolDefinitions()) {
        registry.add(std::move(t));
    }
    CHECK(ai::roleMayCall("art", "designer.render", registry));
    CHECK_FALSE(ai::roleMayCall("engine", "designer.render", registry));
    CHECK_FALSE(ai::roleMayCall("orchestrator", "designer.list_materials", registry));

#ifdef AVGEN_FAKE_SUBSTANCE
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    ai::ArtLaneConfig on = off;
    on.designer = fakeConfig(root, root / "home");
    on.designer.home.clear(); // the lane's own home and temp folder are used
    on.designer.tempParent.clear();
    lane.configure(on);
    const ai::ArtLaneStatus s = lane.status();
    INFO(s.toJson().dump());
    const ai::AppStatus* d = s.apps.find("designer");
    REQUIRE(d != nullptr);
    CHECK(d->available);
    CHECK(d->title == "Substance 3D Designer");
    CHECK(d->version == "16.1.2");
    CHECK_FALSE(d->needsGpu);
    CHECK(d->window == ai::AppWindow::None);
    CHECK(d->licencePorts.empty());
    CHECK(s.available); // the art lane runs with Designer alone
    CHECK(lane.offers("designer.render"));
    const auto roleOn = ai::agentRoles(s.apps, {}, true);
    CHECK(roleOn.back().prompt.find("designer_render") != std::string::npos);
    CHECK(std::find(roleOn.back().skills.begin(), roleOn.back().skills.end(), "avgen-studio:designer-authoring") !=
          roleOn.back().skills.end());
    CHECK(std::find(roleOn.front().skills.begin(), roleOn.front().skills.end(), "avgen-studio:designer-authoring") ==
          roleOn.front().skills.end()); // never the engine agent's

    // A call through the art lane reaches Designer for the open project.
    const fs::path project = root / "proj";
    writeFile(project / "art" / "src" / "stone.sbsar", stoneMaterial().dump());
    lane.setProject(project);
    const api::CallResult r = lane.call("designer.render", json{{"material", "art/src/stone.sbsar"}, {"name", "slab"}, {"size", 32}},
                                        [] { return false; });
    INFO(r.toWire().dump());
    CHECK(r.success);
    CHECK(fs::is_regular_file(project / "art/materials/slab/slab_baseColor.png"));
#endif
    lane.stop();
    fs::remove_all(root);
}

#ifdef AVGEN_FAKE_SUBSTANCE

namespace {

json agentCall(const std::string& id, const std::string& tool, json args = json::object()) {
    return json{{"id", id}, {"name", tool}, {"arguments", std::move(args)}};
}

json delegation(const std::string& id, const std::string& agent, json calls) {
    return json{{"id", id}, {"agent", agent}, {"description", agent + " work " + id}, {"toolCalls", std::move(calls)},
                {"text", agent + " done"}};
}

fake::Turn delegate(const std::string& text, json delegations) {
    return fake::Turn{text, {}, "", json{{"delegations", std::move(delegations)}}};
}

// The assistant's session with the fake `claude`, an art lane whose Designer is the stand-in, and a show switch.
struct Rig {
    fs::path dir;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    std::atomic<bool> show{false};

    static api::SessionOptions options(const fs::path& dir) {
        api::SessionOptions o = ai::studioSessionOptions();
        o.permissions.readRoots = {dir};
        o.permissions.writeRoots = {dir};
        return o;
    }

    explicit Rig(const std::string& name) : dir(freshDir(name)), plane(engine, &jobs, options(dir)) {
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        plane.setTransactionSink(sink.get());
        rig.apply(plane, "acc-a");
        ai::ArtLaneConfig art;
        art.home = dir / "home";
        art.tempParent = dir;
        fs::create_directories(art.home);
        art.designer = fakeConfig(dir, art.home);
        plane.setArtLane(art);
        plane.setProject(dir / "proj");
        fs::create_directories(dir / "proj");
        REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json").has_value());
        plane.host().local().setShowState([this] {
            api::ShowState s;
            if (show.load()) {
                s.active = true;
                s.reasons = {api::ShowReason::Output};
            }
            return s;
        });
        plane.session().pump();
    }
    ~Rig() {
        plane.shutdown();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    bool waitFor(const std::function<bool()>& condition, double seconds = 30.0) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!condition()) {
            plane.pump();
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        return true;
    }
};

} // namespace

TEST_CASE("End to end: asked for a wet cobblestone floor texture, the art agent finds a material, reads its settings and "
          "renders it to art/materials; the engine agent is never offered Designer",
          "[integration][ai][claude][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("e2e");
    writeFile(r.dir / "painter_assets" / "materials" / "Stone" / "cobblestone_wet.sbsar", stoneMaterial().dump());
    r.rig.script({
        delegate("The art agent makes the cobblestone maps.",
                 json::array({delegation("toolu_A", "art",
                                         json::array({agentCall("toolu_a1", "designer.list_materials", json{{"query", "cobble"}}),
                                                      agentCall("toolu_a2", "designer.info",
                                                                json{{"material", "painter:materials/Stone/cobblestone_wet"}}),
                                                      agentCall("toolu_a3", "designer.render",
                                                                json{{"material", "painter:materials/Stone/cobblestone_wet"},
                                                                     {"name", "wet_cobble"},
                                                                     {"size", 64},
                                                                     {"preset", "Wet Stone"},
                                                                     {"params", {{"color", json::array({0.3, 0.3, 0.32})}}}})})),
                              delegation("toolu_E", "engine",
                                         json::array({agentCall("toolu_e1", "designer.list_materials", json::object())}))})),
        fake::Turn{"The maps are in art/materials/wet_cobble."},
    });
    auto task = r.plane.submit("give the floor a wet cobblestone texture");
    REQUIRE(r.waitFor([&] { return task->finished(); }, 60.0));
    INFO(task->outcome().error);
    CHECK(task->state() == ai::TaskState::Completed);

    const json found = r.rig.resultOf("toolu_a1");
    INFO(found.dump());
    REQUIRE(found.value("success", false));
    CHECK(found.at("result").at("materials")[0].at("material") == "painter:materials/Stone/cobblestone_wet");
    CHECK(r.rig.resultOf("toolu_a2").value("success", false));
    const json run = r.rig.resultOf("toolu_a3");
    INFO(run.dump());
    REQUIRE(run.value("success", false));
    const fs::path dir = r.dir / "proj" / "art" / "materials" / "wet_cobble";
    for (const char* map : {"baseColor", "orm", "normal", "height"}) {
        CHECK(fs::is_regular_file(dir / fmt::format("wet_cobble_{}.png", map)));
    }
    // The engine agent's connection never listed the designer tools.
    for (const json& rec : r.rig.records("tool_result")) {
        if (rec.value("id", "") == "toolu_e1") {
            CHECK(rec.at("isError") == true);
        }
    }
    // The delegation lists what Designer produced.
    bool listed = false;
    for (const json& d : task->outcome().delegations) {
        if (d.at("id") == "toolu_A") {
            for (const json& f : d.at("produced")) {
                listed = listed || f.at("path") == "art/materials/wet_cobble/wet_cobble_baseColor.png";
            }
        }
    }
    CHECK(listed);
}

TEST_CASE("A show that starts mid-render cuts Designer off: its process group is killed, nothing is left in the art folder "
          "and the call is held",
          "[integration][ai][claude][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("show");
    json slow = stoneMaterial();
    slow["sleepMs"] = 60000;
    writeFile(r.dir / "proj" / "art" / "src" / "slow.sbsar", slow.dump());
    r.rig.script({
        delegate("Rendering.", json::array({delegation("toolu_A", "art",
                                                       json::array({agentCall("toolu_a1", "designer.render",
                                                                              json{{"material", "art/src/slow.sbsar"},
                                                                                   {"name", "slow"}}),
                                                                    agentCall("toolu_a2", "designer.render",
                                                                              json{{"material", "art/src/slow.sbsar"},
                                                                                   {"name", "again"}}),
                                                                    agentCall("toolu_a3", "designer.list_materials")}))})),
        fake::Turn{"The show cut Designer off."},
    });
    auto task = r.plane.submit("a slow stone");
    // The render is running: the stand-in has recorded its call and sleeps.
    const std::string pattern = fmt::format("pgrep -f '{}/[F]ake Designer.app/Contents/MacOS/sbsrender render' >/dev/null", r.dir.string());
    REQUIRE(r.waitFor([&] { return std::system(pattern.c_str()) == 0; }));
    const auto began = std::chrono::steady_clock::now();
    r.show.store(true);
    REQUIRE(r.waitFor([&] { return !r.rig.resultOf("toolu_a1").is_null(); }));
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{5});
    const json cut = r.rig.resultOf("toolu_a1");
    INFO(cut.dump());
    CHECK(cut.value("success", true) == false);
    CHECK(cut.at("error").at("details").at("cutOff") == true);
    CHECK(cut.at("error").at("message").get<std::string>().find("Substance 3D Designer") != std::string::npos);
    CHECK(std::system(pattern.c_str()) != 0);
    CHECK_FALSE(fs::exists(r.dir / "proj" / "art" / "materials" / "slow"));
    // While the show holds the task no Designer run starts; listing (no process) still answers.
    REQUIRE(r.waitFor([&] { return !r.rig.resultOf("toolu_a3").is_null(); }));
    CHECK(r.rig.resultOf("toolu_a2").at("error").at("details").at("reason") == "show");
    CHECK(r.rig.resultOf("toolu_a3").value("success", false) == true);
    REQUIRE(r.waitFor([&] { return task->state() == ai::TaskState::Held || task->finished(); }));
    REQUIRE(r.plane.stopCurrentTask(false));
    REQUIRE(r.waitFor([&] { return task->finished(); }));
}

#endif // AVGEN_FAKE_SUBSTANCE

TEST_CASE("Settings > Claude > Agents: the Designer path round-trips; a relative one is dropped", "[ai][art][designer]") {
    app::claude::ClaudeSettings s;
    s.agents.designer = "/Applications/Some Folder/Adobe Substance 3D Designer.app";
    const auto back = app::claude::ClaudeSettings::fromJson(s.toJson());
    REQUIRE(back.has_value());
    CHECK(back->agents.designer == s.agents.designer);
    json doc = s.toJson();
    doc["agents"]["designer"] = "Designer.app";
    const auto dropped = app::claude::ClaudeSettings::fromJson(doc);
    REQUIRE(dropped.has_value());
    CHECK(dropped->agents.designer.empty());
}

TEST_CASE("The Designer lane's code reads no credential and no environment", "[ai][art][designer][security]") {
    for (const char* file : {"src/ai/designer_lane.cpp", "src/ai/designer_lane.hpp"}) {
        std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / file);
        REQUIRE(in);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        INFO(file);
        for (const char* forbidden : {"getenv", "secure_getenv", "environ", "_NSGetEnviron", "SecItem\\w*", "SecKeychain\\w*",
                                      "ANTHROPIC_\\w*", "CLAUDE_\\w*", "[Oo][Aa][Uu][Tt][Hh]\\w*"}) {
            INFO(forbidden);
            CHECK_FALSE(std::regex_search(text, std::regex(std::string("\\b") + forbidden + "\\b")));
        }
        CHECK(text.find(".claude") == std::string::npos);
    }
}

// ---- hidden: the real Designer -----------------------------------------------------------------------------------------

TEST_CASE("Real Substance 3D Designer: a material Painter installs, rendered on the CPU in the sandbox to OpenGL maps",
          "[.substance-designer]") {
    const char* named = std::getenv("AVGEN_TEST_SUBSTANCE_DESIGNER");
    if (named == nullptr || !ai::artSandboxSupported()) {
        SKIP("AVGEN_TEST_SUBSTANCE_DESIGNER is not set");
    }
    const fs::path app = ai::locateDesigner(std::string(named) == "1" ? std::string{} : std::string(named));
    const fs::path assets = ai::locatePainterAssets({});
    REQUIRE_FALSE(app.empty());
    REQUIRE_FALSE(assets.empty());
    const fs::path root = freshDir("real");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    const char* h = std::getenv("HOME");
    REQUIRE(h != nullptr);
    ai::DesignerLane lane;
    ai::DesignerConfig c;
    c.app = app;
    c.painterAssets = assets;
    c.home = fs::weakly_canonical(h);
    c.tempParent = root;
    lane.configure(c);
    REQUIRE(lane.status().available);

    const api::CallResult info = lane.call("designer.info", json{{"material", "painter:materials/Stone/rock_face"}}, project, kNever);
    INFO(info.toWire().dump());
    REQUIRE(info.success);
    const api::CallResult wrong = lane.call(
        "designer.render", json{{"material", "painter:materials/Stone/rock_face"}, {"name", "rock"}, {"params", {{"rock_colour", 1}}}},
        project, kNever);
    REQUIRE_FALSE(wrong.success); // the real renderer would have ignored it

    const api::CallResult r = lane.call(
        "designer.render",
        json{{"material", "painter:materials/Stone/rock_face"}, {"name", "rock"}, {"size", 256},
             {"params", {{"rock_color", json::array({0.35, 0.3, 0.28})}}}},
        project, kNever);
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    const fs::path dir = project / "art" / "materials" / "rock";
    for (const char* map : {"baseColor", "normal", "orm", "height"}) {
        INFO(map);
        CHECK(fs::is_regular_file(dir / fmt::format("rock_{}.png", map)));
    }
    // rock_face writes DirectX (measured before the lane); the file on disk is OpenGL.
    CHECK(r.result.at("normal").get<std::string>().find("measured") != std::string::npos);
    auto normal = assets::loadImage(dir / "rock_normal.png", false);
    auto height = assets::loadImage(dir / "rock_height.png", false);
    REQUIRE(normal);
    REQUIRE(height);
    CHECK(normal->width == 256);
    CHECK(ai::measureNormalConvention(*normal, *height) == ai::NormalConvention::OpenGL);

    SECTION("route 3: bake a model, drive Painter's edge-wear generator with the bakes, blend clean and rusty metal") {
        // A UV sphere with UVs, written here: no model of anyone's.
        fs::create_directories(project / "art" / "work" / "ball");
        {
            std::ofstream obj(project / "art" / "work" / "ball" / "ball.obj", std::ios::trunc);
            const int nu = 32;
            const int nv = 16;
            for (int j = 0; j <= nv; ++j) {
                for (int i = 0; i <= nu; ++i) {
                    const double th = 3.14159265358979 * j / nv;
                    const double ph = 2 * 3.14159265358979 * i / nu;
                    obj << "v " << std::sin(th) * std::cos(ph) << " " << std::cos(th) << " " << std::sin(th) * std::sin(ph) << "\n";
                    obj << "vt " << static_cast<double>(i) / nu << " " << 1.0 - static_cast<double>(j) / nv << "\n";
                }
            }
            for (int j = 0; j < nv; ++j) {
                for (int i = 0; i < nu; ++i) {
                    const int a = j * (nu + 1) + i + 1;
                    const int b = a + nu + 1;
                    obj << "f " << a << "/" << a << " " << b << "/" << b << " " << b + 1 << "/" << b + 1 << "\n";
                    obj << "f " << a << "/" << a << " " << b + 1 << "/" << b + 1 << " " << a + 1 << "/" << a + 1 << "\n";
                }
            }
        }
        const api::CallResult baked = lane.call(
            "designer.bake_mesh_maps",
            json{{"mesh", "art/work/ball/ball.obj"}, {"asset", "ball"}, {"size", 256},
                 {"maps", json::array({"ambientOcclusion", "curvature", "worldNormal", "position"})}},
            project, kNever);
        INFO(baked.toWire().dump());
        REQUIRE(baked.success);
        auto ao = assets::loadImage(project / "art/work/ball/maps/ball_ao.png", false);
        REQUIRE(ao);
        CHECK(ao->width == 256); // the baker's size is in pixels

        const api::CallResult wear = lane.call(
            "designer.render",
            json{{"material", "painter:generators/mg_metal_edge_wear"}, {"name", "ball_wear"}, {"asset", "ball"},
                 {"size", 256}, {"maps", json::array({"output"})},
                 {"inputs", {{"ambient_occlusion", "art/work/ball/maps/ball_ao.png"},
                             {"curvature", "art/work/ball/maps/ball_curvature.png"},
                             {"world_space_normals", "art/work/ball/maps/ball_worldNormal.png"},
                             {"position", "art/work/ball/maps/ball_position.png"}}}},
            project, kNever);
        INFO(wear.toWire().dump());
        REQUIRE(wear.success);
        const std::string mask = wear.result.at("maps").at("output").get<std::string>();
        json sets = json::object();
        for (const char* m : {"metal_polished", "metal_rust"}) {
            const api::CallResult one = lane.call(
                "designer.render",
                json{{"material", fmt::format("painter:materials/Metal/{}", m)}, {"name", m}, {"size", 256}}, project,
                kNever);
            INFO(one.toWire().dump());
            REQUIRE(one.success);
            sets[m] = one.result.at("maps");
        }
        const api::CallResult blended = lane.call(
            "designer.blend_maps",
            json{{"name", "ball_worn"}, {"asset", "ball"}, {"under", sets["metal_polished"]}, {"over", sets["metal_rust"]},
                 {"mask", mask}},
            project, kNever);
        INFO(blended.toWire().dump());
        REQUIRE(blended.success);
        // Somewhere the wear shows and somewhere it does not: the result is neither material alone.
        auto clean = assets::loadImage(project / sets["metal_polished"].at("baseColor").get<std::string>(), false);
        auto rust = assets::loadImage(project / sets["metal_rust"].at("baseColor").get<std::string>(), false);
        auto worn = assets::loadImage(project / blended.result.at("maps").at("baseColor").get<std::string>(), false);
        REQUIRE(clean);
        REQUIRE(rust);
        REQUIRE(worn);
        CHECK(worn->data != clean->data);
        CHECK(worn->data != rust->data);
    }
    lane.stop();
    fs::remove_all(root); // nothing rendered from Adobe's material is kept
}
