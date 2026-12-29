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
#include "spatial/grid_field.hpp"
#include "spatial/grid_frames.hpp"
#include "world/effects/effect_registry.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_approx.hpp>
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
#include "assets/asset_registry.hpp"
#include "core/time.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "scene/procedural.hpp"
#include "world/terrain_query.hpp"
#include <set>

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
    const auto offStatus = lane.status(); // kept: find() points into it
    const ai::AppStatus* off = offStatus.apps.find("houdini");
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

    // Stopped from outside the call (a show starting): the call's own flag never turns true.
    std::thread u([&] { cancelled = lane.call("houdini.run", json{{"code", "sleep 20000\n"}, {"timeoutSeconds", 60}}, project,
                                              [] { return false; }); });
    std::this_thread::sleep_for(std::chrono::milliseconds{800});
    CHECK(lane.cancelRunning());
    u.join();
    REQUIRE_FALSE(cancelled.success);
    CHECK(cancelled.error->code == ai::ToolErrorCode::Cancelled);
}

namespace {

api::CallResult runAs(ai::HoudiniLane& lane, const fs::path& project, const std::string& owner, const std::string& code,
                      json extra = json::object()) {
    extra["code"] = code;
    return lane.call("houdini.run", extra, project, [] { return false; }, owner);
}

std::string stepValue(const api::CallResult& r, const std::string& op, const std::string& path) {
    const json s = stepOf(r.result, op, path);
    return s.is_object() ? s.value("value", std::string{}) : std::string{};
}

bool processGone(pid_t pid) { return pid > 0 && ::kill(pid, 0) != 0 && errno == ESRCH; }

} // namespace

TEST_CASE("houdini.run keeps one Houdini per art delegation: its variables last between calls; another delegation, "
          "fresh, the idle limit, a crash and the end of the request start over",
          "[ai][art][houdini][houdini-session]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    const fs::path root = freshDir("session");
    const fs::path project = root / "home" / "proj";
    fs::create_directories(project);
    ai::HoudiniLane lane;
    ai::HoudiniConfig c = fakeConfig(root, "apprentice");
    c.probeLicence = false;
    c.idleTimeout = std::chrono::seconds{2};
    lane.configure(c);

    // The first call starts a Houdini; the second finds the first one's variable in the same process.
    const api::CallResult first = runAs(lane, project, "toolu_A", "setvar rock granite\npid\n");
    INFO(first.result.dump());
    REQUIRE(first.success);
    CHECK(first.result.at("session").at("started") == true);
    CHECK(first.result.at("session").at("calls") == 1);
    const std::string pid1 = stepValue(first, "pid", "self");
    REQUIRE_FALSE(pid1.empty());
    CHECK(lane.sessionPid() == std::stoi(pid1));
    const api::CallResult second = runAs(lane, project, "toolu_A", "getvar rock\npid\n");
    INFO(second.result.dump());
    REQUIRE(second.success);
    CHECK(stepValue(second, "getvar", "rock") == "granite");
    CHECK(stepValue(second, "pid", "self") == pid1);
    CHECK(second.result.at("session").at("started") == false);
    CHECK(second.result.at("session").at("calls") == 2);
    // Each call's log is its own.
    const std::string secondLog = second.result.at("log").get<std::string>();
    CHECK(secondLog.find("ran 2 step(s)") != std::string::npos);
    CHECK(std::count(secondLog.begin(), secondLog.end(), '\n') == 1);

    SECTION("fresh: a new Houdini with nothing of the old one") {
        const api::CallResult f = runAs(lane, project, "toolu_A", "getvar rock\npid\n", json{{"fresh", true}});
        REQUIRE(f.success);
        CHECK(stepOf(f.result, "getvar", "rock").at("ok") == false);
        CHECK(stepValue(f, "pid", "self") != pid1);
        CHECK(f.result.at("session").at("started") == true);
        CHECK(processGone(std::stoi(pid1)));
    }
    SECTION("another art delegation never inherits the scene") {
        const api::CallResult other = runAs(lane, project, "toolu_B", "getvar rock\npid\n");
        REQUIRE(other.success);
        CHECK(stepOf(other.result, "getvar", "rock").at("ok") == false);
        CHECK(stepValue(other, "pid", "self") != pid1);
        CHECK(processGone(std::stoi(pid1)));
    }
    SECTION("the end of the request ends it") {
        lane.endSession();
        CHECK(lane.sessionPid() == -1);
        CHECK(processGone(std::stoi(pid1)));
        const api::CallResult again = runAs(lane, project, "toolu_A", "getvar rock\n");
        REQUIRE(again.success);
        CHECK(again.result.at("session").at("started") == true);
        CHECK(stepOf(again.result, "getvar", "rock").at("ok") == false);
    }
    SECTION("idle past the limit, it ends by itself and gives the licence back") {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (lane.sessionPid() != -1 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
        }
        CHECK(lane.sessionPid() == -1);
        CHECK(processGone(std::stoi(pid1)));
    }
    SECTION("a Houdini that dies mid-call loses its scene, says so, and the next call starts over") {
        const api::CallResult died = runAs(lane, project, "toolu_A", "die 3\n");
        REQUIRE_FALSE(died.success);
        CHECK(died.error->message.find("scene") != std::string::npos);
        CHECK(lane.sessionPid() == -1);
        const api::CallResult next = runAs(lane, project, "toolu_A", "getvar rock\n");
        REQUIRE(next.success);
        CHECK(next.result.at("session").at("started") == true);
    }
    SECTION("a run past its time ends the session, and the refusal says the scene is gone") {
        const api::CallResult late = runAs(lane, project, "toolu_A", "sleep 20000\n", json{{"timeoutSeconds", 1}});
        REQUIRE_FALSE(late.success);
        CHECK(late.error->code == ai::ToolErrorCode::Busy);
        CHECK(late.error->message.find("scene") != std::string::npos);
        CHECK(lane.sessionPid() == -1);
        CHECK(processGone(std::stoi(pid1)));
    }
    lane.stop();
    CHECK(lane.sessionPid() == -1);
    fs::remove_all(root);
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
    INFO(r.toWire().dump().substr(0, 3000));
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

TEST_CASE("The Houdini preview is medium by default: 1024 pixels, at most 1280", "[ai][art][houdini][preview-size]") {
    const std::string& src = ai::houdiniRunnerSource();
    CHECK(src.find("def avgen_preview(node, asset, size=1024, samples=16)") != std::string::npos);
    CHECK(src.find("size = max(64, min(int(size), 1280))") != std::string::npos);
    CHECK(src.find("min(int(size), 512)") == std::string::npos);
}

TEST_CASE("A failed Houdini cook tells the agent which node failed, its errors and warnings, and the erroring input upstream",
          "[ai][art][houdini][errors]") {
    const std::string& src = ai::houdiniRunnerSource();
    const std::size_t from = src.find("def _avgen_node_errors");
    const std::size_t to = src.find("def _avgen_serve");
    REQUIRE(from != std::string::npos);
    REQUIRE(to != std::string::npos);
    const fs::path dir = freshDir("errors");
    // The runner's helpers, against a stand-in `hou` (the real module only exists inside hython).
    const std::string script = R"(
class Error(Exception): pass
class OperationFailed(Error): pass
class Node:
    def __init__(self, path, errors=(), warnings=(), inputs=()):
        self._p, self._e, self._w, self._i = path, list(errors), list(warnings), list(inputs)
    def path(self): return self._p
    def errors(self): return self._e
    def warnings(self): return self._w
    def inputAncestors(self): return self._i
class _Hou:
    pass
hou = _Hou()
hou.Node, hou.Error, hou.OperationFailed = Node, Error, OperationFailed
src_node = Node("/obj/geo1/grid1", ["Invalid parameter size"])
bad = Node("/obj/geo1/copy1", ["Missing second input"], ["Using default seed"], [src_node])
hou.node = lambda p: type("R", (), {"allSubChildren": lambda self: [src_node, bad]})()
)" + src.substr(from, to - from) + R"(
def run():
    cooking = bad
    raise OperationFailed("The attempted operation failed.")
try:
    run()
except BaseException as e:
    print(_avgen_describe_failure(e))
try:
    raise ValueError("plain")
except BaseException as e:
    print("plain:[" + _avgen_describe_failure(e) + "]")
)";
    const fs::path py = dir / "check.py";
    {
        std::ofstream out(py);
        out << script;
    }
    const fs::path outFile = dir / "out.txt";
    REQUIRE(std::system(("/usr/bin/python3 -I '" + py.string() + "' > '" + outFile.string() + "' 2>&1").c_str()) == 0);
    const std::string out = slurp(outFile);
    INFO(out);
    CHECK(out.find("Node /obj/geo1/copy1 errors: Missing second input") != std::string::npos);
    CHECK(out.find("Node /obj/geo1/copy1 warnings: Using default seed") != std::string::npos);
    CHECK(out.find("Upstream /obj/geo1/grid1 errors: Invalid parameter size") != std::string::npos);
    CHECK(out.find("plain:[]") != std::string::npos);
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

TEST_CASE("Real Houdini session: a network built in one run is cooked in the next, a subprocess cannot take a request, "
          "the scene is kept, and the session ends with the request",
          "[.houdini][ai][art][houdini][houdini-session]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    if (hython == nullptr || *hython == '\0') {
        SKIP("set AVGEN_TEST_HYTHON to a hython (run under tools/gpu-lock.sh)");
    }
    const fs::path root = freshDir("realsession");
    const char* realHomeEnv = std::getenv("HOME");
    REQUIRE(realHomeEnv != nullptr);
    ai::HoudiniConfig c;
    c.hython = hython;
    c.home = realHomeEnv;
    c.tempParent = root;
    c.callTimeout = std::chrono::minutes{5};
    ai::HoudiniLane lane;
    lane.configure(c);
    lane.waitForProbe();
    REQUIRE(lane.status().available);
    const fs::path project = root / "proj";
    fs::create_directories(project);
    const auto began = std::chrono::steady_clock::now();
    const api::CallResult first = runAs(lane, project, "real", R"PY(
import subprocess
geo = hou.node("/obj").createNode("geo", "crag")
box = geo.createNode("box")
rough = geo.createNode("mountain::2.0")
rough.setInput(0, box)
# A program that reads stdin must not see a request (stdin is /dev/null): it returns at once, having read nothing.
# (The sandbox runs only Houdini's programs and the shell, so the reader is the shell's own `read`.)
reader = subprocess.run(["/bin/sh", "-c", "read line; echo \"got:$line\""], capture_output=True, timeout=20)
base_prims = len(box.geometry().prims())
result = {"read": reader.stdout.decode().strip()}
)PY");
    const double firstSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    INFO(first.toWire().dump().substr(0, 4000));
    REQUIRE(first.success);
    CHECK(first.result.at("session").at("started") == true);
    CHECK(first.result.at("output").at("read") == "got:");
    const auto again = std::chrono::steady_clock::now();
    const api::CallResult second = runAs(lane, project, "real", R"PY(
tri = hou.node("/obj/crag").createNode("divide")
tri.setInput(0, rough)
tri.setDisplayFlag(True)
tri.setRenderFlag(True)
result = {"prims": len(tri.geometry().prims()), "base": base_prims, "obj": avgen_export_obj(tri, "crag")}
)PY",
                                         json{{"asset", "crag"}});
    const double secondSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - again).count();
    INFO(second.toWire().dump().substr(0, 4000));
    REQUIRE(second.success);
    CHECK(second.result.at("session").at("started") == false);
    CHECK(second.result.at("output").at("prims").get<int>() > second.result.at("output").at("base").get<int>());
    const std::string licence = second.result.at("capabilities").value("licence", std::string{});
    const std::string ext = licence.starts_with("apprentice") || licence.starts_with("edu") ? ".hipnc"
                            : licence.starts_with("indie")                                   ? ".hiplc"
                                                                                             : ".hip";
    CHECK(fs::file_size(project / "art" / "src" / "houdini" / ("crag" + ext)) > 1000);
    // A session call skips Houdini's start-up.
    CHECK(secondSeconds < firstSeconds);
    const pid_t pid = lane.sessionPid();
    REQUIRE(pid > 0);
    // The licence seat: a second Houdini (another lane's licence probe) while this session holds one.
    json secondSeat;
    {
        ai::HoudiniConfig c2 = c;
        c2.tempParent = root / "second";
        fs::create_directories(c2.tempParent);
        ai::HoudiniLane other;
        other.configure(c2);
        other.waitForProbe();
        secondSeat = other.status().toJson();
        other.stop();
    }
    INFO(secondSeat.dump());
    CHECK(secondSeat.value("available", false));
    lane.endSession();
    CHECK(lane.sessionPid() == -1);
    CHECK((::kill(pid, 0) != 0 && errno == ESRCH));
    // A new session after the old one ended still gets a licence seat.
    const api::CallResult after = runAs(lane, project, "real-2", "result = {'licence': AVGEN_CAPABILITIES['licence']}\n");
    INFO(after.toWire().dump().substr(0, 2000));
    CHECK(after.success);
    if (const char* keep = std::getenv("AVGEN_TEST_KEEP"); keep != nullptr && *keep != '\0') {
        std::ofstream(fs::path(keep) / "real-session.json")
            << json{{"first", first.toWire()}, {"second", second.toWire()}, {"after", after.toWire()},
                    {"firstSeconds", firstSeconds}, {"secondSeconds", secondSeconds},
                    {"secondSeat", secondSeat}}
                   .dump(2);
    }
    lane.stop();
}

TEST_CASE("Real Houdini scatter: avgen_export_points writes Copy to Points' placements, split by variant",
          "[.houdini][ai][art][houdini][scatter][adr3123]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    if (hython == nullptr || *hython == '\0') {
        SKIP("set AVGEN_TEST_HYTHON to a hython (run under tools/gpu-lock.sh)");
    }
    const fs::path root = freshDir("realpoints");
    const char* realHomeEnv = std::getenv("HOME");
    REQUIRE(realHomeEnv != nullptr);
    ai::HoudiniConfig c;
    c.hython = hython;
    c.home = realHomeEnv;
    c.tempParent = root;
    c.callTimeout = std::chrono::minutes{5};
    ai::HoudiniLane lane;
    lane.configure(c);
    lane.waitForProbe();
    REQUIRE(lane.status().available);
    const fs::path project = root / "proj";
    fs::create_directories(project);
    const auto began = std::chrono::steady_clock::now();
    const api::CallResult r = runAs(lane, project, "real", R"PY(
geo = hou.node("/obj").createNode("geo", "field")
grid = geo.createNode("grid")
grid.parm("sizex").set(100)
grid.parm("sizey").set(100)
pts = geo.createNode("scatter::2.0")
pts.setInput(0, grid)
pts.parm("npts").set(5000)
w = geo.createNode("attribwrangle")
w.setInput(0, pts)
w.parm("snippet").set('v@N = {1, 0, 0}; f@pscale = 0.5; i@variant = @ptnum % 2;')
files = avgen_export_points(w, "rock")
first = w.geometry().points()[0]
result = {"files": files, "count": len(w.geometry().points()), "first": list(first.position())}
)PY",
                                    json{{"asset", "rockfield"}});
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    INFO(r.toWire().dump().substr(0, 4000));
    REQUIRE(r.success);
    CHECK(r.result.at("output").at("files") ==
          json::array({"art/out/rock_0.points.json", "art/out/rock_1.points.json"}));
    std::size_t total = 0;
    for (const char* name : {"rock_0", "rock_1"}) {
        std::ifstream in(project / "art" / "out" / (std::string(name) + ".points.json"));
        const json doc = json::parse(in);
        const json& pts = doc.at("points");
        total += pts.size();
        REQUIRE_FALSE(pts.empty());
        const json& e = pts.at(0);
        REQUIRE(e.size() == 10);
        // N = +X: the copy's +Z turned onto +X is a quarter turn about +Y, (0, sin 45, 0, cos 45).
        CHECK(std::abs(e[3].get<double>()) < 1e-3);
        CHECK(std::abs(e[4].get<double>() - 0.7071) < 1e-3);
        CHECK(std::abs(e[5].get<double>()) < 1e-3);
        CHECK(std::abs(e[6].get<double>() - 0.7071) < 1e-3);
        CHECK(e[7] == 0.5);
        CHECK(e[9] == 0.5);
        CHECK(std::abs(e[1].get<double>()) < 1e-4); // on the grid
    }
    CHECK(total == 5000);
    if (const char* keep = std::getenv("AVGEN_TEST_KEEP"); keep != nullptr && *keep != '\0') {
        std::ofstream(fs::path(keep) / "real-points.json")
            << json{{"run", r.toWire()}, {"seconds", seconds}}.dump(2);
    }
    lane.stop();
}

using Catch::Approx;

TEST_CASE("Real Houdini volume: avgen_export_volume writes a fog VDB the engine's grid loads, the right way round",
          "[.houdini][ai][art][houdini][grid-file][adr3145]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    if (hython == nullptr || *hython == '\0') {
        SKIP("set AVGEN_TEST_HYTHON to a hython (run under tools/gpu-lock.sh)");
    }
    const fs::path root = freshDir("realvolume");
    const char* realHomeEnv = std::getenv("HOME");
    REQUIRE(realHomeEnv != nullptr);
    ai::HoudiniConfig c;
    c.hython = hython;
    c.home = realHomeEnv;
    c.tempParent = root;
    c.callTimeout = std::chrono::minutes{5};
    ai::HoudiniLane lane;
    lane.configure(c);
    lane.waitForProbe();
    REQUIRE(lane.status().available);
    const fs::path project = root / "proj";
    fs::create_directories(project);
    // A long box (4 x 2 x 2 m) off the origin, as a fog VDB: x is its long axis, so a reader that swapped axes would
    // find the density in the wrong place.
    const api::CallResult r = runAs(lane, project, "real", R"PY(
geo = hou.node("/obj").createNode("geo", "dust")
box = geo.createNode("box")
box.parmTuple("size").set((4, 2, 2))
box.parmTuple("t").set((3, 1, 0))
fog = geo.createNode("vdbfrompolygons")
fog.setInput(0, box)
fog.parm("voxelsize").set(0.1)
fog.parm("builddistance").set(0)
fog.parm("buildfog").set(1)
full = avgen_export_volume(fog, "dust")
small = avgen_export_volume(fog, "dust_small", max_resolution=16)
result = {"full": full, "small": small}
)PY",
                                    json{{"asset", "dust"}});
    INFO(r.toWire().dump().substr(0, 4000));
    REQUIRE(r.success);
    CHECK(r.result.at("output").at("full") == json::array({"art/out/dust.volume.json", "art/out/dust.density.f32"}));
    for (const char* name : {"dust", "dust_small"}) {
        INFO(name);
        std::ifstream in(project / "art" / "out" / (std::string(name) + ".volume.json"));
        const json desc = json::parse(in);
        spatial::GridField g = *spatial::GridField::fromJson(desc.at("grid"));
        REQUIRE(g.initialFile == "art/out/" + std::string(name) + ".density.f32");
        REQUIRE(spatial::loadGridInitialFile(g, project / g.initialFile).has_value());
        g.reset();
        INFO(desc.dump().substr(0, 600));
        // The bounds hold the box, with no more than a couple of cells' border.
        CHECK(g.boundsMin.x < 1.05f);
        CHECK(g.boundsMax.x > 4.95f);
        CHECK(g.boundsMax.x < 5.6f);
        CHECK(g.boundsMin.y > -0.6f);
        CHECK(g.boundsMax.y < 2.6f);
        // Dense inside the box, at both ends of its long axis; empty outside it.
        CHECK(g.sampleScalar({3.0f, 1.0f, 0.0f}) > 0.5f);
        CHECK(g.sampleScalar({4.4f, 1.0f, 0.0f}) > 0.3f);
        CHECK(g.sampleScalar({1.6f, 1.0f, 0.0f}) > 0.3f);
        CHECK(g.sampleScalar({3.0f, 1.0f, 1.6f}) < 0.05f);
        CHECK(g.sampleScalar({3.0f, 2.6f, 0.0f}) < 0.05f);
        CHECK(desc.at("peak").get<double>() > 0.5);
        // ADR-3178: the same file hands over a placed volume -- a box standing where the VDB was made, naming the field
        // -- which the engine reads as an effect as it is.
        const auto placed = world::EffectInstance::fromJson(desc.at("volume"));
        REQUIRE(placed.has_value());
        CHECK(placed->kind == world::EffectKind::Volume);
        CHECK(placed->values.getText("volume/grid") == std::string(name) + "Density");
        CHECK(placed->values.getFloat("volume/centerX", -99.0f) == Approx(0.5f * (g.boundsMin.x + g.boundsMax.x)).margin(1e-3));
        CHECK(placed->values.getFloat("volume/sizeX", 0.0f) == Approx(g.boundsMax.x - g.boundsMin.x).margin(1e-3));
        CHECK(placed->values.getFloat("volume/sizeY", 0.0f) == Approx(g.boundsMax.y - g.boundsMin.y).margin(1e-3));
        CHECK(placed->values.getFloat("volume/sizeZ", 0.0f) == Approx(g.boundsMax.z - g.boundsMin.z).margin(1e-3));
    }
    std::ifstream in(project / "art" / "out" / "dust_small.volume.json");
    const json small = json::parse(in);
    for (const json& axis : small.at("resolution")) {
        CHECK(axis.get<int>() <= 16);
    }
    if (const char* keep = std::getenv("AVGEN_TEST_KEEP"); keep != nullptr && *keep != '\0') {
        std::ofstream(fs::path(keep) / "real-volume.json") << r.toWire().dump(2);
        fs::copy_file(project / "art" / "out" / "dust.volume.json", fs::path(keep) / "dust.volume.json",
                      fs::copy_options::overwrite_existing);
    }
    lane.stop();
}

// ---- terrain from Houdini ---------------------------------------------------------------------------------------------

namespace {

ai::HoudiniConfig realConfig(const fs::path& root) {
    const char* realHomeEnv = std::getenv("HOME");
    REQUIRE(realHomeEnv != nullptr);
    ai::HoudiniConfig c;
    c.hython = std::getenv("AVGEN_TEST_HYTHON");
    c.home = realHomeEnv;
    c.tempParent = root;
    c.callTimeout = std::chrono::minutes{10};
    return c;
}

void keepResult(const char* file, const api::CallResult& r, double seconds) {
    if (const char* keep = std::getenv("AVGEN_TEST_KEEP"); keep != nullptr && *keep != '\0') {
        std::ofstream(fs::path(keep) / file) << json{{"run", r.toWire()}, {"seconds", seconds}}.dump(2);
    }
}

} // namespace

TEST_CASE("Real Houdini: a failed cook names the node, its errors, and the erroring input upstream",
          "[.houdini][ai][art][houdini][errors]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    if (hython == nullptr || *hython == '\0') {
        SKIP("set AVGEN_TEST_HYTHON to a hython (run under tools/gpu-lock.sh)");
    }
    const fs::path root = freshDir("realerrors");
    ai::HoudiniLane lane;
    lane.configure(realConfig(root));
    lane.waitForProbe();
    REQUIRE(lane.status().available);
    const fs::path project = root / "proj";
    fs::create_directories(project);
    const api::CallResult r = runAs(lane, project, "real", R"PY(
geo = hou.node("/obj").createNode("geo", "broken")
src = geo.createNode("file", "load_missing")
src.parm("file").set("missing_file_for_the_test.bgeo")
after = geo.createNode("xform", "after_load")
after.setInput(0, src)
after.cook(force=True)
)PY");
    INFO(r.toWire().dump().substr(0, 3000));
    REQUIRE_FALSE(r.success);
    const std::string message = r.error->message;
    CHECK(message.find("Node /obj/broken/after_load errors: ") != std::string::npos);
    CHECK(message.find("Upstream /obj/broken/load_missing errors: Unable to read file") != std::string::npos);
}

TEST_CASE("Real Houdini terrain: avgen_export_heightfield writes the height image the engine reads as the ground",
          "[.houdini][ai][art][houdini][terrain][adr3143]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    if (hython == nullptr || *hython == '\0') {
        SKIP("set AVGEN_TEST_HYTHON to a hython (run under tools/gpu-lock.sh)");
    }
    const fs::path root = freshDir("realterrain");
    ai::HoudiniLane lane;
    lane.configure(realConfig(root));
    lane.waitForProbe();
    REQUIRE(lane.status().available);
    const fs::path project = root / "proj";
    fs::create_directories(project);
    const auto began = std::chrono::steady_clock::now();
    const api::CallResult r = runAs(lane, project, "real", R"PY(
geo = hou.node("/obj").createNode("geo", "island")
hf = geo.createNode("heightfield")
for k, v in (("sizex", 200.0), ("sizey", 200.0), ("gridspacing", 1.0)):
    hf.parm(k).set(v)
noise = geo.createNode("heightfield_noise")
noise.setInput(0, hf)
noise.setDisplayFlag(True)
noise.setRenderFlag(True)
info = avgen_export_heightfield(noise, "island", size=256)
vol = [p for p in noise.geometry().prims() if p.attribValue("name") == "height"][0]
bb = vol.boundingBox()
probe = []
for (x, z) in ((-60.0, 40.0), (0.0, 0.0), (33.0, -71.0), (80.0, 80.0), (-90.0, -90.0)):
    probe.append([x, z, vol.sample(hou.Vector3(x, bb.center()[1], z))])
result = {"info": info, "probe": probe}
)PY",
                                    json{{"asset", "island"}});
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    INFO(r.toWire().dump().substr(0, 6000));
    REQUIRE(r.success);
    const json& out = r.result.at("output");
    const json& info = out.at("info");

    // The helper's own report.
    CHECK(info.at("image") == "art/out/island.height.png");
    CHECK(info.at("resolution") == json::array({256, 256}));
    CHECK(info.at("size") == json::array({200.0, 200.0})); // the heightfield node was 200 m square
    CHECK(info.at("warnings").empty());
    CHECK(info.at("patch").at("heightImage") == "art/out/island.height.png");
    CHECK(info.at("patch").at("imageBlend") == 1.0);
    CHECK(info.at("imageHeight").get<double>() > 1.0);
    REQUIRE(fs::exists(project / "art" / "out" / "island.height.png"));

    // Loaded as the engine's ground: the heights Houdini's volume gave at five places come back from the terrain.
    assets::AssetRegistry registry(project);
    json world = info.at("patch");
    world["name"] = "island";
    world["layers"] = json::array();
    world["features"] = json::array();
    const json doc{{"format", "avgen-scene"}, {"version", 1}, {"name", "island"},
                   {"nodes", json::array({json{{"name", "ground"}, {"kind", "terrain"},
                                               {"terrain", {{"chunkSize", 50.0}, {"resolution", 8}, {"lodLevels", 1}}},
                                               {"world", world}}})}};
    auto comp = scene::Composition::fromJson(doc, registry);
    const std::string why = comp.has_value() ? std::string() : comp.error().message;
    INFO(why);
    REQUIRE(comp.has_value());
    params::ParameterSet params;
    params::Modulator modulator;
    (*comp)->attach(params, modulator);
    FrameTime t;
    (*comp)->update(t);
    const world::TerrainQuery q = (*comp)->terrainQuery();
    REQUIRE(q.valid());
    const double range = info.at("imageHeight").get<double>();
    double worst = 0.0;
    for (const json& p : out.at("probe")) {
        const float expected = p[2].get<float>();
        const float got = q.heightAt({p[0].get<float>(), p[1].get<float>()});
        worst = std::max(worst, static_cast<double>(std::abs(expected - got)));
    }
    INFO("worst height error against Houdini's volume: " << worst << " m over a range of " << range);
    CHECK(worst < 0.02 * range + 0.02); // a 256-pixel image of a 200 m field, bilinear, 16 bit
    keepResult("real-terrain.json", r, seconds);
    if (const char* keep = std::getenv("AVGEN_TEST_KEEP"); keep != nullptr && *keep != '\0') {
        fs::copy_file(project / "art" / "out" / "island.height.png", fs::path(keep) / "island.height.png",
                      fs::copy_options::overwrite_existing);
    }
    lane.stop();
}

// ---- scatter that respects zones --------------------------------------------------------------------------------------

namespace {

bool inCircle(const json& e, double cx, double cz, double r) {
    return std::hypot(e[0].get<double>() - cx, e[2].get<double>() - cz) < r;
}

} // namespace

TEST_CASE("Real Houdini scatter: avgen_zone_mask keeps points out of circle, polygon and path zones",
          "[.houdini][ai][art][houdini][scatter][zones][adr3143]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    if (hython == nullptr || *hython == '\0') {
        SKIP("set AVGEN_TEST_HYTHON to a hython (run under tools/gpu-lock.sh)");
    }
    const fs::path root = freshDir("realzones");
    ai::HoudiniLane lane;
    lane.configure(realConfig(root));
    lane.waitForProbe();
    REQUIRE(lane.status().available);
    const fs::path project = root / "proj";
    fs::create_directories(project);
    const auto began = std::chrono::steady_clock::now();
    const api::CallResult r = runAs(lane, project, "real", R"PY(
geo = hou.node("/obj").createNode("geo", "field")
grid = geo.createNode("grid")
grid.parm("sizex").set(200)
grid.parm("sizey").set(200)
pts = geo.createNode("scatter::2.0")
pts.setInput(0, grid)
pts.parm("npts").set(6000)
zones = [{"circle": [20.0, -30.0, 25.0]}, {"polygon": [[-60, 20], [-20, 20], [-20, 60], [-60, 60]]},
         {"path": [[-90, -10], [0, 5], [90, 10]], "width": 10.0},
         {"circle": [-70.0, -70.0, 15.0], "feather": 10.0}]
zoned = avgen_zone_mask(pts, zones, seed=3)
w = avgen_scatter_attributes(zoned, variants=3, scale=(0.8, 1.4), yaw=True, seed=5)
files = avgen_export_points(w, "fern")
result = {"files": files, "before": len(pts.geometry().points()), "after": len(w.geometry().points()),
          "weights": [avgen_zone_weight(zones, *p) for p in ((20.0, -30.0), (-40.0, 40.0), (0.0, 5.0), (60.0, 80.0))]}
)PY",
                                    json{{"asset", "fern"}});
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    INFO(r.toWire().dump().substr(0, 4000));
    REQUIRE(r.success);
    const json& out = r.result.at("output");
    CHECK(out.at("weights") == json::array({0.0, 0.0, 0.0, 1.0}));
    CHECK(out.at("after").get<int>() < out.at("before").get<int>());
    CHECK(out.at("files").size() == 3);
    std::size_t total = 0;
    std::set<double> yaws;
    double smallest = 1e9;
    double largest = 0.0;
    int nearFeather = 0;
    for (const json& f : out.at("files")) {
        std::ifstream in(project / f.get<std::string>());
        const json file = json::parse(in);
        const json& pts = file.at("points");
        total += pts.size();
        for (const json& e : pts) {
            const double x = e[0].get<double>();
            const double z = e[2].get<double>();
            CHECK_FALSE(inCircle(e, 20.0, -30.0, 25.0));
            CHECK_FALSE((x > -60 && x < -20 && z > 20 && z < 60));
            // The track: a line from (-90, -10) to (0, 5) to (90, 10), 10 m across. Slanted, so a margin on the
            // vertical distance; away from its rounded ends.
            const double lineZ = x < 0 ? -10.0 + (x + 90.0) / 90.0 * 15.0 : 5.0 + x / 90.0 * 5.0;
            if (std::abs(x) < 85.0) {
                CHECK(std::abs(z - lineZ) > 4.0);
            }
            nearFeather += std::hypot(x + 70.0, z + 70.0) < 15.0 ? 1 : 0; // inside the feathered circle's disc
            yaws.insert(std::round(e[4].get<double>() * 100.0));
            smallest = std::min(smallest, e[7].get<double>());
            largest = std::max(largest, e[7].get<double>());
        }
        // The scene's own reader takes the file.
        auto pg = scene::ProceduralGeometry::fromJson(json{{"source", {{"kind", "mesh"}, {"asset", "fern.glb"}}},
                                                           {"distribution", {{"kind", "points"}, {"points", pts}}}});
        const std::string why = pg.has_value() ? std::string() : pg.error().message;
        INFO(why);
        CHECK(pg.has_value());
    }
    CHECK(total == static_cast<std::size_t>(out.at("after").get<int>()));
    CHECK(nearFeather == 0); // a cleared disc with a feathered rim: nothing inside the disc itself
    CHECK(yaws.size() > 20);
    CHECK(smallest >= 0.79);
    CHECK(largest <= 1.41);
    CHECK(largest - smallest > 0.3);
    keepResult("real-zones.json", r, seconds);
    lane.stop();
}

TEST_CASE("Real Houdini pyro: avgen_export_volume with a frame range writes a smoke sequence the engine plays",
          "[.houdini][ai][art][houdini][grid-frames][adr3148]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    if (hython == nullptr || *hython == '\0') {
        SKIP("set AVGEN_TEST_HYTHON to a hython (run under tools/gpu-lock.sh)");
    }
    const fs::path root = freshDir("realpyro");
    ai::HoudiniLane lane;
    lane.configure(realConfig(root));
    lane.waitForProbe();
    REQUIRE(lane.status().available);
    const fs::path project = root / "proj";
    fs::create_directories(project);
    // A small smoke source near the floor, simulated by the Pyro Solver SOP on the CPU for 24 frames, its density
    // made a VDB, and the whole range exported as one sequence.
    const api::CallResult r = runAs(lane, project, "real", R"PY(
info = {"set": {}, "missing": []}
def setp(node, names, value):
    for n in names:
        p = node.parm(n)
        if p is None:
            continue
        try:
            p.set(value)
        except Exception:
            items = list(p.menuItems()) if hasattr(p, "menuItems") else []
            if value not in items:
                continue
            p.set(items.index(value))
        info["set"][node.type().name() + "." + n] = value
        return n
    info["missing"].append([node.type().name(), names, sorted(q.name() for q in node.parms())])
geo = hou.node("/obj").createNode("geo", "puff")
box = geo.createNode("box")
box.parmTuple("size").set((0.6, 0.3, 0.6))
box.parmTuple("t").set((0, 0.3, 0))
sources = []
for field in ("density", "temperature"):
    fog = geo.createNode("vdbfrompolygons")
    fog.setInput(0, box)
    fog.parm("voxelsize").set(0.05)
    fog.parm("builddistance").set(0)
    fog.parm("buildfog").set(1)
    setp(fog, ["fogname", "fog_name"], field)
    sources.append(fog)
merge = geo.createNode("merge")
for i, n in enumerate(sources):
    merge.setInput(i, n)
solver = geo.createNode("pyrosolver")
solver.setInput(0, merge)
setp(solver, ["divsize"], 0.06)
hou.setFrame(24)
out = solver
g = solver.geometry()
names = sorted(set(str(p.attribValue("name")) for p in g.prims())) if g.findPrimAttrib("name") else []
info["solver_out"] = {"names": names, "types": sorted(set(p.type().name() for p in g.prims()))}
if not any(p.type() == hou.primType.VDB for p in g.prims()):
    out = geo.createNode("convertvdb")
    out.setInput(0, solver)
    setp(out, ["conversion"], "vdb")
info["errors"] = [n.path() + ": " + " ".join(n.errors()) for n in sources + [solver, out] if n.errors()]
if info["missing"]:
    raise ValueError("parms not found: %r" % (info["missing"],))
try:
    files = avgen_export_volume(out, "puff", frames=(1, 24), fps=24, max_resolution=48)
except Exception as e:
    raise ValueError("%s; info %r" % (e, info))
result = {"files": files, "info": info}
)PY",
                                    json{{"asset", "puff"}});
    INFO(r.toWire().dump().substr(0, 6000));
    REQUIRE(r.success);
    CHECK(r.result.at("output").at("files") == json::array({"art/out/puff.volume.json", "art/out/puff.density.f32"}));
    std::ifstream in(project / "art" / "out" / "puff.volume.json");
    const json desc = json::parse(in);
    INFO(desc.dump().substr(0, 1500));
    spatial::GridField g = *spatial::GridField::fromJson(desc.at("grid"));
    REQUIRE(g.sequence());
    CHECK(g.frameCount == 24);
    CHECK(g.frameRate == 24.0f);
    for (int axis = 0; axis < 3; ++axis) {
        CHECK(g.resolution[axis] <= 48);
    }
    REQUIRE(spatial::loadGridFrames(g, project / g.framesFile).has_value());
    // The smoke rises: its density-weighted height grows from an early frame to the last, and the frames differ.
    auto centreY = [&](int frame) {
        auto values = g.frames->frame(frame);
        REQUIRE(values.has_value());
        double mass = 0.0;
        double y = 0.0;
        for (int k = 0; k < g.resolution.z; ++k) {
            for (int j = 0; j < g.resolution.y; ++j) {
                for (int i = 0; i < g.resolution.x; ++i) {
                    const float d = (**values)[g.index(i, j, k)];
                    mass += d;
                    y += d * g.cellCenter(i, j, k).y;
                }
            }
        }
        return std::pair{mass, mass > 0.0 ? y / mass : 0.0};
    };
    const auto [early, earlyY] = centreY(4);
    const auto [late, lateY] = centreY(23);
    INFO("mass " << early << " -> " << late << ", height " << earlyY << " -> " << lateY);
    CHECK(early > 0.0);
    CHECK(late > 0.0);
    CHECK(lateY > earlyY + 0.1);
    // Every frame's bounds are the grid's: the source near the floor and the plume above it both fit.
    CHECK(g.boundsMin.y < 0.2f);
    CHECK(desc.at("peak").get<double>() > 0.1);
    if (const char* keep = std::getenv("AVGEN_TEST_KEEP"); keep != nullptr && *keep != '\0') {
        std::ofstream(fs::path(keep) / "real-pyro.json") << r.toWire().dump(2);
        for (const char* name : {"puff.volume.json", "puff.density.f32"}) {
            fs::copy_file(project / "art" / "out" / name, fs::path(keep) / name, fs::copy_options::overwrite_existing);
        }
    }
    lane.stop();
}
