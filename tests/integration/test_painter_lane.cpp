// ADR-3130: the Painter lane against a stand-in Painter (tests/tools/fake_painter.cpp) that serves the same remote
// scripting endpoint, started and ended by the lane as the real one is.
//
//   - painter.texture end to end: the fixed steps in order, the shared map names, handoff.json, the .spp source, the
//     command line, and no process of the job left (Painter's lingering child included);
//   - a Painter that never opens its port is killed at the ready deadline and reported; one that quits mid-job, one
//     whose step reports an error, a cancel mid-export: nothing half-written stays and no process is left;
//   - what it refuses before starting Painter: a model outside the project or not OBJ/FBX, a material Painter does not
//     have, the person's own Painter open, the port taken;
//   - several texture sets; painter.list_materials from the bundle on disk;
//   - on the art lane: offered while Painter can run, its role text and skill, a GLB refused when Blender cannot convert;
//   - hidden `[.substance-painter]`: the real Painter (windowed, under the gpu-lock) textures a generated sphere.

#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/designer_lane.hpp"
#include "ai/agent_roles.hpp"
#include "ai/painter_lane.hpp"
#include "ai/studio_plugin.hpp"
#include "app/claude_accounts.hpp"
#include "assets/image.hpp"

#include <tuple>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_painter_" + name + "_" + std::to_string(::getpid()));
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

// The smallest material graph (one colour setting into one baseColor output), cooked by Designer's own sbscooker.
std::string tintGraph() {
    return std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package>\n<identifier v=\"tint\"/>\n"
                       "<formatVersion v=\"1.1.0.202601\"/><updaterVersion v=\"1.1.0.202601\"/>\n"
                       "<fileUID v=\"{00000000-0000-0000-0000-000000000001}\"/><versionUID v=\"0\"/>\n<dependencies>") +
           "</dependencies>\n<content>\n"
           "<graph><identifier v=\"tint\"/><uid v=\"1000\"/><graphtype v=\"material\"/>\n"
           "<paraminputs><paraminput><identifier v=\"color\"/><uid v=\"1001\"/><type v=\"2048\"/>"
           "<defaultValue><constantValueFloat4 v=\"0.6 0.3 0.2 1\"/></defaultValue>"
           "<defaultWidget><name v=\"color\"/><options/></defaultWidget></paraminput></paraminputs>\n"
           "<graphOutputs><graphoutput><identifier v=\"basecolor\"/><uid v=\"1100\"/><usages><usage>"
           "<components v=\"RGBA\"/><name v=\"baseColor\"/></usage></usages></graphoutput></graphOutputs>\n"
           "<compNodes>\n<compNode><uid v=\"1200\"/><GUILayout><gpos v=\"-80 0 0\"/></GUILayout><compOutputs><compOutput>"
           "<uid v=\"1201\"/><comptype v=\"1\"/></compOutput></compOutputs><compImplementation><compFilter>"
           "<filter v=\"uniform\"/><parameters><parameter><name v=\"outputcolor\"/><paramValue><dynamicValue>"
           "<rootnode v=\"1210\"/><paramNodes><paramNode><uid v=\"1210\"/><GUILayout><gpos v=\"0 0 0\"/></GUILayout>"
           "<function v=\"get_float4\"/><type v=\"2048\"/><funcDatas><funcData><name v=\"get_float4\"/><constantValue>"
           "<constantValueString v=\"color\"/></constantValue></funcData></funcDatas></paramNode></paramNodes>"
           "</dynamicValue></paramValue></parameter></parameters></compFilter></compImplementation></compNode>\n"
           "<compNode><uid v=\"1300\"/><connections><connection><identifier v=\"inputNodeOutput\"/>"
           "<connRef v=\"1200\"/><connRefOutput v=\"1201\"/></connection></connections><GUILayout><gpos v=\"176 0 0\"/>"
           "</GUILayout><compImplementation><compOutputBridge><output v=\"1100\"/></compOutputBridge></compImplementation>"
           "</compNode>\n</compNodes>\n<baseParameters/>\n<root><rootOutputs><rootOutput><output v=\"1100\"/>"
           "<format v=\"0\"/><usertag v=\"\"/></rootOutput></rootOutputs></root>\n</graph>\n</content>\n</package>\n";
}

int freePort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    (void)::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
    socklen_t len = sizeof a;
    (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    const int port = ntohs(a.sin_port);
    ::close(fd);
    return port;
}

// A small UV sphere OBJ; `materials` names its texture sets (usemtl), in turn by band.
std::string sphereObj(const std::vector<std::string>& materials = {"crate_mat"}) {
    std::string out;
    const int nu = 12;
    const int nv = 6;
    for (int j = 0; j <= nv; ++j) {
        for (int i = 0; i <= nu; ++i) {
            const double th = 3.14159265358979 * j / nv;
            const double ph = 2 * 3.14159265358979 * i / nu;
            out += fmt::format("v {} {} {}\nvt {} {}\n", std::sin(th) * std::cos(ph), std::cos(th), std::sin(th) * std::sin(ph),
                               static_cast<double>(i) / nu, 1.0 - static_cast<double>(j) / nv);
        }
    }
    for (int j = 0; j < nv; ++j) {
        out += "usemtl " + materials[static_cast<std::size_t>(j) % materials.size()] + "\n";
        for (int i = 0; i < nu; ++i) {
            const int a = j * (nu + 1) + i + 1;
            const int b = a + nu + 1;
            out += fmt::format("f {0}/{0} {1}/{1} {2}/{2}\nf {0}/{0} {2}/{2} {3}/{3}\n", a, b, b + 1, a + 1);
        }
    }
    return out;
}

#ifdef AVGEN_FAKE_PAINTER
// A Painter bundle whose executable is the stand-in, with a small starter_assets library.
fs::path fakePainter(const fs::path& root) {
    const fs::path app = root / "Fake Painter.app";
    const fs::path bin = app / "Contents" / "MacOS";
    fs::create_directories(bin);
    fs::copy_file(AVGEN_FAKE_PAINTER, bin / "Adobe Substance 3D Painter", fs::copy_options::overwrite_existing);
    fs::permissions(bin / "Adobe Substance 3D Painter", fs::perms::owner_all);
    writeFile(app / "Contents" / "Info.plist",
              "<?xml version=\"1.0\"?>\n<plist><dict>\n<key>CFBundleShortVersionString</key>\n<string>12.2.1</string>\n"
              "</dict></plist>\n");
    const fs::path lib = app / "Contents" / "Resources" / "starter_assets";
    writeFile(lib / "smart-materials" / "Metal" / "Copper Worn.spsm", "spsm");
    writeFile(lib / "smart-materials" / "Metal" / "Iron Rusty.spsm", "spsm");
    writeFile(lib / "smart-materials" / "Wood" / "Wood Painted Worn.spsm", "spsm");
    writeFile(lib / "materials" / "Stone" / "rock_face.sbsar", "sbsar");
    // The real install keeps same-named copies in hidden .alg_meta folders; Painter cannot load them as materials.
    writeFile(lib / "materials" / "Stone" / ".alg_meta" / "rock_face.sbsar", "meta");
    writeFile(lib / "smart-materials" / "Metal" / ".alg_meta" / "Copper Worn.spsm", "meta");
    return app;
}

struct Rig {
    fs::path root;
    fs::path project;
    fs::path log;
    int port = 0;
    ai::PainterConfig config;
    explicit Rig(const std::string& name, const std::string& mode = "ok") {
        root = freshDir(name);
        project = root / "proj";
        log = root / "fake-painter.json";
        port = freePort();
        ::setenv("AVGEN_FAKE_PAINTER_PORT", std::to_string(port).c_str(), 1);
        ::setenv("AVGEN_FAKE_PAINTER_LOG", log.c_str(), 1);
        ::setenv("AVGEN_FAKE_PAINTER_MODE", mode.c_str(), 1);
        config.app = fakePainter(root);
        config.tempParent = root;
        config.port = port;
        config.vramBudgetMb = 3072;
        config.readyTimeout = std::chrono::seconds{3};
        config.stepTimeout = std::chrono::seconds{10};
        config.personsPainterOpen = [] { return false; };
        writeFile(project / "art" / "work" / "crate" / "crate.obj", sphereObj());
    }
    ~Rig() {
        ::unsetenv("AVGEN_FAKE_PAINTER_MODE");
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    [[nodiscard]] json record() const {
        const json j = json::parse(readFile(log), nullptr, false);
        return j.is_object() ? j : json::object();
    }
    // Every process the stand-in was, and its group (the lingering child), gone.
    [[nodiscard]] bool nothingLeft() const {
        const json r = record();
        for (const json& p : r.value("pids", json::array())) {
            const pid_t pid = p.get<int>();
            for (int i = 0; i < 50 && ::killpg(pid, 0) == 0; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (::killpg(pid, 0) == 0) {
                return false;
            }
        }
        return true;
    }
    [[nodiscard]] std::vector<std::string> steps() const {
        std::vector<std::string> out;
        for (const json& s : record().value("steps", json::array())) {
            out.push_back(s.at("step").get<std::string>());
        }
        return out;
    }
};

const auto kNever = [] { return false; };

std::vector<std::string> artFiles(const fs::path& project) {
    std::vector<std::string> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(project / "art", ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) {
            out.push_back(fs::relative(it->path(), project).generic_string());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}
#endif

} // namespace

#ifdef AVGEN_FAKE_PAINTER

TEST_CASE("painter.texture end to end: the fixed steps in order, the shared names, the source, and nothing left running",
          "[ai][art][painter]") {
    Rig r("texture");
    ai::PainterLane lane;
    lane.configure(r.config);
    REQUIRE(lane.status().available);
    CHECK(lane.status().smartMaterials == 3);
    CHECK(lane.status().version == "12.2.1");

    const api::CallResult res = lane.call(
        "painter.texture",
        json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}, {"smartMaterial", "Copper Worn"}, {"size", 256}},
        r.project, kNever);
    INFO(res.toWire().dump());
    REQUIRE(res.success);

    // The command line: remote scripting, no update check, the VRAM budget from settings.
    const json rec = r.record();
    INFO(rec.dump());
    const auto argv = rec.at("argv").get<std::vector<std::string>>();
    CHECK(std::find(argv.begin(), argv.end(), "--enable-remote-scripting") != argv.end());
    CHECK(std::find(argv.begin(), argv.end(), "--disable-version-checking") != argv.end());
    CHECK(std::find(argv.begin(), argv.end(), "3072") != argv.end());
    // The steps, in order, each with its arguments as data.
    CHECK(r.steps() == std::vector<std::string>{"ready", "create", "bake", "material", "export", "save", "close"});
    const json& steps = rec.at("steps");
    // Painter opens Studio's own copy, and saves beside it (ADR-3457).
    const auto outside = [&](const json& path) { return path.get<std::string>().find(r.project.string()) == std::string::npos; };
    CHECK(outside(steps[1].at("args").at("mesh")));
    CHECK(steps[1].at("model").get<std::string>().find("usemtl crate_mat") != std::string::npos);
    CHECK(outside(steps[5].at("args").at("spp")));
    CHECK(steps[1].at("args").at("size") == 256);
    CHECK(steps[3].at("args") .at("kind") == "smart");
    CHECK(steps[3].at("args").at("name") == "Copper Worn");
    CHECK(steps[3].at("args").at("file") ==
          (r.config.app / "Contents/Resources/starter_assets/smart-materials/Metal/Copper Worn.spsm").string());
    CHECK(steps[4].at("args").at("preset") == "glTF PBR Metal Roughness");
    CHECK(steps[4].at("args").at("height") == true);
    // Quit is Studio's: SIGTERM, never Painter's own close (which crashes the real one).
    CHECK(rec.value("signals", json::array()) == json::array({SIGTERM}));

    // The maps under the shared names, the handoff and the source.
    for (const char* map : {"baseColor", "orm", "normal", "height"}) {
        INFO(map);
        CHECK(res.result.at("maps").at(map) == fmt::format("art/work/crate/maps/crate_{}.png", map));
        auto img = assets::loadImage(r.project / fmt::format("art/work/crate/maps/crate_{}.png", map), false);
        REQUIRE(img);
        CHECK(img->width == 64); // the stand-in caps its maps at 64 px
    }
    CHECK(res.result.at("source") == "art/src/painter/crate.spp");
    CHECK(fs::is_regular_file(r.project / "art/src/painter/crate.spp"));
    const json handoff = json::parse(readFile(r.project / "art/work/crate/maps/handoff.json"));
    CHECK(handoff.at("smartMaterial") == "Copper Worn");
    CHECK(handoff.at("normal") == "opengl");
    CHECK(res.result.at("timings").contains("ready"));
    CHECK(res.result.at("timings").contains("bake"));
    CHECK(artFiles(r.project) == std::vector<std::string>{"art/src/painter/crate.spp", "art/work/crate/crate.obj",
                                                          "art/work/crate/maps/crate_baseColor.png",
                                                          "art/work/crate/maps/crate_height.png",
                                                          "art/work/crate/maps/crate_normal.png",
                                                          "art/work/crate/maps/crate_orm.png",
                                                          "art/work/crate/maps/handoff.json"});
    // Painter and the child it leaves behind are gone; its scratch export is gone.
    CHECK(r.nothingLeft());
    CHECK_FALSE(fs::exists(lane.scratch() / "job-1"));

    SECTION("a set with no height channel: the other maps still come, with the reason") {
        writeFile(r.project / "art/work/slab/slab.obj", sphereObj({"slab_mat"}));
        ::setenv("AVGEN_FAKE_PAINTER_MODE", "no-height", 1);
        const api::CallResult nh =
            lane.call("painter.texture", json{{"mesh", "art/work/slab/slab.obj"}, {"asset", "slab"}}, r.project, kNever);
        ::unsetenv("AVGEN_FAKE_PAINTER_MODE");
        INFO(nh.toWire().dump());
        REQUIRE(nh.success);
        CHECK_FALSE(nh.result.at("maps").contains("height"));
        CHECK(nh.result.at("maps").contains("normal"));
        CHECK(nh.result.at("heightNote").get<std::string>().find("no height") != std::string::npos);
    }

    SECTION("several texture sets: one map set each") {
        writeFile(r.project / "art/work/robot/robot.obj", sphereObj({"body", "head"}));
        const api::CallResult two =
            lane.call("painter.texture", json{{"mesh", "art/work/robot/robot.obj"}, {"asset", "robot"}}, r.project, kNever);
        INFO(two.toWire().dump());
        REQUIRE(two.success);
        CHECK(two.result.at("maps").at("body").at("orm") == "art/work/robot/maps/robot_body_orm.png");
        CHECK(two.result.at("maps").at("head").at("normal") == "art/work/robot/maps/robot_head_normal.png");
        CHECK(fs::is_regular_file(r.project / "art/work/robot/maps/robot_head_baseColor.png"));
        // No material named: no material step.
        const auto all = r.steps();
        CHECK(std::count(all.begin(), all.end(), "material") == 1);
    }
    lane.stop();
}

TEST_CASE("painter.list_materials and painter.texture also take the person's material library: .sbsar and .spsm, read in "
          "place, by name or group/name, library first",
          "[ai][art][painter][library]") {
    Rig r("library");
    const fs::path lib = r.root / "Substance Library";
    writeFile(lib / "Forest" / "moss_dark.sbsar", "sbsar");
    writeFile(lib / "Forest" / "leaf_litter.spsm", "spsm");
    writeFile(lib / "Stone" / "rock_face.sbsar", "mine"); // the same name as a bundled one
    writeFile(lib / "Forest" / ".alg_meta" / "moss_dark.sbsar", "meta");
    writeFile(lib / ".hidden" / "x.spsm", "meta");
    writeFile(lib / "Forest" / "readme.txt", "no");
    r.config.materialLibrary = lib;
    ai::PainterLane lane;
    lane.configure(r.config);
    REQUIRE(lane.status().available);

    const api::CallResult plain = lane.call("painter.list_materials", json{{"kind", "material"}}, r.project, kNever);
    REQUIRE(plain.success);
    CHECK(plain.result.at("matched") == 3); // moss_dark and rock_face from the library, the bundled rock_face
    CHECK(plain.result.at("materials")[0].at("source") == "library");
    CHECK(plain.result.at("materials")[0].at("group") == "Forest");
    CHECK(plain.result.at("materials")[0].at("name") == "moss_dark");
    int bundled = 0;
    for (const json& m : plain.result.at("materials")) {
        bundled += m.at("source") == "bundled" ? 1 : 0;
    }
    CHECK(bundled == 1);
    const api::CallResult byGroup = lane.call("painter.list_materials", json{{"kind", "material"}, {"query", "forest"}}, r.project, kNever);
    CHECK(byGroup.result.at("matched") == 1);
    const api::CallResult smart = lane.call("painter.list_materials", json{{"query", "litter"}}, r.project, kNever);
    REQUIRE(smart.result.at("materials").size() == 1);
    CHECK(smart.result.at("materials")[0].at("source") == "library");
    CHECK(smart.result.at("materials")[0].at("group") == "Forest");

    // painter.texture takes it by name, or group/name, and Painter is given a copy of the library's file.
    const api::CallResult res = lane.call("painter.texture",
                                          json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"},
                                               {"material", "Forest/moss_dark"}, {"size", 256}},
                                          r.project, kNever);
    INFO(res.toWire().dump());
    REQUIRE(res.success);
    CHECK(r.record().at("steps")[3].at("args").at("file") != (lib / "Forest" / "moss_dark.sbsar").string());
    CHECK(fs::path(r.record().at("steps")[3].at("args").at("file").get<std::string>()).filename() == "moss_dark.sbsar");
    lane.stop();
    // A name in both: the library's (a second job, so a record of its own).
    Rig again("library-dup");
    writeFile(again.root / "Substance Library" / "Stone" / "rock_face.sbsar", "mine");
    again.config.materialLibrary = again.root / "Substance Library";
    ai::PainterLane second;
    second.configure(again.config);
    const api::CallResult dup = second.call("painter.texture",
                                            json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate2"}, {"material", "rock_face"}},
                                            again.project, kNever);
    REQUIRE(dup.success);
    CHECK(again.record().at("steps")[3].at("material") == "mine");
    second.stop();
    // Nothing of the library was copied into the project.
    for (const std::string& f : artFiles(r.project)) {
        CHECK(f.find(".sbsar") == std::string::npos);
        CHECK(f.find(".spsm") == std::string::npos);
    }
}

TEST_CASE("painter.list_materials: a library folder that is missing lists the bundled ones and never fails",
          "[ai][art][painter][library]") {
    Rig r("library-missing");
    r.config.materialLibrary = r.root / "no such folder";
    ai::PainterLane lane;
    lane.configure(r.config);
    const api::CallResult res = lane.call("painter.list_materials", json{{"kind", "material"}}, r.project, kNever);
    REQUIRE(res.success);
    CHECK(res.result.at("matched") == 1);
    CHECK(res.result.at("materials")[0].at("source") == "bundled");
    lane.stop();
}

TEST_CASE("Painter is given no file that names another, and a job that wrote somewhere else is refused whole",
          "[ai][art][painter][security][adr3457]") {
    Rig r("closed");
    writeFile(r.root / "private.mtl", "newmtl x\nmap_Kd /private/picture.png\n");
    writeFile(r.project / "art/work/odd/odd.obj",
              "mtllib ../../../../private.mtl\n" + sphereObj({"../../../../escaped", "plain"}));
    ai::PainterLane lane;
    lane.configure(r.config);
    const json args{{"mesh", "art/work/odd/odd.obj"}, {"asset", "odd"}};
    const api::CallResult res = lane.call("painter.texture", args, r.project, kNever);
    INFO(res.toWire().dump());
    REQUIRE(res.success);
    const std::string model = r.record().at("steps")[1].at("model");
    CHECK(model.find("..") == std::string::npos);
    CHECK(model.find("private") == std::string::npos);
    CHECK(res.result.at("maps").size() == 2);
    for (const auto& [set, maps] : res.result.at("maps").items()) {
        CHECK(set.find_first_of("./\\") == std::string::npos);
        CHECK(maps.contains("baseColor"));
    }
    for (const auto& e : fs::recursive_directory_iterator(r.root)) {
        CHECK((e.path().filename().string().find("escaped") == std::string::npos || e.path().string().starts_with((r.project / "art").string())));
    }
    CHECK(fs::is_regular_file(r.project / "art/src/painter/odd.spp"));

    const std::vector<std::string> before = artFiles(r.project);
    ::setenv("AVGEN_FAKE_PAINTER_MODE", "stray-file", 1);
    const api::CallResult stray =
        lane.call("painter.texture", json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}}, r.project, kNever);
    INFO(stray.toWire().dump());
    REQUIRE_FALSE(stray.success);
    CHECK(stray.error->message.find("outside the folder") != std::string::npos);
    CHECK(stray.toWire().dump().find("elsewhere") == std::string::npos); // not named to the assistant
    CHECK(artFiles(r.project) == before);
    CHECK(r.nothingLeft());
    lane.stop();
}

TEST_CASE("A Painter that never becomes ready is killed at the deadline and reported; nothing is left",
          "[ai][art][painter]") {
    Rig r("notready", "never-ready");
    ai::PainterLane lane;
    lane.configure(r.config);
    const auto began = std::chrono::steady_clock::now();
    const api::CallResult res =
        lane.call("painter.texture", json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}}, r.project, kNever);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    REQUIRE_FALSE(res.success);
    CHECK(res.error->code == ai::ToolErrorCode::Unavailable);
    CHECK(res.error->message.find("didn't become ready") != std::string::npos);
    CHECK(res.error->recovery.find("prompt") != std::string::npos);
    CHECK(seconds < 15.0);
    CHECK(r.steps().empty());
    CHECK(r.nothingLeft());
    CHECK(artFiles(r.project) == std::vector<std::string>{"art/work/crate/crate.obj"});
}

TEST_CASE("Painter quitting mid-job, a step reporting an error, a script error: refused, nothing half-written, nothing left",
          "[ai][art][painter]") {
    for (const char* mode : {"quit-on-bake", "bad-material", "python-error"}) {
        INFO(mode);
        Rig r(std::string("fail-") + mode, mode);
        ai::PainterLane lane;
        lane.configure(r.config);
        const api::CallResult res = lane.call(
            "painter.texture",
            json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}, {"smartMaterial", "Iron Rusty"}, {"size", 128}},
            r.project, kNever);
        INFO(res.toWire().dump());
        REQUIRE_FALSE(res.success);
        CHECK(r.nothingLeft());
        CHECK(artFiles(r.project) == std::vector<std::string>{"art/work/crate/crate.obj"});
    }
}

TEST_CASE("A cancel mid-export kills Painter's process group: Cancelled, nothing half-written, nothing left",
          "[ai][art][painter]") {
    Rig r("cancel", "hang-on-export");
    ai::PainterLane lane;
    lane.configure(r.config);
    std::atomic<bool> stop{false};
    std::thread cutter([&] {
        for (int i = 0; i < 200; ++i) {
            const auto now = r.steps();
            if (std::find(now.begin(), now.end(), "export") != now.end()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        stop.store(true);
    });
    const api::CallResult res = lane.call("painter.texture", json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}},
                                          r.project, [&] { return stop.load(); });
    cutter.join();
    INFO(res.toWire().dump());
    REQUIRE_FALSE(res.success);
    CHECK(res.error->code == ai::ToolErrorCode::Cancelled);
    CHECK(r.nothingLeft());
    CHECK(artFiles(r.project) == std::vector<std::string>{"art/work/crate/crate.obj"});
}

TEST_CASE("Painter stopped by cancelRunning ends Cancelled, not as a failure of Painter's", "[ai][art][painter][adr3382]") {
    Rig r("stopped", "hang-on-export");
    ai::PainterLane lane;
    lane.configure(r.config);
    std::thread cutter([&] {
        for (int i = 0; i < 200; ++i) {
            const auto now = r.steps();
            if (std::find(now.begin(), now.end(), "export") != now.end()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        CHECK(lane.cancelRunning());
    });
    const api::CallResult res = lane.call("painter.texture", json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}},
                                          r.project, [] { return false; });
    cutter.join();
    INFO(res.toWire().dump());
    REQUIRE_FALSE(res.success);
    CHECK(res.error->code == ai::ToolErrorCode::Cancelled);
    CHECK(r.nothingLeft());
}

TEST_CASE("A helper of Painter's that left its process group ends with the job; the same program the person started does not",
          "[ai][art][painter][adr3193]") {
    Rig r("escape");
    const fs::path mine = r.root / "escaped.pid";
    const fs::path program = r.config.app / "Contents" / "MacOS" / "Adobe Substance 3D Painter";
    ::setenv("AVGEN_FAKE_PAINTER_DETACH", mine.c_str(), 1);
    // The person's own: the same program, outside the job, and one of another job's (its mark is another).
    const fs::path theirs = r.root / "theirs.pid";
    REQUIRE(std::system(fmt::format("AVGEN_RUN=avgen.run.other AVGEN_FAKE_PAINTER_LOG= AVGEN_FAKE_PAINTER_DETACH='{}' '{}' >/dev/null 2>&1",
                                    theirs.string(), program.string())
                            .c_str()) != -1);
    ai::PainterLane lane;
    lane.configure(r.config);
    const api::CallResult res =
        lane.call("painter.texture", json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}}, r.project, kNever);
    ::unsetenv("AVGEN_FAKE_PAINTER_DETACH");
    INFO(res.toWire().dump());
    CHECK(res.success);
    pid_t escaped = -1;
    pid_t person = -1;
    std::ifstream(mine) >> escaped;
    std::ifstream(theirs) >> person;
    REQUIRE(escaped > 0);
    REQUIRE(person > 0);
    for (int i = 0; i < 100 && ::kill(escaped, 0) == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(::kill(escaped, 0) != 0);
    CHECK(::kill(person, 0) == 0);
    ::kill(escaped, SIGKILL);
    ::kill(person, SIGKILL);
    CHECK(r.nothingLeft());
}

TEST_CASE("painter.texture refuses before Painter starts: a model outside the project or not OBJ/FBX, an unknown "
          "material, the person's Painter open, the port taken",
          "[ai][art][painter][security]") {
    Rig r("refuse");
    writeFile(r.root / "outside.obj", sphereObj());
    writeFile(r.project / "art/out/crate.glb", "glTF");
    ai::PainterLane lane;
    const auto refusedWithoutStart = [&](const json& args) {
        const api::CallResult res = lane.call("painter.texture", args, r.project, kNever);
        INFO(res.toWire().dump());
        CHECK_FALSE(res.success);
        CHECK_FALSE(fs::exists(r.log)); // Painter never started
        return res;
    };
    lane.configure(r.config);
    refusedWithoutStart(json{{"mesh", (r.root / "outside.obj").string()}, {"asset", "crate"}});
    refusedWithoutStart(json{{"mesh", "../outside.obj"}, {"asset", "crate"}});
    refusedWithoutStart(json{{"mesh", "art/out/crate.glb"}, {"asset", "crate"}}); // the art lane converts GLBs, not this
    writeFile(r.project / "art/out/crate.fbx", "Kaydara FBX Binary  ");
    refusedWithoutStart(json{{"mesh", "art/out/crate.fbx"}, {"asset", "crate"}}); // nor an FBX
    writeFile(r.project / "art/out/not.obj", "Kaydara FBX Binary  ");
    refusedWithoutStart(json{{"mesh", "art/out/not.obj"}, {"asset", "crate"}});
    refusedWithoutStart(json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "../x"}});
    refusedWithoutStart(json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}, {"smartMaterial", "Gold Leaf"}});
    refusedWithoutStart(json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}, {"material", "Copper Worn"}});
    refusedWithoutStart(json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}, {"size", 1000}});
    refusedWithoutStart(json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}, {"code", "print(1)"}});

    ai::PainterConfig theirs = r.config;
    theirs.personsPainterOpen = [] { return true; };
    lane.configure(theirs);
    const api::CallResult busy = refusedWithoutStart(json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}});
    CHECK(busy.error->code == ai::ToolErrorCode::Busy);
    CHECK(busy.error->message.find("already open") != std::string::npos);

    // Something else already listens on the remote-scripting port: Studio sends its scripts to no one else.
    lane.configure(r.config);
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(r.port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
    REQUIRE(::listen(fd, 1) == 0);
    const api::CallResult taken = refusedWithoutStart(json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}});
    ::close(fd);
    CHECK(taken.error->message.find("already listens") != std::string::npos);
    lane.stop();
}

TEST_CASE("painter.list_materials reads Painter's bundled library from disk, by words and kind", "[ai][art][painter]") {
    Rig r("list");
    ai::PainterLane lane;
    lane.configure(r.config);
    const api::CallResult all = lane.call("painter.list_materials", json::object(), r.project, kNever);
    REQUIRE(all.success);
    CHECK(all.result.at("matched") == 3);
    const api::CallResult worn = lane.call("painter.list_materials", json{{"query", "worn"}}, r.project, kNever);
    CHECK(worn.result.at("matched") == 2);
    const api::CallResult metal = lane.call("painter.list_materials", json{{"query", "metal rusty"}}, r.project, kNever);
    REQUIRE(metal.result.at("materials").size() == 1);
    CHECK(metal.result.at("materials")[0] == json{{"name", "Iron Rusty"}, {"group", "Metal"}, {"source", "bundled"}});
    const api::CallResult plain = lane.call("painter.list_materials", json{{"kind", "material"}}, r.project, kNever);
    REQUIRE(plain.result.at("materials").size() == 1);
    CHECK(plain.result.at("materials")[0] == json{{"name", "rock_face"}, {"group", "Stone"}, {"source", "bundled"}});
    CHECK_FALSE(fs::exists(r.log)); // listing never starts Painter
}

TEST_CASE("painter.texture takes a material by name or as group/name, never a hidden .alg_meta copy", "[ai][art][painter]") {
    const std::string lib = "Contents/Resources/starter_assets/";
    for (const auto& [kind, asked, file] : std::vector<std::tuple<std::string, std::string, std::string>>{
             {"material", "rock_face", "materials/Stone/rock_face.sbsar"},
             {"material", "Stone/rock_face", "materials/Stone/rock_face.sbsar"},
             {"smartMaterial", "Copper Worn", "smart-materials/Metal/Copper Worn.spsm"},
             {"smartMaterial", "Metal/Copper Worn", "smart-materials/Metal/Copper Worn.spsm"}}) {
        Rig r("pick");
        ai::PainterLane lane;
        lane.configure(r.config);
        CHECK(lane.status().smartMaterials == 3);
        CHECK(lane.status().materials == 1);
        const api::CallResult res =
            lane.call("painter.texture", json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}, {kind, asked}},
                      r.project, kNever);
        INFO(asked << " " << res.toWire().dump());
        REQUIRE(res.success);
        const json rec = r.record();
        CHECK(rec.at("steps")[3].at("args").at("file") == (r.config.app / lib / file).string());
    }
    Rig r("pick-wrong");
    ai::PainterLane lane;
    lane.configure(r.config);
    const api::CallResult wrong = lane.call(
        "painter.texture", json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}, {"material", "Metal/rock_face"}},
        r.project, kNever);
    CHECK_FALSE(wrong.success);
    CHECK_FALSE(fs::exists(r.log));
}

TEST_CASE("Painter on the art lane: offered while it can run, in the role text with its skill; off with a reason; a GLB "
          "refused when Blender cannot convert it",
          "[ai][art][painter]") {
    Rig r("artlane");
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.home = r.root / "home";
    c.tempParent = r.root;
    c.painter = r.config;
    fs::create_directories(c.home);
    lane.configure(c);
    lane.setProject(r.project);
    const ai::ArtLaneStatus s = lane.status();
    INFO(s.toJson().dump());
    REQUIRE(s.apps.available("painter"));
    CHECK(lane.offers("painter.texture"));
    CHECK(lane.offers("painter.list_materials"));
    const auto artPrompt = [](const ai::ArtApps& apps) {
        for (const ai::AgentRole& r : ai::agentRoles(apps, {}, true)) {
            if (r.name == "art") {
                return r.prompt + "\n" + r.description;
            }
        }
        return std::string{};
    };
    CHECK(artPrompt(s.apps).find("painter_texture") != std::string::npos);
    const auto skills = ai::studioSkillsFor("art", s.apps);
    CHECK(std::find(skills.begin(), skills.end(), std::string(ai::kStudioPluginName) + ":painter-authoring") != skills.end());

    // Blender is not configured here, so a GLB cannot be converted for Painter: refused, Painter never started.
    writeFile(r.project / "art/out/crate.glb", "glTF");
    const api::CallResult glb = lane.call("painter.texture", json{{"mesh", "art/out/crate.glb"}, {"asset", "crate"}}, kNever, "art");
    INFO(glb.toWire().dump());
    REQUIRE_FALSE(glb.success);
    CHECK(glb.error->message.find("Blender") != std::string::npos);
    CHECK_FALSE(fs::exists(r.log));
    writeFile(r.project / "art/out/crate.fbx", "fbx");
    const api::CallResult fbx = lane.call("painter.texture", json{{"mesh", "art/out/crate.fbx"}, {"asset", "crate"}}, kNever, "art");
    REQUIRE_FALSE(fbx.success);
    CHECK(fbx.error->message.find("this FBX") != std::string::npos);
    CHECK_FALSE(fs::exists(r.log));

    // And through the art lane an OBJ textures as on the Painter lane.
    const api::CallResult obj =
        lane.call("painter.texture", json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}}, kNever, "art");
    INFO(obj.toWire().dump());
    CHECK(obj.success);
    CHECK(r.nothingLeft());

    // Without Painter: off, with a reason a person can act on, and neither offered nor in the role.
    c.painter.app.clear();
    lane.configure(c);
    const ai::ArtLaneStatus off = lane.status();
    CHECK_FALSE(off.apps.available("painter"));
    CHECK_FALSE(lane.offers("painter.texture"));
    CHECK(artPrompt(off.apps).find("painter_texture") == std::string::npos);
    lane.stop();
}

#endif

#ifdef AVGEN_FAKE_PAINTER

TEST_CASE("Painter cannot open, change or add to the person's files, and its job still finishes", "[ai][art][painter][security][adr3457]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    Rig r("wall");
    const fs::path home = r.root / "home";
    r.config.home = home;
    const auto tried = [&](const fs::path& file) {
        writeFile(file, "private made-up text");
        ::setenv("AVGEN_FAKE_WALL_FILE", file.c_str(), 1);
        fs::remove(r.log);
        ai::PainterLane lane;
        lane.configure(r.config);
        const api::CallResult res = lane.call("painter.texture", json{{"mesh", "art/work/crate/crate.obj"}, {"asset", "crate"}}, r.project, kNever);
        ::unsetenv("AVGEN_FAKE_WALL_FILE");
        INFO(res.toWire().dump());
        CHECK(res.success);
        lane.stop();
        return r.record().value("wall", json::array({json()})).at(0);
    };
    const json closed{{"read", false}, {"write", false}, {"beside", false}};
    const json open{{"read", true}, {"write", true}, {"beside", true}};
    for (const char* file : {"Desktop/x.txt", "Documents/Taxes/x.txt", "x.txt", "Library/Mail/x.txt", "Library/Application Support/Other/x.txt"}) {
        INFO(file);
        CHECK(tried(home / file) == closed);
        CHECK(readFile(home / file) == "private made-up text");
    }
    // What the application needs of the home stays open.
    for (const char* file : {"Library/Application Support/Adobe/x.txt", "Documents/Adobe/x.txt", "Library/Preferences/x.plist"}) {
        INFO(file);
        CHECK(tried(home / file) == open);
    }
}

#endif

// ---- hidden: the real Painter --------------------------------------------------------------------------------------------

TEST_CASE("Real Substance 3D Painter: a generated sphere textured with a bundled smart material, windowed, and closed",
          "[.substance-painter][ai][art][painter]") {
    const char* named = std::getenv("AVGEN_TEST_SUBSTANCE_PAINTER");
    if (named == nullptr) {
        SKIP("AVGEN_TEST_SUBSTANCE_PAINTER is not set (the .app, or 1 for the default install)");
    }
    const fs::path app = ai::locatePainter(std::string(named) == "1" ? std::string{} : std::string(named));
    REQUIRE_FALSE(app.empty());
    const fs::path root = freshDir("real");
    const fs::path project = root / "proj";
    writeFile(project / "art/work/ball/ball.obj", sphereObj({"ball_mat"}));
    ai::PainterLane lane;
    ai::PainterConfig c;
    c.app = app;
    c.tempParent = root;
    lane.configure(c);
    REQUIRE(lane.status().available);
    CHECK(lane.status().smartMaterials > 100);
    const api::CallResult res = lane.call(
        "painter.texture", json{{"mesh", "art/work/ball/ball.obj"}, {"asset", "ball"}, {"smartMaterial", "Copper Worn"}, {"size", 512}},
        project, [] { return false; });
    INFO(res.toWire().dump());
    REQUIRE(res.success);
    for (const char* map : {"baseColor", "orm", "normal", "height"}) {
        INFO(map);
        auto img = assets::loadImage(project / fmt::format("art/work/ball/maps/ball_{}.png", map), false);
        REQUIRE(img);
        CHECK(img->width == 512);
    }
    CHECK(fs::is_regular_file(project / "art/src/painter/ball.spp"));
    // Painter is gone: no process runs its executable any more.
    std::this_thread::sleep_for(std::chrono::seconds(3));
    CHECK(std::system("pgrep -x 'Adobe Substance 3D Painter' >/dev/null") != 0);
    CHECK(std::system("pgrep -x aiserver >/dev/null") != 0);
    lane.stop();
    fs::remove_all(root); // nothing made from Adobe's materials is kept
}

namespace {
// Mean and spread of the first colour channel of a map.
std::pair<double, int> channelStats(const scene::TextureData& img) {
    double sum = 0;
    int lo = 255;
    int hi = 0;
    const std::size_t px = static_cast<std::size_t>(img.width) * img.height;
    for (std::size_t i = 0; i < px; ++i) {
        const int v = img.data[i * 4];
        sum += v;
        lo = std::min(lo, v);
        hi = std::max(hi, v);
    }
    return {sum / static_cast<double>(px), hi - lo};
}
} // namespace

TEST_CASE("Real Substance 3D Painter: a generated sphere textured with a plain material bundled with Painter, and with a "
          "library-style .sbsar cooked here, windowed, and closed",
          "[.substance-painter][ai][art][painter][plain]") {
    const char* named = std::getenv("AVGEN_TEST_SUBSTANCE_PAINTER");
    const char* designerNamed = std::getenv("AVGEN_TEST_SUBSTANCE_DESIGNER");
    if (named == nullptr || designerNamed == nullptr) {
        SKIP("AVGEN_TEST_SUBSTANCE_PAINTER and AVGEN_TEST_SUBSTANCE_DESIGNER are not set (the .app, or 1 for the default install)");
    }
    const fs::path app = ai::locatePainter(std::string(named) == "1" ? std::string{} : std::string(named));
    const fs::path designerApp = ai::locateDesigner(std::string(designerNamed) == "1" ? std::string{} : std::string(designerNamed));
    REQUIRE_FALSE(app.empty());
    REQUIRE_FALSE(designerApp.empty());
    const fs::path root = freshDir("real_plain");
    const fs::path project = root / "proj";
    writeFile(project / "art/work/ball/ball.obj", sphereObj({"ball_mat"}));
    const fs::path library = root / "Library";
    fs::create_directories(library / "Fixtures");
    {
        const char* h = std::getenv("HOME");
        REQUIRE(h != nullptr);
        ai::DesignerConfig dc;
        dc.app = designerApp;
        dc.home = fs::weakly_canonical(h);
        dc.tempParent = root;
        ai::DesignerLane maker;
        maker.configure(dc);
        REQUIRE(maker.status().available);
        const api::CallResult cooked =
            maker.call("designer.cook", json{{"name", "tint"}, {"xml", tintGraph()}}, project, [] { return false; });
        INFO(cooked.toWire().dump());
        REQUIRE(cooked.success);
        fs::copy_file(project / "art/materials/tint/tint.sbsar", library / "Fixtures" / "tint.sbsar");
        maker.stop();
        fs::remove_all(project / "art/materials");
    }
    ai::PainterLane lane;
    ai::PainterConfig c;
    c.app = app;
    c.tempParent = root;
    c.materialLibrary = library;
    lane.configure(c);
    REQUIRE(lane.status().available);
    CHECK(lane.status().materials > 10);

    // A plain material Painter ships with.
    const api::CallResult listed =
        lane.call("painter.list_materials", json{{"kind", "material"}, {"limit", 300}}, project, [] { return false; });
    REQUIRE(listed.success);
    std::string bundled;
    for (const json& m : listed.result.at("materials")) {
        if (m.at("source") == "bundled" && bundled.empty()) {
            bundled = m.at("name").get<std::string>();
        }
    }
    REQUIRE_FALSE(bundled.empty());
    INFO("bundled material " << bundled);
    const api::CallResult res = lane.call(
        "painter.texture", json{{"mesh", "art/work/ball/ball.obj"}, {"asset", "ball"}, {"material", bundled}, {"size", 256}}, project,
        [] { return false; });
    INFO(res.toWire().dump());
    REQUIRE(res.success);
    for (const char* map : {"baseColor", "orm", "normal"}) {
        INFO(map);
        auto img = assets::loadImage(project / fmt::format("art/work/ball/maps/ball_{}.png", map), false);
        REQUIRE(img);
        CHECK(img->width == 256);
    }
    {
        auto base = assets::loadImage(project / "art/work/ball/maps/ball_baseColor.png", false);
        REQUIRE(base);
        CHECK(channelStats(*base).second > 8); // a real material, not a flat fill
    }

    // The library-style file (the person's own folder): the tint graph's default colour 0.6 0.3 0.2 shows as red over green.
    const api::CallResult lib = lane.call(
        "painter.texture", json{{"mesh", "art/work/ball/ball.obj"}, {"asset", "tball"}, {"material", "Fixtures/tint"}, {"size", 256}},
        project, [] { return false; });
    INFO(lib.toWire().dump());
    REQUIRE(lib.success);
    {
        auto base = assets::loadImage(project / "art/work/tball/maps/tball_baseColor.png", false);
        if (!base) {
            base = assets::loadImage(project / "art/work/ball/maps/tball_baseColor.png", false);
        }
        REQUIRE(base);
        double r = 0;
        double g = 0;
        const std::size_t px = static_cast<std::size_t>(base->width) * base->height;
        for (std::size_t i = 0; i < px; ++i) {
            r += base->data[i * 4];
            g += base->data[i * 4 + 1];
        }
        CHECK(r > g * 1.3); // 0.6 vs 0.3 before the colour curve: red clearly above green
    }
    std::this_thread::sleep_for(std::chrono::seconds(3));
    CHECK(std::system("pgrep -x 'Adobe Substance 3D Painter' >/dev/null") != 0);
    lane.stop();
    fs::remove_all(root); // nothing made from Adobe's materials is kept
}

TEST_CASE("Settings > Claude > Agents: the Painter path and VRAM budget round-trip; a relative path is dropped, the budget "
          "clamped",
          "[ai][art][painter]") {
    app::claude::ClaudeSettings s;
    s.agents.painter = "/Applications/Some Folder/Adobe Substance 3D Painter.app";
    s.agents.painterVramMb = 4096;
    const auto back = app::claude::ClaudeSettings::fromJson(s.toJson());
    REQUIRE(back.has_value());
    CHECK(back->agents.painter == s.agents.painter);
    CHECK(back->agents.painterVramMb == 4096);
    json doc = s.toJson();
    doc["agents"]["painter"] = "Painter.app";
    doc["agents"]["painterVramMb"] = 1;
    const auto dropped = app::claude::ClaudeSettings::fromJson(doc);
    REQUIRE(dropped.has_value());
    CHECK(dropped->agents.painter.empty());
    CHECK(dropped->agents.painterVramMb == 512);
}
