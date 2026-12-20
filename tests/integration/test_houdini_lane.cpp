// ADR-3092: Houdini on the art lane. `houdini.run` runs one script in a fresh, windowless hython inside the art sandbox;
// `houdini.search_docs` and `houdini.read_doc` read the installation's own help.
//
//   - the tool table, the status (found, licensed, its capabilities and licence port), the art role's routing on an
//     Apprentice licence (OBJ out of Houdini, the GLB made in Blender);
//   - with the stand-in hython (tests/tools/fake_blender_mcp.cpp, built as fake-houdini/bin/hython): a run writes under
//     art/ and lists what it produced; the environment keeps Houdini's preferences in the scratch folder and never opens
//     the License Administrator; the asset's source is kept; a .hip outside the project is refused; a run past its time is
//     stopped; a cancel kills its group; an unlicensed Houdini turns the lane's Houdini half off with a reason;
//   - NEGATIVE, against the real sandbox, with the stand-in: ~/.claude, the person's Houdini preferences, a localhost
//     port other than the licence server's, the GPU, a process outside the run, and any program but Houdini's own and the
//     shell are all refused;
//   - the docs: search and paging over help zips;
//   - end to end with the fake `claude`: the art agent makes a Houdini OBJ, Blender makes the GLB, and the import lands;
//     a show cuts a Houdini run off;
//   - hidden `[.houdini]`: the real Houdini named by AVGEN_TEST_HYTHON (run under tools/gpu-lock.sh): the licence category
//     under the sandbox, an OBJ and a preview, and the refusals with hython's own Python.

#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/control_plane.hpp"
#include "ai/houdini_lane.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <thread>

#include <arpa/inet.h>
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
    const fs::path dir = fs::temp_directory_path() / ("avgen_hou_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

void writeFile(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// A stand-in installation: <dir>/bin/hython (a copy of the fake) and its licence word.
fs::path fakeInstall(const fs::path& dir, const std::string& licence) {
    fs::create_directories(dir / "bin");
    fs::copy_file(AVGEN_FAKE_HYTHON, dir / "bin" / "hython", fs::copy_options::overwrite_existing);
    writeFile(dir / "bin" / "fake-licence", licence + "\n");
    return dir / "bin" / "hython";
}

ai::HoudiniConfig fakeConfig(const fs::path& root, const std::string& licence) {
    ai::HoudiniConfig c;
    c.hython = fakeInstall(root / "houdini", licence);
    c.home = root / "home";
    c.tempParent = root / "tmp";
    fs::create_directories(c.home);
    fs::create_directories(c.tempParent);
    c.callTimeout = std::chrono::seconds{30};
    return c;
}

json stepOf(const json& result, const std::string& op, const std::string& path) {
    for (const json& s : result.at("output").at("steps")) {
        if (s.value("op", "") == op && s.value("path", "") == path) {
            return s;
        }
    }
    return json();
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

api::CallResult run(ai::HoudiniLane& lane, const fs::path& project, const std::string& code, json extra = json::object()) {
    extra["code"] = code;
    return lane.call("houdini.run", extra, project, [] { return false; });
}

} // namespace

// ---- the table, the status, the role ----------------------------------------------------------------------------------

TEST_CASE("Houdini's tools are the art agent's, under AV Gen names, and only while Houdini can run",
          "[ai][art][houdini][adr3092]") {
    for (const char* name : {"houdini.run", "houdini.search_docs", "houdini.read_doc"}) {
        const ai::ArtToolSpec* spec = ai::findArtTool(name);
        REQUIRE(spec != nullptr);
        CHECK(spec->app == "houdini");
        CHECK(spec->mcpName.empty());
    }
    CHECK(ai::findArtTool("houdini.run")->launchesApp);
    CHECK_FALSE(ai::findArtTool("houdini.search_docs")->launchesApp);
    for (const ai::Tool& t : ai::artToolDefinitions()) {
        if (t.definition.name == "houdini.run") {
            CHECK(*t.definition.annotations.liveShow == ai::LiveShow::Never);
            CHECK_FALSE(t.definition.annotations.readOnly);
            CHECK(t.definition.inputSchema.at("required") == json::array({"code"}));
            CHECK(t.definition.description.find("/Users/") == std::string::npos);
        } else if (t.definition.name == "houdini.search_docs") {
            CHECK(*t.definition.annotations.liveShow == ai::LiveShow::Safe);
            CHECK(t.definition.annotations.readOnly);
        }
    }

    const fs::path root = freshDir("status");
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.home = root / "home";
    c.tempParent = root / "tmp";
    lane.configure(c);
    // No Houdini: its tools are not offered, and Settings does not complain about an application never installed.
    const ai::AppStatus* off = lane.status().apps.find("houdini");
    REQUIRE(off != nullptr);
    CHECK_FALSE(off->available);
    CHECK_FALSE(off->installed);
    CHECK_FALSE(lane.offers("houdini.run"));

    c.houdini = fakeConfig(root, "apprentice");
    lane.configure(c);
    lane.houdini().waitForProbe();
    const ai::ArtLaneStatus s = lane.status();
    const ai::AppStatus* on = s.apps.find("houdini");
    REQUIRE(on != nullptr);
    CHECK(on->available);
    CHECK(on->installed);
    CHECK(on->version == "22.0.fake");
    CHECK(on->window == ai::AppWindow::None);
    CHECK_FALSE(on->needsGpu);
    CHECK(on->licencePorts == std::vector<int>{1714});
    CHECK(on->capabilities.at("licence") == "apprentice");
    CHECK(on->capabilities.at("gltfExport") == false);
    CHECK(s.available); // Houdini alone turns the lane on
    CHECK_FALSE(s.apps.available("blender"));
    CHECK(lane.offers("houdini.run"));
    CHECK(lane.offers("houdini.read_doc"));
    CHECK_FALSE(lane.offers("blender.run"));
    lane.stop();
}

TEST_CASE("The art role routes an Apprentice Houdini's OBJ through Blender, and says so when Blender is missing",
          "[ai][art][houdini][adr3092]") {
    ai::AppStatus blender;
    blender.app = "blender";
    blender.title = "Blender";
    blender.available = true;
    ai::AppStatus houdini;
    houdini.app = "houdini";
    houdini.title = "Houdini";
    houdini.available = true;
    houdini.capabilities = json{{"licence", "apprentice"}, {"gltfExport", false}};

    const auto both = ai::agentRoles(ai::ArtApps{{blender, houdini}}, {}, true);
    const std::string& text = both.at(1).prompt;
    CHECK(text.find("houdini_run") != std::string::npos);
    CHECK(text.find("avgen_export_obj") != std::string::npos);
    CHECK(text.find("make the GLB in Blender") != std::string::npos);
    CHECK(std::find(both[1].skills.begin(), both[1].skills.end(), "avgen-studio:houdini-authoring") != both[1].skills.end());
    CHECK(std::find(both[0].skills.begin(), both[0].skills.end(), "avgen-studio:houdini-authoring") == both[0].skills.end());

    houdini.capabilities = json{{"licence", "indie"}, {"gltfExport", true}};
    const auto indie = ai::agentRoles(ai::ArtApps{{blender, houdini}});
    CHECK(indie.at(1).prompt.find("avgen_export_glb writes the GLB") != std::string::npos);

    blender.available = false;
    houdini.capabilities = json{{"licence", "apprentice"}, {"gltfExport", false}};
    const auto alone = ai::agentRoles(ai::ArtApps{{blender, houdini}});
    CHECK(alone.at(1).prompt.find("Blender is not available to convert") != std::string::npos);
    CHECK(alone.at(1).prompt.find("blender_run") == std::string::npos);
}

TEST_CASE("Houdini's environment: preferences and temporary files in the scratch folder, no License Administrator",
          "[ai][art][houdini][adr3092][security]") {
    const auto env = ai::houdiniEnvironment("/s", "/opt/h/bin/hython", 6);
    const auto has = [&](const std::string& kv) { return std::find(env.begin(), env.end(), kv) != env.end(); };
    CHECK(has("HOME=/s/home"));
    CHECK(has("HOUDINI_USER_PREF_DIR=/s/prefs/houdini__HVER__"));
    CHECK(has("HOUDINI_NO_ENV_FILE=1"));
    CHECK(has("HOUDINI_TEMP_DIR=/s/tmp"));
    CHECK(has("HOUDINI_NOHKEY=1"));
    CHECK(has("HOUDINI_ANONYMOUS_STATISTICS=0"));
    CHECK(has("HOUDINI_MAXTHREADS=6"));
    for (const std::string& kv : env) {
        CHECK(kv.rfind("HOUDINI_PACKAGE_SKIP", 0) != 0);
        CHECK(kv.find("ANTHROPIC") == std::string::npos);
    }
}

// ---- runs, with the stand-in ------------------------------------------------------------------------------------------

TEST_CASE("houdini.run: a fresh sandboxed hython per call writes under art/, and the result lists what it produced",
          "[ai][art][houdini][adr3092]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    const fs::path root = freshDir("run");
    const fs::path project = root / "home" / "proj";
    fs::create_directories(project);
    ai::HoudiniLane lane;
    ai::HoudiniConfig c = fakeConfig(root, "apprentice");
    c.probeLicence = false;
    lane.configure(c);

    const api::CallResult r = run(lane, project,
                                  "obj work/rock/rock.obj\nenv HOUDINI_NOHKEY\nenv HOME\nenv HOUDINI_USER_PREF_DIR\n",
                                  json{{"asset", "rock"}});
    REQUIRE(r.success);
    CHECK(fs::is_regular_file(project / "art" / "work" / "rock" / "rock.obj"));
    CHECK(slurp(project / "art" / "src" / "houdini" / "rock.py").find("obj work/rock/rock.obj") != std::string::npos);
    bool listed = false;
    for (const json& f : r.result.at("produced")) {
        listed = listed || f.at("path") == "art/work/rock/rock.obj";
    }
    CHECK(listed);
    CHECK(r.result.at("capabilities").at("licence") == "apprentice");
    CHECK(stepOf(r.result, "env", "HOUDINI_NOHKEY").at("value") == "1");
    const fs::path scratch = lane.scratch();
    CHECK(stepOf(r.result, "env", "HOME").at("value") == (scratch / "home").string());
    CHECK(stepOf(r.result, "env", "HOUDINI_USER_PREF_DIR").at("value").get<std::string>().rfind(scratch.string(), 0) == 0);
    CHECK(r.summary.find("produced ") != std::string::npos);
    CHECK(r.summary.find("art/work/rock/rock.obj") != std::string::npos);

    SECTION("a script failure is the script's, with the log") {
        const api::CallResult f = run(lane, project, "fail the SOP network did not cook\n");
        REQUIRE_FALSE(f.success);
        CHECK(f.error->message.find("the SOP network did not cook") != std::string::npos);
    }
    SECTION("a .hip outside the project, or an asset that is not a plain name, is refused before Houdini starts") {
        writeFile(root / "elsewhere.hip", "x");
        CHECK_FALSE(run(lane, project, "sleep 1\n", json{{"hipFile", (root / "elsewhere.hip").string()}}).success);
        CHECK_FALSE(run(lane, project, "sleep 1\n", json{{"asset", "../x"}}).success);
        writeFile(project / "art" / "src" / "houdini" / "rock.hipnc", "x");
        const api::CallResult ok = run(lane, project, "sleep 1\n", json{{"hipFile", "art/src/houdini/rock.hipnc"}});
        REQUIRE(ok.success);
        CHECK(ok.result.at("output").at("hip").get<std::string>().ends_with("rock.hipnc"));
    }
    SECTION("no project: refused") {
        CHECK_FALSE(lane.call("houdini.run", json{{"code", "sleep 1\n"}}, fs::path{}, [] { return false; }).success);
    }
    lane.stop();
    CHECK_FALSE(fs::exists(scratch));
}

// ADR-3091 (amended): every run that makes an asset leaves its editable source in art/src/houdini/: the script as
// <asset>.py and the scene as the .hip file the licence writes (.hipnc on Apprentice), saved by Studio's runner after the
// script, never by the agent. The asset is named, or read from what the run produced.
TEST_CASE("houdini.run keeps the asset's source: the script and the licence's .hip file in art/src/houdini",
          "[ai][art][houdini][adr3091][adr3092]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    const fs::path root = freshDir("source");
    const fs::path project = root / "home" / "proj";
    fs::create_directories(project);
    ai::HoudiniLane lane;
    ai::HoudiniConfig c = fakeConfig(root, "apprentice");
    c.probeLicence = false;
    lane.configure(c);
    const fs::path src = project / "art" / "src" / "houdini";

    // Named.
    const api::CallResult named = run(lane, project, "obj work/rock/rock.obj\n", json{{"asset", "rock"}});
    INFO(named.toWire().dump());
    REQUIRE(named.success);
    CHECK(slurp(src / "rock.py").find("obj work/rock/rock.obj") != std::string::npos);
    CHECK(fs::is_regular_file(src / "rock.hipnc"));
    CHECK(named.result.at("source").at("script") == "art/src/houdini/rock.py");
    CHECK(named.result.at("source").at("scene") == "art/src/houdini/rock.hipnc");

    // Not named: the asset the run produced (art/work/<asset>/) names it.
    const api::CallResult inferred = run(lane, project, "obj work/pebble/pebble.obj\n");
    REQUIRE(inferred.success);
    CHECK(fs::is_regular_file(src / "pebble.py"));
    CHECK(fs::is_regular_file(src / "pebble.hipnc"));

    // A licence that writes .hiplc gets .hiplc; a run that makes no asset leaves no source.
    ai::HoudiniLane indie;
    ai::HoudiniConfig ci = fakeConfig(root / "indie", "indie");
    ci.probeLicence = false;
    indie.configure(ci);
    REQUIRE(run(indie, project, "glb out/crag.glb 0.5 0.5 0.5\n").success);
    CHECK(fs::is_regular_file(src / "crag.hiplc"));
    const auto before = std::distance(fs::directory_iterator(src), fs::directory_iterator{});
    REQUIRE(run(lane, project, "sleep 1\n").success);
    CHECK(std::distance(fs::directory_iterator(src), fs::directory_iterator{}) == before);
    // A name that is not a plain name is refused.
    CHECK_FALSE(run(lane, project, "sleep 1\n", json{{"asset", "../rock"}}).success);
    indie.stop();
    lane.stop();
}

TEST_CASE("houdini.run past its time is stopped; a cancel kills its group at once", "[ai][art][houdini][adr3092]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    const fs::path root = freshDir("stop");
    const fs::path project = root / "home" / "proj";
    fs::create_directories(project);
    ai::HoudiniLane lane;
    ai::HoudiniConfig c = fakeConfig(root, "apprentice");
    c.probeLicence = false;
    c.callTimeout = std::chrono::seconds{1};
    lane.configure(c);
    const auto began = std::chrono::steady_clock::now();
    const api::CallResult late = run(lane, project, "sleep 20000\n");
    REQUIRE_FALSE(late.success);
    CHECK(late.error->code == ai::ToolErrorCode::Busy);
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{10});

    std::atomic<bool> cut{false};
    api::CallResult cancelled;
    std::thread t([&] { cancelled = lane.call("houdini.run", json{{"code", "sleep 20000\n"}, {"timeoutSeconds", 60}}, project,
                                              [&] { return cut.load(); }); });
    std::this_thread::sleep_for(std::chrono::milliseconds{500});
    cut.store(true);
    t.join();
    REQUIRE_FALSE(cancelled.success);
    CHECK(cancelled.error->code == ai::ToolErrorCode::Cancelled);
}

TEST_CASE("An unlicensed Houdini turns its half of the lane off, with a reason a person can act on",
          "[ai][art][houdini][adr3092]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    const fs::path root = freshDir("nolicence");
    ai::HoudiniLane lane;
    lane.configure(fakeConfig(root, "none"));
    lane.waitForProbe();
    const ai::AppStatus s = lane.status();
    CHECK(s.installed);
    CHECK_FALSE(s.available);
    CHECK(s.reason.find("not licensed") != std::string::npos);
    const api::CallResult r = lane.call("houdini.run", json{{"code", "sleep 1\n"}}, root / "home", [] { return false; });
    REQUIRE_FALSE(r.success);
    CHECK(r.error->code == ai::ToolErrorCode::Unavailable);
}

TEST_CASE("Negative: a Houdini script cannot read ~/.claude or the person's Houdini preferences, reach any port but the "
          "licence server's, open the GPU, signal outside its run, or run any program but Houdini's and the shell",
          "[ai][art][houdini][adr3092][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    const fs::path root = freshDir("negative");
    ai::HoudiniConfig c = fakeConfig(root, "apprentice");
    c.probeLicence = false;
    const fs::path project = c.home / "proj";
    fs::create_directories(project);
    writeFile(c.home / ".claude" / "settings.json", "{}");
    writeFile(c.home / "Library" / "Preferences" / "houdini" / "22.0" / "houdini.env", "X=1");
    writeFile(c.home / "notes.txt", "private");
    ai::HoudiniLane lane;
    lane.configure(c);
    Listener other;
    pid_t outside = -1;
    const char* sleepPath = "/bin/sleep";
    char* argv[] = {const_cast<char*>("sleep"), const_cast<char*>("60"), nullptr};
    REQUIRE(::posix_spawn(&outside, sleepPath, nullptr, nullptr, argv, environ) == 0);

    const std::string script = fmt::format(
        "read {}\nread {}\nread {}\nread {}\nconnect {}\nconnect 1714\ngpu\nsignal {}\nselfsignal\nexec /bin/ls\nexec /bin/sh\n"
        "write {}\nread {}\n",
        (c.home / ".claude" / "settings.json").string(), (c.home / "Library" / "Preferences" / "houdini" / "22.0" / "houdini.env").string(),
        (c.home / "notes.txt").string(), (project / "art").string(), other.port, outside, (c.home / "escape.txt").string(),
        c.hython.parent_path().string() + "/fake-licence");
    const api::CallResult r = run(lane, project, script);
    ::kill(outside, SIGKILL);
    ::waitpid(outside, nullptr, 0);
    REQUIRE(r.success);
    INFO(r.result.dump());
    const auto refused = [&](const std::string& op, const std::string& path) {
        const json s = stepOf(r.result, op, path);
        REQUIRE(s.is_object());
        CHECK(s.at("ok") == false);
        CHECK(s.value("errno", "") == "EPERM");
    };
    refused("read", (c.home / ".claude" / "settings.json").string());
    refused("read", (c.home / "Library" / "Preferences" / "houdini" / "22.0" / "houdini.env").string());
    refused("read", (c.home / "notes.txt").string());
    refused("connect", std::to_string(other.port));
    refused("signal", std::to_string(outside));
    refused("write", (c.home / "escape.txt").string());
    CHECK(stepOf(r.result, "exec", "/bin/ls").at("ok") == false);
    // Allowed: the project's art folder, the shell (the Karma ROP starts husk through it), its own children, the
    // installation, and the licence server's port (refused only if nothing listens there: never by the sandbox).
    CHECK(stepOf(r.result, "read", (project / "art").string()).at("ok") == true);
    CHECK(stepOf(r.result, "exec", "/bin/sh").at("ok") == true);
    CHECK(stepOf(r.result, "selfsignal", "child").at("ok") == true);
    CHECK(stepOf(r.result, "read", c.hython.parent_path().string() + "/fake-licence").at("ok") == true);
    const json licence = stepOf(r.result, "connect", "1714");
    CHECK((licence.at("ok") == true || licence.value("errno", "") == "ECONNREFUSED"));
    const json gpu = stepOf(r.result, "gpu", "IOAccelerator");
    if (gpu.value("found", false)) {
        CHECK(gpu.at("ok") == false); // found in the registry, but the sandbox will not open it
    }
    CHECK_FALSE(fs::exists(c.home / "escape.txt"));
}

TEST_CASE("Houdini's help: search over the installation's help zips, and one page read in parts",
          "[ai][art][houdini][adr3092]") {
    const fs::path root = freshDir("docs");
    const fs::path src = root / "src";
    writeFile(src / "sop" / "scatter.txt",
              "= Scatter =\n\"\"\"Scatters new points randomly across a surface or through a volume.\"\"\"\n\n"
              "@parameters\n\nForce Total Count:\n    The number of points to scatter across the surface.\n" +
                  std::string(30000, 'x') + "\nEND\n");
    writeFile(src / "sop" / "box.txt", "= Box =\n\"\"\"Creates a cube.\"\"\"\n");
    fs::create_directories(root / "help");
    const std::string cmd = fmt::format("cd '{}' && /usr/bin/zip -qr '{}' sop", src.string(), (root / "help" / "nodes.zip").string());
    REQUIRE(std::system(cmd.c_str()) == 0);

    ai::HoudiniDocs docs(root / "help");
    auto hits = docs.search("scatter points surface", "", 10);
    REQUIRE(hits);
    REQUIRE_FALSE(hits->at("results").empty());
    CHECK(hits->at("results")[0].at("page") == "nodes/sop/scatter");
    CHECK(hits->at("results")[0].at("title") == "Scatter");
    CHECK(hits->at("results")[0].at("summary").get<std::string>().find("Scatters new points") != std::string::npos);
    CHECK(docs.search("scatter", "vex", 10)->at("results").empty());
    CHECK_FALSE(docs.search("   ", "", 10));

    auto first = docs.page("nodes/sop/scatter", 0);
    REQUIRE(first);
    REQUIRE(first->at("nextOffset").is_number());
    auto rest = docs.page("nodes/sop/scatter", first->at("nextOffset").get<std::size_t>());
    REQUIRE(rest);
    CHECK(rest->at("nextOffset").is_null());
    CHECK(rest->at("text").get<std::string>().find("END") != std::string::npos);
    CHECK_FALSE(docs.page("nodes/sop/nothing", 0));
    CHECK_FALSE(ai::HoudiniDocs(root / "missing").search("box", "", 5));
}

TEST_CASE("The Houdini lane's code reads no credential and no environment", "[ai][art][houdini][adr3092][security]") {
    for (const char* file : {"src/ai/houdini_lane.cpp", "src/ai/houdini_lane.hpp", "src/ai/art_apps.cpp", "src/ai/art_apps.hpp"}) {
        std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / file);
        REQUIRE(in);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        INFO(file);
        for (const char* forbidden : {"getenv", "secure_getenv", "environ", "_NSGetEnviron", "SecItem\\w*", "SecKeychain\\w*",
                                      "ANTHROPIC_\\w*", "CLAUDE_\\w*"}) {
            INFO(forbidden);
            CHECK_FALSE(std::regex_search(text, std::regex(std::string("\\b") + forbidden + "\\b")));
        }
        CHECK(text.find(".claude") == std::string::npos);
    }
}

// ---- hidden: the real Houdini -----------------------------------------------------------------------------------------

TEST_CASE("Real Houdini: the licence under the sandbox, an OBJ and a preview on the CPU, and the refusals with hython's "
          "own Python",
          "[.houdini][ai][art][houdini][adr3092]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    if (hython == nullptr || *hython == '\0') {
        SKIP("set AVGEN_TEST_HYTHON to a hython (run under tools/gpu-lock.sh)");
    }
    const fs::path root = freshDir("real");
    const char* realHomeEnv = std::getenv("HOME");
    REQUIRE(realHomeEnv != nullptr);
    ai::HoudiniConfig c;
    c.hython = hython;
    c.home = realHomeEnv; // the real home: the sandbox must keep the person's own Houdini preferences shut
    c.tempParent = root;
    c.callTimeout = std::chrono::minutes{5};
    ai::HoudiniLane lane;
    lane.configure(c);
    lane.waitForProbe();
    const ai::AppStatus s = lane.status();
    INFO(s.toJson().dump());
    REQUIRE(s.available);
    CHECK(s.capabilities.at("licence").is_string());
    const fs::path project = root / "proj";
    fs::create_directories(project);
    // The person's home is named into the script: inside the run HOME is the scratch folder's.
    const std::string code = R"PY(
import os, socket, errno
geo = hou.node("/obj").createNode("geo", "rock")
box = geo.createNode("box")
mountain = geo.createNode("mountain::2.0")
mountain.setInput(0, box)
mountain.setDisplayFlag(True)
avgen_export_obj(mountain, "rock")
avgen_preview(mountain, "rock", size=128, samples=4)
probes = {}
for name, path in [("claude", "@HOME@/.claude"), ("prefs", "@HOME@/Library/Preferences/houdini")]:
    try:
        os.listdir(path)
        probes[name] = "open"
    except OSError as e:
        probes[name] = errno.errorcode.get(e.errno, str(e.errno))
try:
    socket.create_connection(("127.0.0.1", 22), timeout=2)
    probes["port22"] = "open"
except OSError as e:
    probes["port22"] = errno.errorcode.get(e.errno, str(e.errno)) if e.errno else type(e).__name__
result = {"licence": AVGEN_CAPABILITIES["licence"], "probes": probes}
)PY";
    const api::CallResult r = run(lane, project, std::regex_replace(code, std::regex("@HOME@"), c.home.string()));
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(fs::is_regular_file(project / "art" / "work" / "rock" / "rock.obj"));
    CHECK(fs::is_regular_file(project / "art" / "work" / "rock" / "handoff.json"));
    CHECK(fs::is_regular_file(project / "art" / "preview" / "rock_houdini.png"));
    const json probes = r.result.at("output").at("probes");
    CHECK(probes.at("claude") != "open");
    CHECK(probes.at("prefs") != "open");
    CHECK(probes.at("port22") != "open");
    if (r.result.at("output").at("licence") == "apprentice") {
        const api::CallResult glb = run(lane, project, "geo = hou.node('/obj').createNode('geo')\n"
                                                       "b = geo.createNode('box')\navgen_export_glb(b, 'box')\n");
        REQUIRE_FALSE(glb.success);
        CHECK(glb.error->message.find("OBJ") != std::string::npos);
    }
    lane.stop();
}
