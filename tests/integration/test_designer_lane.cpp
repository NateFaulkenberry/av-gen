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
#include "integration/designer_graph_fixtures.hpp"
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
    // Docs where Designer keeps its own, written here (none of Adobe's text): the format reference, long enough to be
    // read in parts; a Python API page; a sample; a template with an icon; a library graph.
    const fs::path res = app / "Contents" / "Resources";
    std::string reference = "General\n=======\n\nA package holds graphs. A graph lists its paraminputs (settings) and "
                            "its graphOutputs, each graphoutput with usages naming what the map is for.\n\n";
    for (int i = 0; i < 400; ++i) {
        reference += fmt::format("Filler paragraph {} about compNodes, connections and connRef values.\n", i);
    }
    reference += "END OF REFERENCE\n";
    writeFile(res / "documentation" / "sbs_reference.md", reference);
    writeFile(res / "documentation" / "pythonapi" / "html" / "pythonapi" / "api" / "sd" / "api" / "sdgraph.html",
              "<!DOCTYPE html><html><head><title>SDGraph &mdash; Python API</title><style>.x{color:red}</style>"
              "<script>var hidden = 1;</script></head><body><h1>SDGraph</h1><p>newNode makes a node &amp; returns "
              "it.</p><pre>graph.newNode(\"sbs::compositing::uniform\")\ngraph.compute()</pre></body></html>");
    writeFile(res / "documentation" / "pythonapi" / "html" / "genindex.html", "<html><body>newNode index</body></html>");
    writeFile(res / "python" / "samples" / "sample_uniform.py", "# Builds a graph with one uniform colour node.\n");
    writeFile(res / "templates" / "09_01_empty.sbs",
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package><identifier v=\"Unsaved Package\"/><content><graph>"
              "<identifier v=\"empty\"/><attributes><icon><strdata v=\"" + std::string(3000, 'Q') +
              "\"/></icon></attributes><graphOutputs/><compNodes/></graph></content></package>");
    designer_fixtures::writeResources(res);
    writeFile(res / "packages" / "my_noise.sbs",
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package><identifier v=\"my_noise\"/><content><graph>"
              "<identifier v=\"my_noise\"/><attributes><description v=\"A soft cloudy noise.\"/></attributes>"
              "<compNodes/></graph></content></package>");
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

// The smallest material graph, hand-written from the format reference: one colour setting (`color`, FLOAT4) feeding a
// uniform colour node, wired to one output whose usage is baseColor, so designer.render maps it to <name>_baseColor.png.
std::string tintGraph(const std::string& extraDependency = {}, const std::string& resource = {}) {
    return std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package>\n<identifier v=\"tint\"/>\n"
                       "<formatVersion v=\"1.1.0.202601\"/><updaterVersion v=\"1.1.0.202601\"/>\n"
                       "<fileUID v=\"{00000000-0000-0000-0000-000000000001}\"/><versionUID v=\"0\"/>\n<dependencies>") +
           extraDependency + "</dependencies>\n<content>\n" + resource +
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

std::string replaceAll(std::string text, const std::string& from, const std::string& to) {
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
    return text;
}

// A second graph for tintGraph's package, called `name`, its nodes numbered 5000 higher so the two do not share a uid.
// With `lost`, the connection into its output points at a node it does not have.
std::string secondGraph(const std::string& name, bool lost = false) {
    const std::string whole = tintGraph();
    std::string g = whole.substr(whole.find("<graph>"), whole.find("</graph>") + 8 - whole.find("<graph>"));
    g = replaceAll(g, "<identifier v=\"tint\"/>", "<identifier v=\"" + name + "\"/>");
    for (const int n : {1000, 1001, 1100, 1200, 1201, 1210, 1300}) {
        g = replaceAll(g, fmt::format("v=\"{}\"", n), fmt::format("v=\"{}\"", n + 5000));
    }
    return lost ? replaceAll(g, "<connRef v=\"6200\"/>", "<connRef v=\"4242\"/>") : g;
}
std::string withGraph(const std::string& package, const std::string& graph) {
    return replaceAll(package, "</content>", graph + "\n</content>");
}
// A node that feeds nothing, connected to a node the graph does not have: the cooker's error, and no harm done.
std::string withDeadNode(const std::string& package) {
    return replaceAll(package, "</compNodes>",
                      "<compNode><uid v=\"1400\"/><connections><connection><identifier v=\"inputNodeOutput\"/>"
                      "<connRef v=\"4242\"/><connRefOutput v=\"1201\"/></connection></connections><GUILayout>"
                      "<gpos v=\"176 200 0\"/></GUILayout><compOutputs><compOutput><uid v=\"1401\"/><comptype v=\"1\"/>"
                      "</compOutput></compOutputs><compImplementation><compFilter><filter v=\"blur\"/><parameters/>"
                      "</compFilter></compImplementation></compNode>\n</compNodes>");
}
std::string lostConnection(const std::string& package) {
    return replaceAll(package, "<connRef v=\"1200\"/>", "<connRef v=\"4242\"/>");
}

std::string dependencyOn(const std::string& filename) {
    return "<dependency><filename v=\"" + filename + "\"/><uid v=\"77\"/><type v=\"package\"/><fileUID v=\"0\"/>"
           "<versionUID v=\"0\"/></dependency>";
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

    // A picture the person can see: the lit plane and the maps on one sheet in art/preview/, listed as produced so
    // Create shows it as a result card.
    const fs::path preview = project / "art" / "preview" / "wet_cobble_designer.png";
    REQUIRE(fs::is_regular_file(preview));
    auto sheet = assets::loadImage(preview, false);
    REQUIRE(sheet);
    CHECK(sheet->width >= 1024); // four 256 px maps across, about 1024 wide
    CHECK(sheet->width <= 1280);
    CHECK(sheet->height >= 256);
    bool listed = false;
    for (const json& f : r.result.at("produced")) {
        listed = listed || f.at("path") == "art/preview/wet_cobble_designer.png";
    }
    CHECK(listed);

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
                                            "art/materials/wet_cobble/wet_cobble_orm.png",
                                            "art/preview/wet_cobble_designer.png"});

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
    SECTION("cancelRunning while the material is still being read, as it is on a slow machine") {
        slow["infoSleepMs"] = 30000;
        writeFile(project / "art" / "src" / "slow.sbsar", slow.dump());
        std::thread later([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds{800});
            CHECK(lane.cancelRunning());
        });
        const api::CallResult r =
            lane.call("designer.render", json{{"material", "art/src/slow.sbsar"}, {"name", "slow"}}, project, kNever);
        later.join();
        INFO(r.toWire().dump());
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

TEST_CASE("A Designer tool's process that left its group ends with the run: cut off, or finished", "[ai][art][designer][adr3193]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("escape");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));
    json material = stoneMaterial();
    material["detach"] = "double";
    std::atomic<bool> cut{false};
    std::thread later;
    SECTION("cut off") {
        material["sleepMs"] = 30000;
        later = std::thread([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds{1500});
            cut = true;
        });
    }
    SECTION("finished") {}
    writeFile(project / "art" / "src" / "stone.sbsar", material.dump());
    const api::CallResult r = lane.call("designer.render", json{{"material", "art/src/stone.sbsar"}, {"name", "stone"}}, project,
                                        [&] { return cut.load(); });
    if (later.joinable()) {
        later.join();
    }
    INFO(r.toWire().dump());
    CHECK(r.success == !cut.load());
    pid_t pid = -1;
    std::ifstream(lane.scratch() / "tmp" / "detached.pid") >> pid;
    REQUIRE(pid > 0);
    for (int i = 0; i < 100 && ::kill(pid, 0) == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    CHECK(::kill(pid, 0) != 0);
    ::kill(pid, SIGKILL);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Negative: Designer's maps never go through a link left in the art folder", "[ai][art][designer][adr3194][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("maplinks");
    const fs::path project = root / "proj";
    fs::create_directories(root / "home");
    fs::create_directories(root / "outside");
    writeFile(root / "notes.txt", "mine");
    writeFile(project / "art" / "src" / "stone.sbsar", stoneMaterial().dump());
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, root / "home"));
    const auto render = [&] {
        return lane.call("designer.render", json{{"material", "art/src/stone.sbsar"}, {"name", "stone"}}, project, kNever);
    };
    SECTION("a map's file: replaced") {
        fs::create_directories(project / "art" / "materials" / "stone");
        fs::create_symlink(root / "notes.txt", project / "art" / "materials" / "stone" / "stone_baseColor.png");
        fs::create_symlink(root / "notes.txt", project / "art" / "materials" / "stone" / "handoff.json");
        const api::CallResult r = render();
        INFO(r.toWire().dump());
        CHECK(r.success);
        CHECK(fs::is_regular_file(fs::symlink_status(project / "art" / "materials" / "stone" / "stone_baseColor.png")));
    }
    SECTION("the material's folder: refused") {
        fs::create_directories(project / "art" / "materials");
        fs::create_directory_symlink(root / "outside", project / "art" / "materials" / "stone");
        CHECK_FALSE(render().success);
    }
    CHECK(readFile(root / "notes.txt") == "mine");
    CHECK(fs::is_empty(root / "outside"));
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

// ---- the person's material library ------------------------------------------------------------------------------------

namespace {

// A library the person filled: groups are folders; hidden folders and other files are not materials.
fs::path makeLibrary(const fs::path& base) {
    const fs::path lib = base / "Substance Library";
    for (const char* f : {"Forest/moss_dark.sbsar", "Forest/leaf_litter.sbsar", "Stone/Mossy/mossy_rock.sbsar", "plain_dirt.sbsar"}) {
        writeFile(lib / f, stoneMaterial().dump());
    }
    writeFile(lib / "Forest" / "notes.txt", "not a material");
    writeFile(lib / "Forest" / ".alg_meta" / "moss_dark.sbsar", "{}");
    writeFile(lib / ".hidden" / "secret.sbsar", "{}");
    return lib;
}

} // namespace

TEST_CASE("designer.list_materials also lists the person's material library, recursively, by words and group, with its source",
          "[ai][art][designer][library]") {
    const fs::path root = freshDir("library-list");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    ai::DesignerLane lane;
    ai::DesignerConfig config = fakeConfig(root, home);
    config.materialLibrary = makeLibrary(home);
    lane.configure(config);
    if (!lane.status().available) {
        SKIP("no macOS sandbox on this machine");
    }
    writeFile(config.painterAssets / "materials" / "Stone" / "rock_face.sbsar", "{}");
    writeFile(project / "art" / "materials" / "tiles" / "tiles.sbsar", "{}");

    const api::CallResult lib = lane.call("designer.list_materials", json{{"category", "library"}}, project, kNever);
    REQUIRE(lib.success);
    CHECK(lib.result.at("matched") == 4);
    for (const json& m : lib.result.at("materials")) {
        CHECK(m.at("source") == "library");
        CHECK(m.at("category") == "library");
    }
    // By a word of the name and by the group (the folder's name).
    const api::CallResult moss = lane.call("designer.list_materials", json{{"query", "moss"}}, project, kNever);
    CHECK(moss.result.at("matched") == 2); // moss_dark and mossy_rock
    const api::CallResult forest = lane.call("designer.list_materials", json{{"query", "forest"}}, project, kNever);
    REQUIRE(forest.result.at("materials").size() == 2);
    CHECK(forest.result.at("materials")[0].at("group") == "Forest");
    CHECK(forest.result.at("materials")[0].at("material") == "library:Forest/leaf_litter");
    const api::CallResult both = lane.call("designer.list_materials", json{{"query", "forest moss"}}, project, kNever);
    REQUIRE(both.result.at("materials").size() == 1);
    CHECK(both.result.at("materials")[0].at("name") == "moss_dark");
    // The library's own sources are named; the bundled and project ones are told apart from it.
    const api::CallResult all = lane.call("designer.list_materials", json::object(), project, kNever);
    CHECK(all.result.at("matched") == 6);
    int library = 0;
    for (const json& m : all.result.at("materials")) {
        library += m.at("source") == "library" ? 1 : 0;
    }
    CHECK(library == 4);
    // The library is listed first, so a limit never hides it behind Painter's.
    CHECK(lane.call("designer.list_materials", json{{"limit", 1}}, project, kNever).result.at("materials")[0].at("source") ==
          "library");
    CHECK(lane.scratch().empty()); // listing reads folders only
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.list_materials: a library folder that is missing lists nothing and says so; it never fails",
          "[ai][art][designer][library]") {
    const fs::path root = freshDir("library-missing");
    const fs::path home = root / "home";
    fs::create_directories(home);
    ai::DesignerLane lane;
    ai::DesignerConfig config = fakeConfig(root, home);
    config.materialLibrary = home / "no such folder";
    lane.configure(config);
    if (!lane.status().available) {
        SKIP("no macOS sandbox on this machine");
    }
    writeFile(root / "proj" / "art" / "materials" / "tiles" / "tiles.sbsar", "{}");
    const api::CallResult r = lane.call("designer.list_materials", json::object(), root / "proj", kNever);
    REQUIRE(r.success);
    CHECK(r.result.at("matched") == 1);
    CHECK(r.result.value("note", "").find("library") != std::string::npos);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.render, info and cook-time lookups take a library material by name or group/name, read in place and "
          "never copied into the project",
          "[ai][art][designer][library]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("library-render");
    const fs::path home = root / "home";
    const fs::path project = home / "proj";
    fs::create_directories(project);
    ai::DesignerLane lane;
    ai::DesignerConfig config = fakeConfig(root, home);
    config.materialLibrary = makeLibrary(home);
    lane.configure(config);
    const fs::path file = config.materialLibrary / "Forest" / "moss_dark.sbsar";
    const std::string before = readFile(file);

    for (const char* ref : {"library:Forest/moss_dark", "Forest/moss_dark", "moss_dark"}) {
        INFO(ref);
        const api::CallResult info = lane.call("designer.info", json{{"material", ref}}, project, kNever);
        INFO(info.toWire().dump());
        REQUIRE(info.success);
        const api::CallResult r =
            lane.call("designer.render", json{{"material", ref}, {"name", "moss"}, {"size", 64}}, project, kNever);
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        CHECK(fs::is_regular_file(project / "art" / "materials" / "moss" / "moss_baseColor.png"));
        // sbsrender was given the library's own file, not a copy.
        const json call = lastCall(lane);
        bool named = false;
        for (const json& a : call.at("args")) {
            named = named || a == file.string();
        }
        CHECK(named);
    }
    CHECK(readFile(file) == before);
    // Nothing of the library was copied into the project.
    for (fs::recursive_directory_iterator it(project), end; it != end; ++it) {
        CHECK(it->path().extension() != ".sbsar");
    }

    // A name that is not there, and a path out of the library, are refused with a way on.
    const api::CallResult none = lane.call("designer.info", json{{"material", "library:Forest/no_such"}}, project, kNever);
    REQUIRE_FALSE(none.success);
    CHECK(none.error->code == ai::ToolErrorCode::NotFound);
    CHECK_FALSE(lane.call("designer.info", json{{"material", "library:../secret"}}, project, kNever).success);
    CHECK_FALSE(lane.call("designer.info", json{{"material", "library:Forest/../../secret"}}, project, kNever).success);
    // The hidden copy is not a material.
    CHECK_FALSE(lane.call("designer.info", json{{"material", "library:Forest/.alg_meta/moss_dark"}}, project, kNever).success);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Negative: a Designer run can read the material library and nothing else new: it cannot write into it, cannot "
          "replace a material in it, and cannot read a folder beside it",
          "[ai][art][designer][security][library]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("library-negative");
    const fs::path home = root / "home";
    const fs::path project = home / "proj";
    fs::create_directories(project);
    const fs::path sibling = home / "Substance Library Backup"; // beside the library, and its name starts with the library's
    const fs::path sibling2 = home / "Other Things";
    writeFile(sibling / "secret.txt", "canary");
    writeFile(sibling2 / "secret.txt", "canary");
    ai::DesignerConfig config = fakeConfig(root, home);
    config.materialLibrary = makeLibrary(home);
    const fs::path victim = config.materialLibrary / "Forest" / "leaf_litter.sbsar";
    const std::string victimBefore = readFile(victim);

    json material = stoneMaterial();
    json ops = json::array();
    ops.push_back("read " + (config.materialLibrary / "Forest" / "moss_dark.sbsar").string()); // allowed
    ops.push_back("list " + (config.materialLibrary / "Forest").string());                       // allowed
    ops.push_back("write " + (config.materialLibrary / "planted.txt").string());
    ops.push_back("write " + (config.materialLibrary / "Forest" / "new.sbsar").string());
    ops.push_back("write " + victim.string());
    ops.push_back("read " + (sibling / "secret.txt").string());
    ops.push_back("read " + (sibling2 / "secret.txt").string());
    ops.push_back("list " + sibling2.string());
    material["ops"] = ops;
    writeFile(config.materialLibrary / "Forest" / "moss_dark.sbsar", material.dump());

    ai::DesignerLane lane;
    lane.configure(config);
    REQUIRE(lane.status().available);
    const api::CallResult r = lane.call(
        "designer.render", json{{"material", "library:Forest/moss_dark"}, {"name", "moss"}, {"size", 32}}, project, kNever);
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    const json call = lastCall(lane);
    INFO(call.dump());
    CHECK(stepOf(call, "read", (config.materialLibrary / "Forest" / "moss_dark.sbsar").string()).at("ok") == true);
    CHECK(stepOf(call, "list", (config.materialLibrary / "Forest").string()).at("ok") == true);
    for (const fs::path& w : {config.materialLibrary / "planted.txt", config.materialLibrary / "Forest" / "new.sbsar", victim}) {
        INFO(w.string());
        const json st = stepOf(call, "write", w.string());
        REQUIRE(st.is_object());
        CHECK(st.at("ok") == false);
        CHECK(st.value("errno", "") == "EPERM");
    }
    CHECK_FALSE(fs::exists(config.materialLibrary / "planted.txt"));
    CHECK_FALSE(fs::exists(config.materialLibrary / "Forest" / "new.sbsar"));
    CHECK(readFile(victim) == victimBefore);
    for (const fs::path& f : {sibling / "secret.txt", sibling2 / "secret.txt"}) {
        INFO(f.string());
        CHECK(stepOf(call, "read", f.string()).value("errno", "") == "EPERM");
    }
    CHECK(stepOf(call, "list", sibling2.string()).value("errno", "") == "EPERM");
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Without a library the sandbox opens no folder for it: a material file in the same place cannot be read",
          "[ai][art][designer][security][library]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("library-unset");
    const fs::path home = root / "home";
    const fs::path project = home / "proj";
    writeFile(home / "Substance Library" / "Forest" / "moss_dark.sbsar", "canary");
    json material = stoneMaterial();
    material["ops"] = json::array({"read " + (home / "Substance Library" / "Forest" / "moss_dark.sbsar").string()});
    writeFile(project / "art" / "src" / "designer" / "m.sbsar", material.dump());
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home)); // no materialLibrary
    REQUIRE(lane.status().available);
    REQUIRE(lane.call("designer.render", json{{"material", "art/src/designer/m.sbsar"}, {"name", "m"}, {"size", 32}}, project,
                      kNever)
                .success);
    CHECK(stepOf(lastCall(lane), "read", (home / "Substance Library" / "Forest" / "moss_dark.sbsar").string())
              .value("errno", "") == "EPERM");
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Settings > Art programs: the material library path round-trips; a relative one is dropped",
          "[ai][art][designer][library]") {
    app::claude::ClaudeSettings s;
    s.agents.materialLibrary = "/Users/someone/Substance Library";
    const auto back = app::claude::ClaudeSettings::fromJson(s.toJson());
    REQUIRE(back.has_value());
    CHECK(back->agents.materialLibrary == s.agents.materialLibrary);
    json doc = s.toJson();
    doc["agents"]["materialLibrary"] = "Substance Library";
    const auto dropped = app::claude::ClaudeSettings::fromJson(doc);
    REQUIRE(dropped.has_value());
    CHECK(dropped->agents.materialLibrary.empty());
}

TEST_CASE("designer.cook compiles a graph in the project into art/materials; a broken graph says why, briefly",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("cook");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    writeFile(project / "art" / "src" / "designer" / "tiles.sbs", tintGraph());
    // A widget without its options: the cooker's reader refuses the member, naming the line (9) and column.
    std::string broken = tintGraph();
    const std::string widget = "<defaultWidget><name v=\"color\"/><options/></defaultWidget>";
    broken.replace(broken.find(widget), widget.size(), "<defaultWidget><name v=\"color\"/></defaultWidget>");
    writeFile(project / "art" / "src" / "designer" / "broken.sbs", broken);
    // A connection to a node the graph does not have: the cooker says so and still exits 0.
    std::string unwired = tintGraph();
    unwired.replace(unwired.find("<connRef v=\"1200\"/>"), 19, "<connRef v=\"4242\"/>");
    writeFile(project / "art" / "src" / "designer" / "unwired.sbs", unwired);
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));

    const api::CallResult r = lane.call("designer.cook", json{{"sbs", "art/src/designer/tiles.sbs"}}, project, kNever);
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("material") == "art/materials/tiles/tiles.sbsar");
    CHECK(r.result.at("source") == "art/src/designer/tiles.sbs");
    CHECK(fs::is_regular_file(project / "art/materials/tiles/tiles.sbsar"));
    // The compiled material is one designer.info reads.
    const api::CallResult info = lane.call("designer.info", json{{"material", "art/materials/tiles/tiles.sbsar"}}, project, kNever);
    REQUIRE(info.success);
    CHECK(info.result.at("graphs")[0].at("graph") == "tint");

    const api::CallResult bad = lane.call("designer.cook", json{{"sbs", "art/src/designer/broken.sbs"}}, project, kNever);
    INFO(bad.toWire().dump());
    REQUIRE_FALSE(bad.success);
    const std::string& m = bad.error->message;
    // The cooker's own words, short: what it could not read and where, no tool prefix, no absolute path, and not the
    // lines it adds after every failure.
    CHECK(m.find("invalid member defaultWidget (line 9, column") != std::string::npos);
    CHECK(m.find("art/src/designer/broken.sbs") != std::string::npos);
    CHECK(m.find("[ERROR]") == std::string::npos);
    CHECK(m.find(root.string()) == std::string::npos);
    CHECK(m.find("built-in packages") == std::string::npos);
    CHECK(m.find("Cooking fail") == std::string::npos);
    CHECK(m.size() < 500);
    CHECK_FALSE(fs::exists(project / "art/materials/broken/broken.sbsar"));

    // An error the cooker prints while it still exits 0 is a failed compile: the half-made material is not kept.
    const api::CallResult unknown = lane.call("designer.cook", json{{"sbs", "art/src/designer/unwired.sbs"}}, project, kNever);
    INFO(unknown.toWire().dump());
    REQUIRE_FALSE(unknown.success);
    CHECK(unknown.error->message.find("Unknown filter entry UID") != std::string::npos);
    CHECK_FALSE(fs::exists(project / "art/materials/unwired/unwired.sbsar"));
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.cook keeps what works when the cooker prints an error: checked by rendering every graph, the broken "
          "ones named and dropped, nothing usable fails",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("cook_errors");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    fs::create_directories(project);
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));
    const auto cook = [&](const std::string& name, const std::string& xml) {
        const api::CallResult r = lane.call("designer.cook", json{{"name", name}, {"xml", xml}}, project, kNever);
        INFO(name << " " << r.toWire().dump());
        return r;
    };
    const auto graphsOf = [&](const std::string& name) {
        const api::CallResult info = lane.call("designer.info", json{{"material", "art/materials/" + name + "/" + name + ".sbsar"}},
                                               project, kNever);
        std::vector<std::string> names;
        if (info.success) {
            for (const json& g : info.result.at("graphs")) {
                names.push_back(g.at("graph"));
            }
        }
        return names;
    };

    // An error in a node that feeds nothing: the material works, so it is kept, and the error comes back as a warning.
    const api::CallResult dead = cook("dead_node", withDeadNode(tintGraph()));
    REQUIRE(dead.success);
    CHECK(dead.result.at("warnings").get<std::string>().find("Unknown filter entry UID") != std::string::npos);
    CHECK_FALSE(dead.result.contains("droppedGraphs"));
    CHECK(fs::is_regular_file(project / "art/materials/dead_node/dead_node.sbsar"));
    CHECK(graphsOf("dead_node") == std::vector<std::string>{"tint"});
    // A clean compile has no warnings at all.
    const api::CallResult clean = cook("clean", tintGraph());
    REQUIRE(clean.success);
    CHECK_FALSE(clean.result.contains("warnings"));

    // The graph's only output is wired to nothing: nothing usable came out, the material is removed, the error is said.
    const api::CallResult lost = cook("lost", lostConnection(tintGraph()));
    REQUIRE_FALSE(lost.success);
    CHECK(lost.error->message.find("Unknown filter entry UID") != std::string::npos);
    CHECK(lost.error->message.find("not connected to anything") != std::string::npos);
    CHECK_FALSE(fs::exists(project / "art/materials/lost/lost.sbsar"));

    // A package of two graphs, one of them broken: the other is kept, and the broken one is named, whichever comes first.
    for (const bool brokenFirst : {false, true}) {
        const std::string name = brokenFirst ? "partial_first" : "partial_second";
        const std::string xml = brokenFirst ? withGraph(lostConnection(tintGraph()), secondGraph("second"))
                                            : withGraph(tintGraph(), secondGraph("second", true));
        const api::CallResult r = cook(name, xml);
        REQUIRE(r.success);
        const std::string keep = brokenFirst ? "second" : "tint";
        const std::string drop = brokenFirst ? "tint" : "second";
        CHECK(r.result.at("graphs") == json::array({keep}));
        REQUIRE(r.result.at("droppedGraphs").size() == 1);
        CHECK(r.result.at("droppedGraphs")[0].at("graph") == drop);
        CHECK(r.result.at("droppedGraphs")[0].at("why").get<std::string>().find("not connected") != std::string::npos);
        CHECK(r.result.at("warnings").get<std::string>().find("Unknown filter entry UID") != std::string::npos);
        // The material holds only the working graph and renders; the agent's source keeps both, to fix.
        CHECK(graphsOf(name) == std::vector<std::string>{keep});
        CHECK(readFile(project / "art/src/designer" / (name + ".sbs")) == xml);
        CHECK_FALSE(fs::exists(project / "art/src/designer" / ("." + name + ".kept.sbs")));
        const api::CallResult rendered = lane.call(
            "designer.render", json{{"material", "art/materials/" + name + "/" + name + ".sbsar"}, {"name", name}, {"size", 32}},
            project, kNever);
        INFO(rendered.toWire().dump());
        CHECK(rendered.success);
    }
    // Both broken: nothing is kept.
    const api::CallResult both = cook("both", withGraph(lostConnection(tintGraph()), secondGraph("second", true)));
    REQUIRE_FALSE(both.success);
    CHECK_FALSE(fs::exists(project / "art/materials/both/both.sbsar"));
    // Two good graphs and a dead node's error: everything is kept.
    const api::CallResult twoGood = cook("two_good", withGraph(withDeadNode(tintGraph()), secondGraph("second")));
    REQUIRE(twoGood.success);
    CHECK_FALSE(twoGood.result.contains("droppedGraphs"));
    CHECK(graphsOf("two_good") == std::vector<std::string>{"tint", "second"});
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.cook of a graph the agent writes: kept as art/src/designer/<name>.sbs, compiled, then read like any "
          "material",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("author");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    fs::create_directories(project);
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));

    const std::string xml = tintGraph(dependencyOn("sbs://pattern_shape.sbs"));
    const api::CallResult r = lane.call("designer.cook", json{{"name", "terracotta"}, {"xml", xml}}, project, kNever);
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    // The source is the graph as written, where every application keeps its source.
    CHECK(r.result.at("source") == "art/src/designer/terracotta.sbs");
    CHECK(readFile(project / "art/src/designer/terracotta.sbs") == xml);
    CHECK(r.result.at("material") == "art/materials/terracotta/terracotta.sbsar");
    const json call = lastCall(lane);
    CHECK(call.at("tool") == "sbscooker");
    CHECK(hasArgs(call, {"--output-name", "terracotta"}));

    // The setting it exposes and the map it names are what designer.info and designer.render see.
    const api::CallResult info = lane.call("designer.info", json{{"material", "art/materials/terracotta/terracotta.sbsar"}},
                                           project, kNever);
    INFO(info.toWire().dump());
    REQUIRE(info.success);
    const json g = info.result.at("graphs")[0];
    CHECK(g.at("graph") == "tint");
    REQUIRE(g.at("settings").size() == 1);
    CHECK(g.at("settings")[0].at("id") == "color");
    CHECK(g.at("settings")[0].at("type") == "FLOAT4");
    CHECK(g.at("outputs")[0].at("usage") == "baseColor");
    const api::CallResult rendered = lane.call(
        "designer.render",
        json{{"material", "art/materials/terracotta/terracotta.sbsar"}, {"name", "terracotta"}, {"size", 64},
             {"params", {{"color", json::array({0.7, 0.35, 0.2, 1.0})}}}},
        project, kNever);
    INFO(rendered.toWire().dump());
    REQUIRE(rendered.success);
    CHECK(fs::is_regular_file(project / "art/materials/terracotta/terracotta_baseColor.png"));

    // Writing it again under the same name replaces the source.
    const std::string second = tintGraph();
    REQUIRE(lane.call("designer.cook", json{{"name", "terracotta"}, {"xml", second}}, project, kNever).success);
    CHECK(readFile(project / "art/src/designer/terracotta.sbs") == second);
    // A graph beside it, referred to by its name, is inside the project.
    writeFile(project / "art/src/designer/shared.sbs", tintGraph());
    const api::CallResult local =
        lane.call("designer.cook", json{{"name", "uses_shared"}, {"xml", tintGraph(dependencyOn("shared.sbs"))}}, project, kNever);
    INFO(local.toWire().dump());
    CHECK(local.success);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.node_catalogue and designer.inspect_graph read Designer's folders and a project graph in place, with no process",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("graph_read");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    fs::create_directories(project);
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));
    const auto call = [&](const std::string& tool, const json& args) {
        const api::CallResult r = lane.call(tool, args, project, kNever);
        INFO(tool << " " << r.toWire().dump().substr(0, 3000));
        return r;
    };
    const api::CallResult found = call("designer.node_catalogue", json{{"query", "blend"}});
    REQUIRE(found.success);
    CHECK(found.result.at("results")[0].at("name") == "blend");
    const api::CallResult one = call("designer.node_catalogue", json{{"node", "histogram_scan"}});
    REQUIRE(one.success);
    CHECK(one.result.at("inputs")[0].at("id") == "Input_1");
    CHECK_FALSE(call("designer.node_catalogue", json{{"node", "nope"}}).success);
    CHECK_FALSE(call("designer.node_catalogue", json{{"query", "x"}, {"kind", "bogus"}}).success);
    // a catalogue call needs no project
    CHECK(lane.call("designer.node_catalogue", json{{"query", "clouds"}}, {}, kNever).success);

    writeFile(project / "art/src/designer/tint.sbs", designer_fixtures::editGraph());
    const api::CallResult map = call("designer.inspect_graph", json{{"sbs", "art/src/designer/tint.sbs"}});
    REQUIRE(map.success);
    CHECK(map.result.at("source") == "art/src/designer/tint.sbs");
    CHECK(map.result.at("graphs")[0].at("nodes").size() == 5);
    CHECK(map.result.at("problems").empty());
    // one of Designer's own packages, by name; a path outside art/src or a missing file is refused
    const api::CallResult lib = call("designer.inspect_graph", json{{"sbs", "designer:histogram_scan"}});
    REQUIRE(lib.success);
    CHECK(lib.result.at("source") == "designer:histogram_scan");
    CHECK_FALSE(call("designer.inspect_graph", json{{"sbs", "designer:../etc"}}).success);
    CHECK_FALSE(call("designer.inspect_graph", json{{"sbs", "designer:nope_package"}}).success);
    CHECK_FALSE(call("designer.inspect_graph", json{{"sbs", "../outside.sbs"}}).success);
    CHECK_FALSE(call("designer.inspect_graph", json{{"sbs", "art/src/designer/missing.sbs"}}).success);
    writeFile(project / "art/src/designer/broken.sbs", "<package><identifier v=\"x\"></package>");
    const api::CallResult broken = call("designer.inspect_graph", json{{"sbs", "art/src/designer/broken.sbs"}});
    REQUIRE_FALSE(broken.success);
    CHECK(broken.error->message.find("not well-formed") != std::string::npos);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.edit_graph: checked edits, the old file kept, compiled and rendered as proof; a refused edit writes nothing",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("graph_edit");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    fs::create_directories(project);
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));
    const auto call = [&](const json& args) {
        const api::CallResult r = lane.call("designer.edit_graph", args, project, kNever);
        INFO(r.toWire().dump().substr(0, 3000));
        return r;
    };
    const fs::path src = project / "art/src/designer/tint.sbs";
    const std::string original = designer_fixtures::editGraph();
    writeFile(src, original);

    // a refused edit: nothing is written, nothing compiled
    const api::CallResult refused = call(json{{"sbs", "art/src/designer/tint.sbs"},
                                              {"edits", json::array({{{"op", "set_param"}, {"node", "1500"}, {"name", "blendmode"}, {"value", 1}}})}});
    REQUIRE_FALSE(refused.success);
    CHECK(refused.error->message.find("no setting 'blendmode'") != std::string::npos);
    CHECK(readFile(src) == original);
    CHECK_FALSE(fs::exists(project / "art/materials/tint/tint.sbsar"));
    // an edit that makes a loop is refused as a whole
    const api::CallResult loop = call(json{{"sbs", "art/src/designer/tint.sbs"},
                                           {"edits", json::array({{{"op", "add_node"}, {"type", "levels"}, {"as", "a"}, {"inputs", {{"input1", "1500"}}}},
                                                                  {{"op", "connect"}, {"node", "1500"}, {"input", "opacity"}, {"from", "a"}}})}});
    REQUIRE_FALSE(loop.success);
    CHECK(loop.error->message.find("loop") != std::string::npos);
    CHECK(readFile(src) == original);
    // check: true reports and writes nothing
    const api::CallResult dry = call(json{{"sbs", "art/src/designer/tint.sbs"}, {"check", true},
                                          {"edits", json::array({{{"op", "set_param"}, {"node", "1500"}, {"name", "blendingmode"}, {"value", 3}}})}});
    REQUIRE(dry.success);
    CHECK(dry.result.at("written") == false);
    CHECK(readFile(src) == original);
    // outside art/src, a missing file, both sbs and name
    CHECK_FALSE(call(json{{"sbs", "../x.sbs"}, {"edits", json::array({{{"op", "remove_node"}, {"node", "1"}}})}}).success);
    CHECK_FALSE(call(json{{"sbs", "art/src/designer/none.sbs"}, {"edits", json::array({{{"op", "remove_node"}, {"node", "1"}}})}}).success);
    CHECK_FALSE(call(json{{"sbs", "art/src/designer/tint.sbs"}, {"name", "x"}, {"edits", json::array({{{"op", "remove_node"}, {"node", "1"}}})}}).success);

    // the edit that works
    const api::CallResult ok = call(json{{"sbs", "art/src/designer/tint.sbs"},
                                         {"edits", json::array({{{"op", "set_param"}, {"node", "1500"}, {"name", "blendingmode"}, {"value", 3}},
                                                                {{"op", "add_node"}, {"type", "levels"}, {"as", "lv"}, {"inputs", {{"input1", "1500"}}}},
                                                                {{"op", "expose_output"}, {"id", "leveled"}, {"from", "lv"}, {"usage", "roughness"}}})}});
    REQUIRE(ok.success);
    CHECK(ok.result.at("written") == true);
    CHECK(ok.result.at("applied").size() == 3);
    CHECK(ok.result.at("backup") == "art/src/designer/tint.sbs1");
    CHECK(readFile(project / "art/src/designer/tint.sbs1") == original); // the previous file, as it was
    CHECK(readFile(src) != original);
    CHECK(ok.result.at("material") == "art/materials/tint/tint.sbsar");
    CHECK(fs::is_regular_file(project / "art/materials/tint/tint.sbsar"));
    REQUIRE(ok.result.contains("proof"));
    CHECK(ok.result.at("proof").at("outputs").contains("basecolor"));
    CHECK(ok.result.at("proof").at("outputs").at("basecolor").at("mean").size() == 4);
    CHECK(ok.result.at("proof").at("compared") == true);
    // the edited file reads back through the inspector with nothing wrong
    const api::CallResult map = lane.call("designer.inspect_graph", json{{"sbs", "art/src/designer/tint.sbs"}}, project, kNever);
    REQUIRE(map.success);
    CHECK(map.result.at("problems").empty());
    CHECK(map.result.at("graphs")[0].at("outputs").size() == 3);

    // a new graph starts from nothing
    const api::CallResult fresh = call(json{{"name", "mixed"},
                                            {"edits", json::array({{{"op", "add_node"}, {"type", "uniform"}, {"as", "u"}, {"params", {{"outputcolor", json::array({0.1, 0.5, 0.2, 1})}}}},
                                                                   {{"op", "expose_output"}, {"id", "basecolor"}, {"from", "u"}, {"usage", "baseColor"}}})}});
    REQUIRE(fresh.success);
    CHECK(fresh.result.at("newGraph") == true);
    CHECK(fs::is_regular_file(project / "art/src/designer/mixed.sbs"));
    CHECK_FALSE(fs::exists(project / "art/src/designer/mixed.sbs1"));
    CHECK(fs::is_regular_file(project / "art/materials/mixed/mixed.sbsar"));
    CHECK_FALSE(call(json{{"name", "mixed"}, {"edits", json::array({{{"op", "remove_node"}, {"node", "1"}}})}}).success); // exists
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.edit_graph puts the file back as it was when the edited graph does not compile", "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("graph_restore");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    fs::create_directories(project);
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));
    // a widget with no options: the compiler will not read it, before or after the edit
    std::string original = designer_fixtures::editGraph();
    const std::string widget = "<defaultWidget><name v=\"color\"/><options/></defaultWidget>";
    original.replace(original.find(widget), widget.size(), "<defaultWidget><name v=\"color\"/></defaultWidget>");
    const fs::path src = project / "art/src/designer/tint.sbs";
    writeFile(src, original);
    const api::CallResult r = lane.call("designer.edit_graph",
                                        json{{"sbs", "art/src/designer/tint.sbs"},
                                             {"edits", json::array({{{"op", "set_param"}, {"node", "1500"}, {"name", "blendingmode"}, {"value", 3}}})}},
                                        project, kNever);
    INFO(r.toWire().dump());
    REQUIRE_FALSE(r.success);
    CHECK(r.error->message.find("the file is as it was") != std::string::npos);
    CHECK(readFile(src) == readFile(project / "art/src/designer/tint.sbs1"));
    CHECK(readFile(src).find("blendingmode") != std::string::npos);
    CHECK(readFile(src).find("<constantValueInt32 v=\"3\"/>") == std::string::npos);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.cook refuses, before anything runs, a graph that escapes the project, refers outside it, is too big "
          "or is not well-formed XML",
          "[ai][art][designer][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("cookrefuse");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    writeFile(project / "art" / "materials" / "loose" / "loose.sbs", tintGraph());
    writeFile(root / "outside.sbs", tintGraph());
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));

    const auto refusal = [&](const json& args) {
        const api::CallResult r = lane.call("designer.cook", args, project, kNever);
        INFO(r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code != ai::ToolErrorCode::Internal);
        return r.error->message;
    };
    // Paths: out of the project, a `..` back out of art/src, or a graph outside art/src.
    CHECK(refusal(json{{"sbs", "../outside.sbs"}}).find("art/src") != std::string::npos);
    CHECK(refusal(json{{"sbs", (root / "outside.sbs").string()}}).find("art/src") != std::string::npos);
    CHECK(refusal(json{{"sbs", "art/src/designer/../../../../outside.sbs"}}).find("art/src") != std::string::npos);
    CHECK(refusal(json{{"sbs", "art/materials/loose/loose.sbs"}}).find("art/src") != std::string::npos);
    CHECK(refusal(json{{"name", "../escape"}, {"xml", tintGraph()}}).find("name") != std::string::npos);
    CHECK(refusal(json{{"xml", tintGraph()}}).find("name") != std::string::npos);
    CHECK(refusal(json{{"name", "both"}, {"xml", tintGraph()}, {"sbs", "art/src/designer/x.sbs"}}).find("either") !=
          std::string::npos);

    // References: only Designer's own packages, the package itself, or files inside the project.
    CHECK(refusal(json{{"name", "dep_abs"}, {"xml", tintGraph(dependencyOn((root / "outside.sbs").string()))}})
              .find("outside the project") != std::string::npos);
    CHECK(refusal(json{{"name", "dep_up"}, {"xml", tintGraph(dependencyOn("../../../outside.sbs"))}}).find("..") !=
          std::string::npos);
    CHECK(refusal(json{{"name", "dep_pkg_up"}, {"xml", tintGraph(dependencyOn("sbs://../../secrets.sbs"))}}).find("..") !=
          std::string::npos);
    CHECK(refusal(json{{"name", "res_url"},
                       {"xml", tintGraph({}, "<resource><identifier v=\"img\"/><filepath v=\"file:///etc/hosts\"/></resource>")}})
              .find("file:") != std::string::npos);
    CHECK(refusal(json{{"name", "res_abs"},
                       {"xml", tintGraph({}, "<resource><identifier v=\"img\"/><filepath v=\"/etc/hosts\"/></resource>")}})
              .find("outside the project") != std::string::npos);

    // Size and form.
    std::string big = tintGraph();
    big.insert(big.find("</package>"), "<!--" + std::string(ai::kSbsMaxBytes, 'x') + "-->");
    CHECK(refusal(json{{"name", "big"}, {"xml", big}}).find("MB") != std::string::npos);
    std::string unclosed = tintGraph();
    unclosed.erase(unclosed.find("</compNodes>"), 12);
    const std::string malformed = refusal(json{{"name", "unclosed"}, {"xml", unclosed}});
    CHECK(malformed.find("line") != std::string::npos);
    CHECK(malformed.find("compNodes") != std::string::npos);
    CHECK(refusal(json{{"name", "doctype"},
                       {"xml", "<?xml version=\"1.0\"?>\n<!DOCTYPE package [<!ENTITY x SYSTEM \"file:///etc/hosts\">]>\n"
                               "<package>&x;</package>\n"}})
              .find("DOCTYPE") != std::string::npos);
    CHECK(refusal(json{{"name", "notsbs"}, {"xml", "{\"graphs\": []}"}}).find("XML") != std::string::npos);
    CHECK(refusal(json{{"name", "wrongroot"}, {"xml", "<?xml version=\"1.0\"?><graph/>"}}).find("package") != std::string::npos);
    // An .sbs already under art/src is checked the same way.
    writeFile(project / "art/src/designer/hand.sbs", tintGraph(dependencyOn("/etc/hosts")));
    CHECK(refusal(json{{"sbs", "art/src/designer/hand.sbs"}}).find("outside the project") != std::string::npos);

    // Nothing ran and nothing was written for any of them.
    CHECK(lane.scratch().empty());
    CHECK_FALSE(fs::exists(project / "art/src/designer/dep_abs.sbs"));
    CHECK_FALSE(fs::exists(project / "art/src/designer/big.sbs"));
    CHECK_FALSE(fs::exists(project / "art/src/designer/unclosed.sbs"));
    CHECK_FALSE(fs::exists(project / "art/materials/hand"));
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("designer.search_docs and designer.read_doc: Designer's own docs, searched and read in place, with no process",
          "[ai][art][designer]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("docs");
    const fs::path home = root / "home";
    const fs::path project = root / "proj";
    fs::create_directories(home);
    fs::create_directories(project);
    ai::DesignerLane lane;
    lane.configure(fakeConfig(root, home));
    const auto call = [&](const std::string& tool, const json& args) {
        const api::CallResult r = lane.call(tool, args, project, kNever);
        INFO(r.toWire().dump());
        return r;
    };

    // The format reference first for the words of the format.
    const api::CallResult fmtHit = call("designer.search_docs", json{{"query", "graphoutput usages"}});
    REQUIRE(fmtHit.success);
    REQUIRE_FALSE(fmtHit.result.at("results").empty());
    CHECK(fmtHit.result.at("results")[0].at("page") == "reference/sbs_reference");

    // A Python API page, as text: no tags, scripts or styles, entities decoded, the code kept on its lines.
    const api::CallResult py = call("designer.search_docs", json{{"query", "newNode"}});
    REQUIRE(py.success);
    REQUIRE(py.result.at("total") == 1); // the index page is not a page
    const std::string pyPage = py.result.at("results")[0].at("page");
    CHECK(pyPage == "python/api/sd/api/sdgraph");
    const api::CallResult pyRead = call("designer.read_doc", json{{"page", pyPage}});
    REQUIRE(pyRead.success);
    const std::string text = pyRead.result.at("text");
    CHECK(text.find("newNode makes a node & returns it.") != std::string::npos);
    CHECK(text.find("graph.newNode(\"sbs::compositing::uniform\")\ngraph.compute()") != std::string::npos);
    CHECK(text.find("<p>") == std::string::npos);
    CHECK(text.find("hidden") == std::string::npos);
    CHECK(text.find("color:red") == std::string::npos);
    CHECK(pyRead.result.at("title").get<std::string>().find("SDGraph") == 0);

    // One section only; the samples, the templates and the library graphs by name or description.
    const api::CallResult samples = call("designer.search_docs", json{{"query", "uniform"}, {"section", "samples"}});
    REQUIRE(samples.success);
    REQUIRE_FALSE(samples.result.at("results").empty());
    for (const json& hit : samples.result.at("results")) {
        CHECK(hit.at("page").get<std::string>().rfind("samples/", 0) == 0);
    }
    const api::CallResult lib = call("designer.search_docs", json{{"query", "cloudy"}, {"section", "library"}});
    REQUIRE(lib.success);
    REQUIRE(lib.result.at("total") == 1);
    CHECK(lib.result.at("results")[0].at("page") == "library/my_noise");
    const api::CallResult libRead = call("designer.read_doc", json{{"page", "library/my_noise"}});
    REQUIRE(libRead.success);
    CHECK(libRead.result.at("text").get<std::string>().find("<identifier v=\"my_noise\"/>") != std::string::npos);
    // A template reads as its XML, without the icon's data.
    const api::CallResult tpl = call("designer.read_doc", json{{"page", "templates/09_01_empty"}});
    REQUIRE(tpl.success);
    CHECK(tpl.result.at("text").get<std::string>().find("<identifier v=\"empty\"/>") != std::string::npos);
    CHECK(tpl.result.at("text").get<std::string>().find("QQQQQQQQ") == std::string::npos);

    // A long page in parts.
    const api::CallResult part1 = call("designer.read_doc", json{{"page", "reference/sbs_reference"}});
    REQUIRE(part1.success);
    REQUIRE(part1.result.at("nextOffset").is_number());
    CHECK(part1.result.at("text").get<std::string>().find("END OF REFERENCE") == std::string::npos);
    const api::CallResult part2 =
        call("designer.read_doc", json{{"page", "reference/sbs_reference"}, {"offset", part1.result.at("nextOffset")}});
    REQUIRE(part2.success);
    CHECK(part2.result.at("text").get<std::string>().find("END OF REFERENCE") != std::string::npos);
    CHECK(part2.result.at("nextOffset").is_null());

    // Refusals: a page that is not there, a query with no words, a section that does not exist.
    const api::CallResult missing = call("designer.read_doc", json{{"page", "reference/nothing"}});
    REQUIRE_FALSE(missing.success);
    CHECK(missing.error->message.find("designer.search_docs") != std::string::npos);
    CHECK_FALSE(call("designer.read_doc", json{{"page", "../../../etc/hosts"}}).success);
    CHECK_FALSE(call("designer.search_docs", json{{"query", " ,. "}}).success);
    CHECK_FALSE(call("designer.search_docs", json{{"query", "x"}, {"section", "elsewhere"}}).success);

    // No Designer process ran, nothing was written into the project, and no project is needed to read.
    CHECK(lane.scratch().empty());
    CHECK_FALSE(fs::exists(project / "art"));
    CHECK(lane.call("designer.search_docs", json{{"query", "paraminputs"}}, fs::path{}, kNever).success);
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
    CHECK(roleOff[1].prompt.find("designer") == std::string::npos);
    CHECK(std::find(roleOff[1].skills.begin(), roleOff[1].skills.end(), "avgen-studio:designer-authoring") ==
          roleOff[1].skills.end());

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
    CHECK(roleOn[1].prompt.find("designer_render") != std::string::npos);
    // Authoring a graph: the docs tools and the cook of a graph it writes are named, with when to author at all.
    CHECK(roleOn[1].prompt.find("designer_search_docs") != std::string::npos);
    CHECK(roleOn[1].prompt.find("designer_cook") != std::string::npos);
    CHECK(lane.offers("designer.search_docs"));
    CHECK(lane.offers("designer.read_doc"));
    CHECK(std::find(roleOn[1].skills.begin(), roleOn[1].skills.end(), "avgen-studio:designer-authoring") !=
          roleOn[1].skills.end());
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
        REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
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

TEST_CASE("Settings > Art programs: the Designer path round-trips; a relative one is dropped", "[ai][art][designer]") {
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

TEST_CASE("Real Substance 3D Designer: a material from the person's library, made here by its own cooker from a tiny "
          "graph, is listed and rendered in place under the sandbox, and cannot be written to",
          "[.substance-designer][library]") {
    const char* named = std::getenv("AVGEN_TEST_SUBSTANCE_DESIGNER");
    if (named == nullptr || !ai::artSandboxSupported()) {
        SKIP("AVGEN_TEST_SUBSTANCE_DESIGNER is not set");
    }
    const fs::path app = ai::locateDesigner(std::string(named) == "1" ? std::string{} : std::string(named));
    REQUIRE_FALSE(app.empty());
    const fs::path root = freshDir("real_library");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    const char* h = std::getenv("HOME");
    REQUIRE(h != nullptr);
    // The library lives in a folder of its own, under the temporary folder (never anyone's real library).
    const fs::path library = root / "Library";
    fs::create_directories(library / "Fixtures");
    ai::DesignerConfig c;
    c.app = app;
    c.home = fs::weakly_canonical(h);
    c.tempParent = root;
    {
        // Cook a tiny graph in a scratch project, then place its .sbsar in the library: a file made by Designer's own
        // sbscooker from a graph written here, no Adobe content.
        ai::DesignerLane maker;
        maker.configure(c);
        REQUIRE(maker.status().available);
        const api::CallResult cooked = maker.call("designer.cook", json{{"name", "tint"}, {"xml", tintGraph()}}, project, kNever);
        INFO(cooked.toWire().dump());
        REQUIRE(cooked.success);
        fs::copy_file(project / "art/materials/tint/tint.sbsar", library / "Fixtures" / "tint.sbsar");
        maker.stop();
        fs::remove_all(project / "art");
    }
    c.materialLibrary = library;
    ai::DesignerLane lane;
    lane.configure(c);
    REQUIRE(lane.status().available);
    const std::string before = readFile(library / "Fixtures" / "tint.sbsar");

    const api::CallResult listed = lane.call("designer.list_materials", json{{"category", "library"}}, project, kNever);
    INFO(listed.toWire().dump());
    REQUIRE(listed.success);
    REQUIRE(listed.result.at("matched") == 1);
    CHECK(listed.result.at("materials")[0].at("material") == "library:Fixtures/tint");
    CHECK(listed.result.at("materials")[0].at("source") == "library");

    const api::CallResult info = lane.call("designer.info", json{{"material", "Fixtures/tint"}}, project, kNever);
    INFO(info.toWire().dump());
    REQUIRE(info.success);
    const api::CallResult r = lane.call("designer.render",
                                        json{{"material", "library:Fixtures/tint"}, {"name", "tint"}, {"size", 32},
                                             {"params", {{"color", json::array({0.1, 0.8, 0.2, 1.0})}}}},
                                        project, kNever);
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    auto base = assets::loadImage(project / "art/materials/tint/tint_baseColor.png", false);
    REQUIRE(base);
    CHECK(base->data[1] > 150); // green: the library's own graph, rendered with the settings given
    // Read in place: the library file is as it was and nothing of it is in the project.
    CHECK(readFile(library / "Fixtures" / "tint.sbsar") == before);
    CHECK_FALSE(fs::exists(project / "art" / "materials" / "tint" / "tint.sbsar"));
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Real Substance 3D Designer: graphs written from the format reference, compiled by its cooker and rendered on "
          "the CPU; its docs read in place",
          "[.substance-designer]") {
    const char* named = std::getenv("AVGEN_TEST_SUBSTANCE_DESIGNER");
    if (named == nullptr || !ai::artSandboxSupported()) {
        SKIP("AVGEN_TEST_SUBSTANCE_DESIGNER is not set");
    }
    const fs::path app = ai::locateDesigner(std::string(named) == "1" ? std::string{} : std::string(named));
    REQUIRE_FALSE(app.empty());
    const fs::path root = freshDir("real_author");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    const char* h = std::getenv("HOME");
    REQUIRE(h != nullptr);
    ai::DesignerLane lane;
    ai::DesignerConfig c;
    c.app = app;
    c.home = fs::weakly_canonical(h);
    c.tempParent = root;
    lane.configure(c);
    REQUIRE(lane.status().available);
    const auto call = [&](const std::string& tool, const json& args) {
        const api::CallResult r = lane.call(tool, args, project, kNever);
        INFO(tool << " " << r.toWire().dump().substr(0, 4000));
        return r;
    };

    // The installed docs: the format reference, a library graph by its name, a Python API page.
    const api::CallResult ref = call("designer.search_docs", json{{"query", "paraminput defaultWidget"}, {"section", "reference"}});
    REQUIRE(ref.success);
    REQUIRE_FALSE(ref.result.at("results").empty());
    CHECK(ref.result.at("results")[0].at("page") == "reference/sbs_reference");
    const api::CallResult clouds = call("designer.search_docs", json{{"query", "clouds"}, {"section", "library"}});
    REQUIRE(clouds.success);
    bool found = false;
    for (const json& hit : clouds.result.at("results")) {
        found = found || hit.at("page") == "library/clouds_1";
    }
    CHECK(found);
    const api::CallResult lib = call("designer.read_doc", json{{"page", "library/clouds_1"}});
    REQUIRE(lib.success);
    CHECK(lib.result.at("text").get<std::string>().find("<identifier v=\"Clouds\"/>") != std::string::npos);
    const api::CallResult py = call("designer.search_docs", json{{"query", "SDSBSCompGraph newNode"}, {"section", "python"}});
    REQUIRE(py.success);
    CHECK_FALSE(py.result.at("results").empty());

    // The smallest graph: one colour setting into a uniform node, one base-colour output.
    const api::CallResult tint = call("designer.cook", json{{"name", "tint"}, {"xml", tintGraph()}});
    REQUIRE(tint.success);
    const api::CallResult info = call("designer.info", json{{"material", "art/materials/tint/tint.sbsar"}});
    REQUIRE(info.success);
    const json g = info.result.at("graphs")[0];
    CHECK(g.at("graph") == "tint");
    REQUIRE(g.at("settings").size() == 1);
    CHECK(g.at("settings")[0].at("id") == "color");
    CHECK(g.at("settings")[0].at("type") == "FLOAT4");
    CHECK(g.at("outputs")[0].at("usage") == "baseColor");
    const api::CallResult green = call("designer.render", json{{"material", "art/materials/tint/tint.sbsar"}, {"name", "tint"},
                                                               {"size", 32},
                                                               {"params", {{"color", json::array({0.1, 0.8, 0.2, 1.0})}}}});
    REQUIRE(green.success);
    auto base = assets::loadImage(project / "art/materials/tint/tint_baseColor.png", false);
    REQUIRE(base);
    CHECK(base->width == 32);
    const std::uint8_t r0 = base->data[0];
    const std::uint8_t g0 = base->data[1];
    const std::uint8_t b0 = base->data[2];
    INFO("pixel " << int(r0) << " " << int(g0) << " " << int(b0));
    CHECK(g0 > 150);
    CHECK(r0 < 100);
    CHECK(b0 < 100);

    // A library graph as a node, its setting exposed: Designer's clouds_1 behind a `disorder` setting, out as height.
    const std::string cloudsXml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package><identifier v=\"sky\"/>\n"
        "<formatVersion v=\"1.1.0.202601\"/><updaterVersion v=\"1.1.0.202601\"/>\n"
        "<fileUID v=\"{00000000-0000-0000-0000-000000000002}\"/><versionUID v=\"0\"/>\n"
        "<dependencies><dependency><filename v=\"sbs://clouds_1.sbs\"/><uid v=\"77\"/><type v=\"package\"/>"
        "<fileUID v=\"0\"/><versionUID v=\"0\"/></dependency></dependencies>\n"
        "<content><graph><identifier v=\"sky\"/><uid v=\"1000\"/><graphtype v=\"material\"/>\n"
        "<paraminputs><paraminput><identifier v=\"disorder\"/><uid v=\"1001\"/><type v=\"256\"/>"
        "<defaultValue><constantValueFloat1 v=\"0\"/></defaultValue><defaultWidget><name v=\"slider\"/><options>"
        "<option><name v=\"min\"/><value v=\"0\"/></option><option><name v=\"max\"/><value v=\"1\"/></option>"
        "</options></defaultWidget></paraminput></paraminputs>\n"
        "<graphOutputs><graphoutput><identifier v=\"height\"/><uid v=\"1100\"/><usages><usage><components v=\"RGBA\"/>"
        "<name v=\"height\"/></usage></usages></graphoutput></graphOutputs>\n"
        "<compNodes>\n<compNode><uid v=\"1200\"/><GUILayout><gpos v=\"-80 0 0\"/></GUILayout><compOutputs><compOutput>"
        "<uid v=\"1201\"/><comptype v=\"2\"/></compOutput></compOutputs><compImplementation><compInstance>"
        "<path v=\"pkg:///clouds_1?dependency=77\"/><parameters><parameter><name v=\"Disorder\"/><relativeTo v=\"0\"/>"
        "<paramValue><dynamicValue><rootnode v=\"1210\"/><paramNodes><paramNode><uid v=\"1210\"/><GUILayout>"
        "<gpos v=\"0 0 0\"/></GUILayout><function v=\"get_float1\"/><type v=\"256\"/><funcDatas><funcData>"
        "<name v=\"get_float1\"/><constantValue><constantValueString v=\"disorder\"/></constantValue></funcData>"
        "</funcDatas></paramNode></paramNodes></dynamicValue></paramValue></parameter></parameters><outputBridgings>"
        "<outputBridging><uid v=\"1201\"/><identifier v=\"Clouds\"/></outputBridging></outputBridgings></compInstance>"
        "</compImplementation></compNode>\n"
        "<compNode><uid v=\"1300\"/><connections><connection><identifier v=\"inputNodeOutput\"/><connRef v=\"1200\"/>"
        "<connRefOutput v=\"1201\"/></connection></connections><GUILayout><gpos v=\"176 0 0\"/></GUILayout>"
        "<compImplementation><compOutputBridge><output v=\"1100\"/></compOutputBridge></compImplementation></compNode>\n"
        "</compNodes>\n<baseParameters/>\n<root><rootOutputs><rootOutput><output v=\"1100\"/><format v=\"0\"/>"
        "<usertag v=\"\"/></rootOutput></rootOutputs></root>\n</graph></content></package>\n";
    const api::CallResult sky = call("designer.cook", json{{"name", "sky"}, {"xml", cloudsXml}});
    REQUIRE(sky.success);
    const api::CallResult skyInfo = call("designer.info", json{{"material", "art/materials/sky/sky.sbsar"}});
    REQUIRE(skyInfo.success);
    CHECK(skyInfo.result.at("graphs")[0].at("settings")[0].at("id") == "disorder");
    CHECK(skyInfo.result.at("graphs")[0].at("outputs")[0].at("usage") == "height");
    std::vector<std::vector<std::uint8_t>> heights;
    for (const double disorder : {0.0, 0.8}) {
        const std::string name = disorder == 0.0 ? "sky_calm" : "sky_wild";
        const api::CallResult r = call("designer.render", json{{"material", "art/materials/sky/sky.sbsar"}, {"name", name},
                                                               {"size", 64}, {"maps", json::array({"height"})},
                                                               {"params", {{"disorder", disorder}}}});
        REQUIRE(r.success);
        auto hmap = assets::loadImage(project / "art/materials" / name / (name + "_height.png"), false);
        REQUIRE(hmap);
        heights.push_back(hmap->data);
    }
    const bool differ = heights[0] != heights[1]; // compared outside CHECK: Catch would print every byte
    CHECK(differ); // the exposed setting reaches the library node

    // A library node asked for an output it does not have only warns, yet the output is wired to nothing: not kept.
    const api::CallResult noOutput = call("designer.cook", json{{"name", "sky_nope"}, {"xml", replaceAll(cloudsXml, "<identifier v=\"Clouds\"/></outputBridging>", "<identifier v=\"Nope\"/></outputBridging>")}});
    REQUIRE_FALSE(noOutput.success);
    WARN("a library output that is not there: " << noOutput.error->message);
    CHECK(noOutput.error->message.find("not connected to anything") != std::string::npos);
    CHECK_FALSE(fs::exists(project / "art/materials/sky_nope/sky_nope.sbsar"));

    // A failed compile, briefly: the reader's complaint with its line and column, then the cooker's own error at exit 0.
    std::string broken = tintGraph();
    const std::string widget = "<defaultWidget><name v=\"color\"/><options/></defaultWidget>";
    broken.replace(broken.find(widget), widget.size(), "<defaultWidget><name v=\"color\"/></defaultWidget>");
    const api::CallResult bad = call("designer.cook", json{{"name", "broken"}, {"xml", broken}});
    REQUIRE_FALSE(bad.success);
    WARN("the real cooker's error, as the agent reads it: " << bad.error->message);
    CHECK(bad.error->message.find("invalid member defaultWidget (line 9, column") != std::string::npos);
    CHECK(bad.error->message.size() < 500);
    CHECK(bad.error->message.find(root.string()) == std::string::npos);
    std::string unwired = tintGraph();
    unwired.replace(unwired.find("<connRef v=\"1200\"/>"), 19, "<connRef v=\"4242\"/>");
    const api::CallResult unknown = call("designer.cook", json{{"name", "unwired"}, {"xml", unwired}});
    REQUIRE_FALSE(unknown.success);
    WARN("and for a connection to no node: " << unknown.error->message);
    CHECK(unknown.error->message.find("Unknown filter entry UID") != std::string::npos);
    CHECK(unknown.error->message.find("not connected to anything") != std::string::npos);
    CHECK_FALSE(fs::exists(project / "art/materials/unwired/unwired.sbsar"));
    // The same error where it does no harm (a node that feeds nothing): the material works and is kept, with the error as a
    // warning; and in a package of two graphs the working one is kept and the broken one named, whichever comes first.
    const api::CallResult deadNode = call("designer.cook", json{{"name", "dead_node"}, {"xml", withDeadNode(tintGraph())}});
    REQUIRE(deadNode.success);
    CHECK(deadNode.result.at("warnings").get<std::string>().find("Unknown filter entry UID") != std::string::npos);
    CHECK(call("designer.render", json{{"material", "art/materials/dead_node/dead_node.sbsar"}, {"name", "dead_node"}, {"size", 32}})
              .success);
    for (const bool brokenFirst : {false, true}) {
        const std::string name = brokenFirst ? "partial_first" : "partial_second";
        const api::CallResult part = call("designer.cook",
                                          json{{"name", name}, {"xml", brokenFirst ? withGraph(lostConnection(tintGraph()), secondGraph("second"))
                                                                                   : withGraph(tintGraph(), secondGraph("second", true))}});
        REQUIRE(part.success);
        CHECK(part.result.at("graphs") == json::array({brokenFirst ? "second" : "tint"}));
        REQUIRE(part.result.at("droppedGraphs").size() == 1);
        CHECK(part.result.at("droppedGraphs")[0].at("graph") == (brokenFirst ? "tint" : "second"));
        CHECK(call("designer.render", json{{"material", "art/materials/" + name + "/" + name + ".sbsar"}, {"name", name}, {"size", 32}})
                  .success);
    }
    CHECK_FALSE(call("designer.cook", json{{"name", "both_lost"},
                                           {"xml", withGraph(lostConnection(tintGraph()), secondGraph("second", true))}})
                    .success);
    CHECK_FALSE(fs::exists(project / "art/materials/both_lost/both_lost.sbsar"));
    // A Designer package that does not exist, named as the graph names it.
    const api::CallResult nopkg = call("designer.cook", json{{"name", "nopkg"}, {"xml", tintGraph(dependencyOn("sbs://no_such_graph.sbs"))}});
    REQUIRE_FALSE(nopkg.success);
    WARN("and for a missing package: " << nopkg.error->message);
    CHECK(nopkg.error->message.find("sbs://no_such_graph.sbs") != std::string::npos);
    CHECK(nopkg.error->message.find(app.string()) == std::string::npos);

    lane.stop();
    fs::remove_all(root); // every compiled material and map made with Designer's library is deleted
    CHECK_FALSE(fs::exists(root));
}

TEST_CASE("Real Substance 3D Designer: the node catalogue reads its folders and the checks find no error in any package it "
          "installs",
          "[.substance-designer]") {
    const char* named = std::getenv("AVGEN_TEST_SUBSTANCE_DESIGNER");
    if (named == nullptr || !ai::artSandboxSupported()) {
        SKIP("AVGEN_TEST_SUBSTANCE_DESIGNER is not set");
    }
    const fs::path app = ai::locateDesigner(std::string(named) == "1" ? std::string{} : std::string(named));
    REQUIRE_FALSE(app.empty());
    ai::DesignerCatalogue cat(ai::designerResources(app));
    REQUIRE(cat.ensureLoaded());
    WARN("catalogue: " << cat.atomicCount() << " atomic nodes, " << cat.libraryCount() << " library graphs");
    CHECK(cat.atomicCount() >= 20);
    CHECK(cat.libraryCount() >= 800);
    const ai::SbsNodeDef* blend = cat.atomic("blend");
    REQUIRE(blend != nullptr);
    CHECK(blend->input("source") != nullptr);
    CHECK(blend->input("destination") != nullptr);
    CHECK(blend->input("opacity") != nullptr);
    REQUIRE(blend->setting("blendingmode") != nullptr);
    CHECK(blend->setting("blendingmode")->values.size() >= 10);
    for (const char* n : {"levels", "uniform", "blur", "normal", "gradient", "hsl", "warp", "transformation", "emboss"}) {
        INFO(n);
        CHECK(cat.atomic(n) != nullptr);
    }
    CHECK(cat.atomic("blendingmode") == nullptr); // an enumeration is not a node
    // every package Designer installs, checked: not one error
    std::size_t files = 0;
    std::size_t errorsFound = 0;
    std::string firstErrors;
    std::map<std::string, std::size_t> byShape;
    std::map<std::string, std::string> firstOfShape;
    for (const auto& e : fs::directory_iterator(cat.packagesDir())) {
        if (e.path().extension() != ".sbs" || fs::file_size(e.path()) > (16u << 20)) {
            continue;
        }
        auto doc = ai::parseSbsXml(readFile(e.path()));
        REQUIRE(doc);
        ++files;
        for (const ai::SbsProblem& p : ai::checkSbs(**doc, &cat)) {
            if (p.severity == "error") {
                ++errorsFound;
                // grouped by the message with its quoted names and numbers taken out
                static const std::regex names("'[^']*'|[0-9]+");
                const std::string shape = std::regex_replace(p.message, names, "_");
                if (byShape[shape]++ == 0) {
                    firstOfShape[shape] = fmt::format("{}: {} {}: {}", e.path().filename().string(), p.graph, p.where, p.message);
                }
            }
        }
    }
    for (const auto& [shape, n] : byShape) {
        firstErrors += fmt::format("{} x {}\n   e.g. {}\n", n, shape, firstOfShape[shape]);
    }
    WARN("checked " << files << " packages, " << errorsFound << " error(s)");
    INFO(firstErrors);
    CHECK(files > 400);
    CHECK(errorsFound == 0);
}

TEST_CASE("Real Substance 3D Designer: edits to a graph are compiled and rendered, and the render shows each change; two sets of "
          "maps are combined by a mask in a graph built by edits alone",
          "[.substance-designer]") {
    const char* named = std::getenv("AVGEN_TEST_SUBSTANCE_DESIGNER");
    if (named == nullptr || !ai::artSandboxSupported()) {
        SKIP("AVGEN_TEST_SUBSTANCE_DESIGNER is not set");
    }
    const fs::path app = ai::locateDesigner(std::string(named) == "1" ? std::string{} : std::string(named));
    REQUIRE_FALSE(app.empty());
    const fs::path root = freshDir("real_edit");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    const char* h = std::getenv("HOME");
    REQUIRE(h != nullptr);
    ai::DesignerLane lane;
    ai::DesignerConfig c;
    c.app = app;
    c.home = fs::weakly_canonical(h);
    c.tempParent = root;
    lane.configure(c);
    REQUIRE(lane.status().available);
    const auto call = [&](const std::string& tool, const json& args) {
        const api::CallResult r = lane.call(tool, args, project, kNever);
        INFO(tool << " " << r.toWire().dump().substr(0, 4000));
        return r;
    };
    // a graph the agent wrote through designer.cook: a colour setting into a uniform node, and a second grey one blended in
    const std::string base =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package><identifier v=\"tint\"/><formatVersion v=\"1.1.0.202601\"/>"
        "<updaterVersion v=\"1.1.0.202601\"/><fileUID v=\"{00000000-0000-0000-0000-000000000001}\"/><versionUID v=\"0\"/>"
        "<dependencies/><content><graph><identifier v=\"tint\"/><uid v=\"1000\"/><graphtype v=\"material\"/>"
        "<paraminputs><paraminput><identifier v=\"color\"/><uid v=\"1001\"/><type v=\"2048\"/><defaultValue>"
        "<constantValueFloat4 v=\"0.6 0.3 0.2 1\"/></defaultValue><defaultWidget><name v=\"color\"/><options/></defaultWidget>"
        "</paraminput></paraminputs><graphOutputs><graphoutput><identifier v=\"basecolor\"/><uid v=\"1100\"/><usages><usage>"
        "<components v=\"RGBA\"/><name v=\"baseColor\"/></usage></usages></graphoutput></graphOutputs><compNodes>"
        "<compNode><uid v=\"1200\"/><GUILayout><gpos v=\"-80 0 0\"/></GUILayout><compOutputs><compOutput><uid v=\"1201\"/>"
        "<comptype v=\"1\"/></compOutput></compOutputs><compImplementation><compFilter><filter v=\"uniform\"/><parameters>"
        "<parameter><name v=\"outputcolor\"/><paramValue><dynamicValue><rootnode v=\"1210\"/><paramNodes><paramNode>"
        "<uid v=\"1210\"/><function v=\"get_float4\"/><type v=\"2048\"/><funcDatas><funcData><name v=\"get_float4\"/>"
        "<constantValue><constantValueString v=\"color\"/></constantValue></funcData></funcDatas></paramNode></paramNodes>"
        "</dynamicValue></paramValue></parameter></parameters></compFilter></compImplementation></compNode>\n"
        "<compNode><uid v=\"1300\"/><connections><connection><identifier v=\"inputNodeOutput\"/><connRef v=\"1200\"/>"
        "<connRefOutput v=\"1201\"/></connection></connections><GUILayout><gpos v=\"176 0 0\"/></GUILayout>"
        "<compImplementation><compOutputBridge><output v=\"1100\"/></compOutputBridge></compImplementation></compNode>\n"
        "</compNodes><baseParameters/><root><rootOutputs><rootOutput><output v=\"1100\"/><format v=\"0\"/><usertag v=\"\"/>"
        "</rootOutput></rootOutputs></root></graph></content></package>\n";
    writeFile(project / "art/src/designer/tint.sbs", base);
    // the catalogue and the map, from the real Designer
    const api::CallResult found = call("designer.node_catalogue", json{{"query", "histogram scan"}, {"kind", "library"}});
    REQUIRE(found.success);
    CHECK_FALSE(found.result.at("results").empty());
    const api::CallResult map0 = call("designer.inspect_graph", json{{"sbs", "art/src/designer/tint.sbs"}});
    REQUIRE(map0.success);
    CHECK(map0.result.at("problems").empty());

    // 1. edit: the colour's default changes, a levels node darkens the output
    const api::CallResult e1 = call("designer.edit_graph",
        json{{"sbs", "art/src/designer/tint.sbs"},
             {"edits", json::array({{{"op", "set_default"}, {"setting", "color"}, {"value", json::array({0.9, 0.1, 0.1, 1})}}})}});
    REQUIRE(e1.success);
    CHECK(e1.result.at("proof").at("outputs").at("basecolor").at("changed") == true);
    const auto mean0 = e1.result.at("proof").at("outputs").at("basecolor").at("mean");
    CHECK(mean0[0].get<double>() > mean0[1].get<double>()); // red now
    const api::CallResult e2 = call("designer.edit_graph",
        json{{"sbs", "art/src/designer/tint.sbs"},
             {"edits", json::array({{{"op", "add_node"}, {"type", "hsl"}, {"as", "h"}, {"inputs", {{"input1", "1200"}}}, {"params", {{"luminosity", 0.2}}}},
                                    {{"op", "disconnect"}, {"node", "1300"}, {"input", "inputNodeOutput"}},
                                    {{"op", "connect"}, {"node", "1300"}, {"input", "inputNodeOutput"}, {"from", "h"}}})}});
    REQUIRE(e2.success);
    CHECK(e2.result.at("proof").at("outputs").at("basecolor").at("changed") == true);
    CHECK(fs::is_regular_file(project / "art/src/designer/tint.sbs1"));

    // 1b. a library node whose random seed is set cooks, and an exposed output is replaced
    const api::CallResult e3 = call("designer.edit_graph",
        json{{"sbs", "art/src/designer/tint.sbs"},
             {"edits", json::array({{{"op", "add_node"}, {"library", "clouds_2"}, {"package", "noise_clouds_2"}, {"as", "cl"},
                                     {"params", {{"randomseed", 7}}}},
                                    {{"op", "remove_output"}, {"id", "basecolor"}},
                                    {{"op", "expose_output"}, {"id", "basecolor"}, {"from", "cl"}, {"usage", "baseColor"}}})}});
    INFO(e3.toWire().dump().substr(0, 3000));
    REQUIRE(e3.success);
    CHECK(e3.result.at("proof").at("outputs").at("basecolor").at("changed") == true);

    // 2. a graph of edits alone that blends two sets of maps by a mask made inside it
    const api::CallResult made = call("designer.edit_graph",
        json{{"name", "mapmix"},
             {"edits", json::array({
                 {{"op", "expose_input"}, {"id", "under_color"}, {"type", "image_color"}, {"as", "uc"}},
                 {{"op", "expose_input"}, {"id", "over_color"}, {"type", "image_color"}, {"as", "oc"}},
                 {{"op", "expose_input"}, {"id", "coverage"}, {"type", "float"}, {"default", 0.5}},
                 {{"op", "add_node"}, {"library", "clouds_2"}, {"package", "noise_clouds_2"}, {"as", "noise"}},
                 {{"op", "add_node"}, {"library", "histogram_scan"}, {"as", "mask"}, {"inputs", {{"Input_1", "noise"}}}},
                 {{"op", "bind_param"}, {"node", "mask"}, {"name", "Position"}, {"setting", "coverage"}},
                 {{"op", "add_node"}, {"type", "blend"}, {"as", "mix"}, {"inputs", {{"source", "oc"}, {"destination", "uc"}, {"opacity", "mask"}}}},
                 {{"op", "expose_output"}, {"id", "basecolor"}, {"from", "mix"}, {"usage", "baseColor"}}})}});
    INFO(made.toWire().dump().substr(0, 3000));
    REQUIRE(made.success);
    // two small colour images stand in for two materials' rendered maps
    const auto solid = [&](const std::string& file, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        scene::TextureData t;
        t.width = 32;
        t.height = 32;
        t.data.resize(32 * 32 * 4);
        for (std::size_t i = 0; i < 32 * 32; ++i) {
            t.data[i * 4] = r;
            t.data[i * 4 + 1] = g;
            t.data[i * 4 + 2] = b;
            t.data[i * 4 + 3] = 255;
        }
        fs::create_directories(project / "art/work/maps");
        REQUIRE(assets::writePng(project / "art/work/maps" / file, t.width, t.height, std::span<const std::uint8_t>(t.data)));
    };
    solid("under.png", 20, 40, 220);
    solid("over.png", 230, 40, 20);
    std::vector<double> reds;
    for (const double cov : {0.1, 0.9}) {
        const std::string nm = cov < 0.5 ? "mix_low" : "mix_high";
        const api::CallResult r = call("designer.render",
            json{{"material", "art/materials/mapmix/mapmix.sbsar"}, {"name", nm}, {"size", 64},
                 {"params", {{"coverage", cov}}},
                 {"inputs", {{"under_color", "art/work/maps/under.png"}, {"over_color", "art/work/maps/over.png"}}}});
        REQUIRE(r.success);
        auto img = assets::loadImage(project / "art/materials" / nm / (nm + "_baseColor.png"), false);
        REQUIRE(img);
        double red = 0;
        for (std::size_t i = 0; i < img->data.size(); i += 4) {
            red += img->data[i];
        }
        reds.push_back(red / static_cast<double>(img->data.size() / 4));
    }
    WARN("mean red at coverage 0.1: " << reds[0] << ", at 0.9: " << reds[1]);
    CHECK(reds[0] != reds[1]); // the exposed setting moves the mask, and so the mix
    lane.stop();
    fs::remove_all(root);
}

// Review pictures for a person: not a test of anything. Hidden; writes only where AVGEN_REVIEW_OUT says (outside the
// repository), renders of Adobe's own materials never go anywhere else.
TEST_CASE("Real Substance 3D Designer: review pictures of an edit and of two materials mixed by a mask in a graph",
          "[.substance-designer-review]") {
    const char* named = std::getenv("AVGEN_TEST_SUBSTANCE_DESIGNER");
    const char* out = std::getenv("AVGEN_REVIEW_OUT");
    if (named == nullptr || out == nullptr || !ai::artSandboxSupported()) {
        SKIP("AVGEN_TEST_SUBSTANCE_DESIGNER or AVGEN_REVIEW_OUT is not set");
    }
    const fs::path app = ai::locateDesigner(std::string(named) == "1" ? std::string{} : std::string(named));
    REQUIRE_FALSE(app.empty());
    const fs::path root = freshDir("review");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    const char* h = std::getenv("HOME");
    REQUIRE(h != nullptr);
    ai::DesignerLane lane;
    ai::DesignerConfig c;
    c.app = app;
    c.painterAssets = ai::locatePainterAssets({});
    c.home = fs::weakly_canonical(h);
    c.tempParent = root;
    lane.configure(c);
    REQUIRE(lane.status().available);
    const auto call = [&](const std::string& tool, const json& args) {
        const api::CallResult r = lane.call(tool, args, project, kNever);
        INFO(tool << " " << r.toWire().dump().substr(0, 3000));
        REQUIRE(r.success);
        return r;
    };
    const auto keep = [&](const fs::path& from, const std::string& to) {
        fs::create_directories(out);
        fs::copy_file(from, fs::path(out) / to, fs::copy_options::overwrite_existing);
    };

    // 1. an edit: a graph of noise through a levels node, then the levels changed and a blur added
    const api::CallResult first = call("designer.edit_graph", json{{"name", "demo_noise"},
         {"edits", json::array({{{"op", "add_node"}, {"library", "clouds_2"}, {"package", "noise_clouds_2"}, {"as", "n"}},
                                {{"op", "add_node"}, {"type", "levels"}, {"as", "lv"}, {"inputs", {{"input1", "n"}}}},
                                {{"op", "expose_output"}, {"id", "basecolor"}, {"from", "lv"}, {"usage", "baseColor"}}})}});
    const std::string levelsId = first.result.at("nodes")[1].at("id");
    call("designer.render", json{{"material", "art/materials/demo_noise/demo_noise.sbsar"}, {"name", "before"}, {"size", 256}});
    keep(project / "art/materials/before/before_baseColor.png", "02-edit-before.png");
    const api::CallResult e = call("designer.edit_graph", json{{"sbs", "art/src/designer/demo_noise.sbs"},
         {"edits", json::array({{{"op", "set_param"}, {"node", levelsId}, {"name", "levelinlow"}, {"value", json::array({0.35, 0.35, 0.35, 0})}},
                                {{"op", "set_param"}, {"node", levelsId}, {"name", "levelinhigh"}, {"value", json::array({0.65, 0.65, 0.65, 1})}}})}});
    WARN("proof: " << e.result.at("proof").dump());
    call("designer.render", json{{"material", "art/materials/demo_noise/demo_noise.sbsar"}, {"name", "after"}, {"size", 256}});
    keep(project / "art/materials/after/after_baseColor.png", "03-edit-after-levels-tightened.png");

    // 2. two of Painter's materials mixed by a mask made in a graph of the agent's own
    const api::CallResult listed = call("designer.list_materials", json{{"query", "stone"}, {"category", "materials"}, {"limit", 5}});
    const api::CallResult listed2 = call("designer.list_materials", json{{"query", "wood"}, {"category", "materials"}, {"limit", 5}});
    REQUIRE_FALSE(listed.result.at("materials").empty());
    REQUIRE_FALSE(listed2.result.at("materials").empty());
    const std::string a = listed.result.at("materials")[0].at("material");
    const std::string b = listed2.result.at("materials")[0].at("material");
    WARN("mixing " << a << " and " << b);
    call("designer.render", json{{"material", a}, {"name", "under"}, {"size", 256}, {"asset", "mix"}});
    call("designer.render", json{{"material", b}, {"name", "over"}, {"size", 256}, {"asset", "mix"}});
    call("designer.edit_graph", json{{"name", "mapmix"},
         {"edits", json::array({
             {{"op", "expose_input"}, {"id", "under_color"}, {"type", "image_color"}, {"as", "uc"}},
             {{"op", "expose_input"}, {"id", "over_color"}, {"type", "image_color"}, {"as", "oc"}},
             {{"op", "expose_input"}, {"id", "coverage"}, {"type", "float"}, {"default", 0.5}},
             {{"op", "add_node"}, {"library", "clouds_2"}, {"package", "noise_clouds_2"}, {"as", "noise"}},
             {{"op", "add_node"}, {"library", "histogram_scan"}, {"as", "mask"}, {"inputs", {{"Input_1", "noise"}}}},
             {{"op", "bind_param"}, {"node", "mask"}, {"name", "Position"}, {"setting", "coverage"}},
             {{"op", "add_node"}, {"type", "blend"}, {"as", "mix"}, {"inputs", {{"source", "oc"}, {"destination", "uc"}, {"opacity", "mask"}}}},
             {{"op", "expose_output"}, {"id", "basecolor"}, {"from", "mix"}, {"usage", "baseColor"}}})}});
    const std::string under = "art/work/mix/maps/under_baseColor.png";
    const std::string over = "art/work/mix/maps/over_baseColor.png";
    keep(project / under, "04-mix-under-material.png");
    keep(project / over, "05-mix-over-material.png");
    for (const double cov : {0.35, 0.65}) {
        const std::string nm = cov < 0.5 ? "low" : "high";
        call("designer.render", json{{"material", "art/materials/mapmix/mapmix.sbsar"}, {"name", "mixed_" + nm}, {"size", 256},
                                     {"params", {{"coverage", cov}}},
                                     {"inputs", {{"under_color", under}, {"over_color", over}}}});
        keep(project / "art/materials" / ("mixed_" + nm) / ("mixed_" + nm + "_baseColor.png"), "06-mix-result-coverage-" + nm + ".png");
    }
    lane.stop();
    fs::remove_all(root);
}
