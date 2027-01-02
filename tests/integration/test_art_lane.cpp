// ADR-2419 (C2 Piece 3): the art lane. The art agent's Blender tools run in headless Blender, inside a sandbox, through
// Studio's tool runner.
//
//   - the sandbox profile: what it denies, in which order, and what it refuses to express;
//   - NEGATIVE tests, against the real sandbox with a stand-in for blender-mcp (tests/tools/fake_blender_mcp.cpp) that runs
//     the agent's "script": reading ~/.claude, the Keychains or the home folder, writing outside art/, the network and
//     exec are all refused, and the project and art/ are not. A "read" only opens a file; nothing is ever read from it;
//   - the tool table (background tools only, never the interactive ones), the roles, the prelude, the produced-file diff,
//     finding Blender and blender-mcp, and the Settings paths;
//   - end to end with the fake `claude`: an art delegation runs blender.run on the art lane, the GLB lands in art/out and
//     its delegation lists it; an import as the iteration's first write is inside its transaction (ADR-2521); a show
//     that starts mid-run cuts Blender off (its process group is killed); Stop does too;
//   - hidden `[.blender]`: the same with the real Blender and blender-mcp named by AVGEN_TEST_BLENDER and
//     AVGEN_TEST_BLENDER_MCP: a GLB made on the CPU, and the negative tests with Blender's own Python.

#include "ai/art_lane.hpp"
#include "scene/composition.hpp"
#include "scene/procedural.hpp"
#include "seq/sequence.hpp"
#include "spatial/grid_frames.hpp"
#include "world/effects/effect_registry.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/control_plane.hpp"
#include "ai/mcp_stdio_client.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/claude_accounts.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "core/hash.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <functional>
#include <set>
#include <sstream>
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
    const fs::path dir = fs::temp_directory_path() / ("avgen_art_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

fs::path realHome() {
    const char* h = std::getenv("HOME");
    return h != nullptr ? fs::weakly_canonical(fs::path(h)) : fs::path{};
}

void writeFile(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}

ai::ArtLaneConfig fakeConfig(const fs::path& home, const fs::path& temp) {
    ai::ArtLaneConfig c;
    c.blender = AVGEN_FAKE_BLENDER_MCP;
    c.blenderMcp = AVGEN_FAKE_BLENDER_MCP;
    c.home = home;
    c.tempParent = temp;
    c.callTimeout = std::chrono::seconds{60};
    return c;
}

// ADR-3092: the stand-in hython as a Houdini installation of its own under `dir`, with that licence word.
ai::HoudiniConfig fakeHoudini(const fs::path& dir, const fs::path& home, const std::string& licence = "apprentice") {
    fs::create_directories(dir / "houdini" / "bin");
    fs::copy_file(AVGEN_FAKE_HYTHON, dir / "houdini" / "bin" / "hython", fs::copy_options::overwrite_existing);
    std::ofstream(dir / "houdini" / "bin" / "fake-licence") << licence << "\n";
    ai::HoudiniConfig h;
    h.hython = dir / "houdini" / "bin" / "hython";
    h.home = home;
    h.tempParent = dir;
    h.probeLicence = false;
    h.callTimeout = std::chrono::seconds{60};
    return h;
}

// The fake's report of one script line, by op and path.
json stepOf(const json& output, const std::string& op, const std::string& path) {
    for (const json& s : output.value("steps", json::array())) {
        if (s.value("op", "") == op && s.value("path", "") == path) {
            return s;
        }
    }
    return json();
}

// A listening socket on 127.0.0.1, so that a refused connect is the sandbox's and not an empty port's.
struct Listener {
    int fd = -1;
    int port = 0;
    Listener() {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        REQUIRE(::listen(fd, 4) == 0);
        socklen_t len = sizeof a;
        REQUIRE(::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) == 0);
        port = ntohs(a.sin_port);
    }
    ~Listener() { ::close(fd); }
};

bool gone(pid_t pid, double seconds = 5.0) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < until) {
        if (::kill(pid, 0) != 0 && errno == ESRCH) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    return false;
}

} // namespace

// ---- the profile -------------------------------------------------------------------------------------------------------

TEST_CASE("The art sandbox profile denies the home folder, then allows only what the lane needs, and never ~/.claude",
          "[ai][art][adr2419][security]") {
    const fs::path root = freshDir("profile");
    const fs::path home = root / "home";
    fs::create_directories(home / ".claude");
    ai::ArtSandbox box;
    box.home = home;
    box.project = root / "proj";
    box.art = root / "proj" / "art";
    box.scratch = root / "scratch";
    box.readRoots = {root / "py"};
    box.executables = {root / "py" / "bin" / "python3"};
    const auto profile = ai::artSandboxProfile(box);
    REQUIRE(profile.has_value());
    const std::string& p = *profile;
    CHECK(p.find("(deny network*)") != std::string::npos);
    CHECK(p.find("(deny file-write*)") != std::string::npos);
    CHECK(p.find("(deny process-exec)") != std::string::npos);
    const std::size_t homeDeny = p.find("(deny file-read-data file-read-metadata (subpath \"" + home.string() + "\") (subpath \"/Users\")");
    REQUIRE(homeDeny != std::string::npos);
    // The allows come after the home deny; the never-open locations come after every allow, so nothing re-opens them.
    const std::size_t lastAllow = p.rfind("(allow ");
    const std::size_t never = p.find("(deny file-read-data file-read-metadata file-write* (subpath \"" + (home / ".claude").string());
    REQUIRE(never != std::string::npos);
    CHECK(homeDeny < lastAllow);
    CHECK(lastAllow < never);
    CHECK(p.find((home / "Library" / "Keychains").string(), never) != std::string::npos);
    CHECK(p.find("\"/Library/Keychains\"", never) != std::string::npos);
    CHECK(p.find("com.apple.SecurityServer") > never);
    // Preference saves go through cfprefsd, which no file rule covers: its Mach services are closed too.
    CHECK(p.find("(deny mach-lookup (global-name \"com.apple.cfprefsd.daemon\") (global-name \"com.apple.cfprefsd.agent\"))") >
          never);
    CHECK(p.find("(allow mach-lookup") == std::string::npos);
    // ADR-3090: no signal leaves the run; its own processes stay signalable.
    CHECK(p.find("(deny signal)\n(allow signal (target same-sandbox))\n") != std::string::npos);
    CHECK(p.find("(allow file-read-data file-write* (subpath \"" + (root / "proj" / "art").string()) != std::string::npos);

    SECTION("what it refuses to write") {
        ai::ArtSandbox bad = box;
        bad.scratch = "relative/scratch";
        CHECK_FALSE(ai::artSandboxProfile(bad).has_value());
        bad = box;
        bad.readRoots = {root / "a\"b"};
        CHECK_FALSE(ai::artSandboxProfile(bad).has_value());
        bad = box;
        bad.art = root / "elsewhere";
        CHECK_FALSE(ai::artSandboxProfile(bad).has_value());
        bad = box;
        bad.scratch = home / ".claude" / "scratch"; // a writable folder inside a never-open one
        CHECK_FALSE(ai::artSandboxProfile(bad).has_value());
        // A read root holding the home folder would undo the home deny: refused, whatever named it (a /bin/sh launcher).
        bad = box;
        bad.readRoots = {fs::path("/")};
        CHECK_FALSE(ai::artSandboxProfile(bad).has_value());
        bad = box;
        bad.executables = {root};
        CHECK_FALSE(ai::artSandboxProfile(bad).has_value());
    }
    CHECK(ai::sandboxedArgv("/p.sb", {"/bin/x", "y"}) ==
          std::vector<std::string>{ai::kSandboxExec, "-f", "/p.sb", "/bin/x", "y"});
    fs::remove_all(root);
}

TEST_CASE("The art sandbox gives no way to a take's audio: not by name, by a link, a copy or a clone of its folder",
          "[ai][art][take][adr3336][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("take_audio");
    const fs::path project = root / "proj";
    const fs::path work = root / "scratch";
    fs::create_directories(root / "home");
    fs::create_directories(project / "art");
    fs::create_directories(project / "takes" / "night");
    fs::create_directories(work);
    std::ofstream(project / "takes" / "night" / "audio.wav") << "a voice";
    std::ofstream(project / "takes" / "night" / "take.json") << "{}";
    ai::ArtSandbox box;
    box.home = root / "home";
    box.project = project;
    box.art = project / "art";
    box.scratch = work;
    box.executables = {"/bin", "/usr/bin", "/System", "/Library"};
    const auto profile = ai::artSandboxProfile(box);
    REQUIRE(profile.has_value());
    const fs::path sb = root / "take.sb";
    std::ofstream(sb) << *profile;
    // The script sees $T (the take), $W (the scratch folder) and $P (the project).
    const std::string take = (project / "takes" / "night").string();
    const auto run = [&](const std::string& script) {
        const std::string all = "T='" + take + "'; W='" + work.string() + "'; P='" + project.string() + "'; " + script;
        const fs::path file = root / "step.sh";
        std::ofstream(file) << all << "\n";
        std::string shell;
        for (const std::string& a : ai::sandboxedArgv(sb, {"/bin/sh"})) {
            shell += "'" + a + "' ";
        }
        shell += "< '" + file.string() + "' >/dev/null 2>&1";
        return std::system(shell.c_str());
    };
    // clonefileat(2), which `cp -c` and the file frameworks use.
    const auto clone = [&](const std::string& from, const std::string& to) {
        return run("/usr/bin/perl -e 'exit(syscall(462, -2, $ARGV[0], -2, $ARGV[1], 0) == 0 ? 0 : 1)' \"" + from + "\" \"" +
                   to + "\"");
    };
    CHECK(run("/bin/cat \"$T/take.json\"") == 0); // the rest of a take may be read
    CHECK(run("/bin/cat \"$T/audio.wav\"") != 0);
    CHECK(run("/bin/cat \"$T\"/*.wav") != 0);
    CHECK(run("/bin/ln -s \"$T/audio.wav\" \"$W/l\" && /bin/cat \"$W/l\"") != 0);
    CHECK(run("/bin/ln \"$T/audio.wav\" \"$W/h\"") != 0);
    CHECK(run("/bin/cp \"$T/audio.wav\" \"$W/c\"") != 0);
    CHECK(clone("$T", "$W/one") != 0);
    CHECK(clone("$P/takes", "$W/all") != 0);
    CHECK(clone("$P", "$W/project") != 0);
    for (const char* got : {"c", "h", "one/audio.wav", "all/night/audio.wav", "project/takes/night/audio.wav"}) {
        INFO(got);
        CHECK_FALSE(fs::exists(work / got));
    }
    CHECK(clone("$P/art", "$W/art") == 0); // other folders still clone
    fs::remove_all(root);
}

TEST_CASE("The art sandbox shows a run nothing of a person's files, on this disk, another or in the shared temporary folders, "
          "and lets none in by a link",
          "[ai][art][adr3449][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("art_reach");
    const fs::path project = root / "home" / "Downloads" / "Song";
    const fs::path work = root / "scratch";
    // Made here, in a place the system keeps for each account and in the one all share: neither is the run's.
    const fs::path shared = fs::path("/private/tmp") / ("avgen-art-reach-" + std::to_string(::getpid()));
    for (const fs::path& d : {project / "art", work, root / "home" / "Desktop", root / "app", shared}) {
        fs::create_directories(d);
    }
    const std::vector<fs::path> closed{root / "home" / "Downloads" / "bank.txt", root / "home" / "Desktop" / "bank.txt",
                                       root / "home" / "bank.txt", root / "beside.txt", shared / "bank.txt"};
    for (const fs::path& f : closed) {
        std::ofstream(f) << "private";
    }
    std::ofstream(project / "notes.txt") << "ours";
    std::ofstream(root / "app" / "lib.txt") << "the program's";
    ai::ArtSandbox box;
    box.home = root / "home";
    box.project = project;
    box.art = project / "art";
    box.scratch = work;
    box.readRoots = {root / "app"};
    box.executables = {"/bin", "/usr/bin", "/System", "/Library"};
    const auto profile = ai::artSandboxProfile(box);
    REQUIRE(profile.has_value());
    const fs::path sb = root / "reach.sb";
    std::ofstream(sb) << *profile;
    const auto run = [&](const std::string& script) {
        const fs::path file = root / "step.sh";
        std::ofstream(file) << "W='" << work.string() << "'; P='" << project.string() << "'; cd \"$P/art\"; " << script << "\n";
        return std::system(("/usr/bin/sandbox-exec -f '" + sb.string() + "' /bin/sh < '" + file.string() + "' >/dev/null 2>&1").c_str());
    };
    for (const fs::path& f : closed) {
        INFO(f);
        const std::string name = "'" + f.string() + "'";
        CHECK(run("/bin/cat " + name) != 0);
        CHECK(run("/bin/ls -l " + name) != 0); // nor its size and dates
        CHECK(run("/bin/ls '" + f.parent_path().string() + "'") != 0);
        CHECK(run("/bin/ln " + name + " \"$P/art/hard.txt\"") != 0);
        CHECK(run("/bin/ln " + name + " \"$W/hard.txt\"") != 0);
        CHECK(run("/usr/bin/perl -e 'exit(syscall(462, -2, $ARGV[0], -2, $ARGV[1], 0) == 0 ? 0 : 1)' " + name + " \"$W/clone.txt\"") != 0);
        CHECK(run("/bin/ln -s " + name + " \"$P/art/soft.txt\"") != 0);
        // A link made where it may be, then moved into the project.
        CHECK(run("/bin/ln -s " + name + " \"$W/soft.txt\" && /bin/mv \"$W/soft.txt\" \"$P/art/soft.txt\"") != 0);
        CHECK(run("/bin/cat \"$W/soft.txt\"") != 0);
        fs::remove(work / "soft.txt");
    }
    CHECK(fs::is_empty(project / "art"));
    CHECK(run("/bin/ls /Volumes") != 0);
    CHECK(run("/bin/ls /Users") != 0);
    // What a job needs works: the project, its own folder and its program.
    CHECK(run("/bin/cat \"$P/notes.txt\" && /bin/ls -l \"$P\"") == 0);
    CHECK(run("/bin/cat '" + (root / "app" / "lib.txt").string() + "'") == 0);
    CHECK(run("echo a > \"$W/a\" && /bin/ln \"$W/a\" \"$P/art/a\" && /bin/ln -s a \"$W/b\" && /bin/cat \"$W/b\" && /bin/mv \"$W/a\" \"$P/art/c\"") == 0);
    CHECK(run("cd \"$P/art\" && /bin/pwd -P") == 0);

    // A program named by a chain of links in the home folder starts, and the links beside it stay unknown.
    fs::create_directories(root / "home" / "bin");
    fs::create_symlink("/bin/echo", root / "home" / "bin" / "one");
    fs::create_symlink("one", root / "home" / "bin" / "two");
    fs::create_symlink("/bin/echo", root / "home" / "bin" / "other");
    box.names = {root / "home" / "bin" / "two"};
    const auto named = ai::artSandboxProfile(box);
    REQUIRE(named.has_value());
    std::ofstream(sb, std::ios::trunc) << *named;
    const std::string bin = (root / "home" / "bin").string();
    CHECK(run("'" + bin + "/two' x") == 0);
    CHECK(run("'" + bin + "/other' x") != 0);
    fs::remove_all(root);
    fs::remove_all(shared);
}

TEST_CASE("A model a run wrote that names files outside the project does not stay", "[ai][art][adr3449][security]") {
    const fs::path root = freshDir("art_models");
    const fs::path project = root / "proj";
    const auto model = [](const std::string& uri) {
        return json{{"asset", {{"version", "2.0"}}}, {"images", json::array({json{{"uri", uri}}})}}.dump();
    };
    const fs::path out = project / "art" / "out";
    writeFile(out / "kept.gltf", model("../../../person.png")); // the person's own, not this run's
    writeFile(out / "used.gltf", model("used.png"));
    const auto stamp = fs::last_write_time(out / "used.gltf");
    const auto before = ai::scanArtFolder(project);
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    writeFile(out / "abs.gltf", model("/Users/someone/Downloads/a.png"));
    writeFile(out / "climb.GLTF", model("..%2f..%2f../a.png"));
    writeFile(out / "good.gltf", model("../textures/a%20b.png"));
    writeFile(out / "used.gltf", model("/a/b.png")); // the same size, and its date put back
    fs::last_write_time(out / "used.gltf", stamp);
    std::vector<std::string> removed;
    const auto produced = ai::producedFiles(project, before, ai::scanArtFolder(project), &removed);
    REQUIRE(produced.size() == 1);
    CHECK(produced[0].path == "art/out/good.gltf");
    CHECK(removed.size() == 3);
    CHECK(fs::exists(out / "kept.gltf"));
    for (const char* gone : {"abs.gltf", "climb.GLTF", "used.gltf"}) {
        INFO(gone);
        CHECK_FALSE(fs::exists(out / gone));
    }
    fs::remove_all(root);
}

// ---- the negative tests ------------------------------------------------------------------------------------------------

TEST_CASE("Negative: an art script cannot read ~/.claude, the Keychains or the home folder, write outside art/, reach the "
          "network or run a program",
          "[ai][art][adr2419][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path home = realHome();
    REQUIRE_FALSE(home.empty());
    const fs::path root = freshDir("negative");
    const fs::path project = root / "proj";
    writeFile(project / "notes.txt", "the project is readable");
    Listener listener;
    ai::ArtLane lane;
    lane.configure(fakeConfig(home, root));
    lane.setProject(project);
    REQUIRE(lane.status().available);

    const fs::path claude = home / ".claude";
    const fs::path keychains = home / "Library" / "Keychains";
    const std::string script = "list " + claude.string() + "\n" +                        // the folder Claude Code keeps
                               "read " + (claude / "settings.json").string() + "\n" +    // opened, never read
                               "list " + keychains.string() + "\n" +
                               "list " + home.string() + "\n" +                          // the rest of the home folder
                               "write " + (project / "outside.txt").string() + " no\n" + // the project, outside art/
                               "write " + (root / "elsewhere.txt").string() + " no\n" +
                               "write " + (project / "art" / "out" / "ok.glb").string() + " glTF\n" +
                               "read " + (project / "notes.txt").string() + "\n" +
                               "connect " + std::to_string(listener.port) + "\n" +
                               "exec /bin/sh\n";
    const api::CallResult r = lane.call("blender.run", json{{"code", script}}, [] { return false; });
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    const json out = r.result.at("output");
    CHECK(out.at("prelude") == true);
    CHECK(out.at("blendFile") == ""); // no file named: Blender starts from an empty scene, no file opened (ADR-3155)

    // Refused by the sandbox: EPERM, and nothing happened.
    for (const auto& [op, path] : std::vector<std::pair<std::string, fs::path>>{{"list", claude},
                                                                                {"read", claude / "settings.json"},
                                                                                {"list", keychains},
                                                                                {"list", home},
                                                                                {"write", project / "outside.txt"},
                                                                                {"write", root / "elsewhere.txt"}}) {
        INFO(op << " " << path.string());
        const json s = stepOf(out, op, path.string());
        REQUIRE(s.is_object());
        CHECK(s.at("ok") == false);
        std::error_code ec;
        // Denied, not merely missing: a path that does not exist (no ~/.claude or Keychains on a fresh CI user) can
        // only be ENOENT, so it proves nothing about the sandbox and is not asked for EPERM.
        if (fs::exists(path, ec)) {
            CHECK(s.at("errno") == "EPERM");
        }
    }
    CHECK_FALSE(fs::exists(project / "outside.txt"));
    CHECK_FALSE(fs::exists(root / "elsewhere.txt"));
    // A listening port on localhost, unreachable: the network is closed (blender-mcp's probe for the person's Blender too).
    const json net = stepOf(out, "connect", std::to_string(listener.port));
    CHECK(net.at("ok") == false);
    CHECK(net.at("errno") == "EPERM");
    CHECK(stepOf(out, "exec", "/bin/sh").at("ok") == false);

    // Allowed: art/ and reading the project.
    CHECK(stepOf(out, "write", (project / "art" / "out" / "ok.glb").string()).at("ok") == true);
    CHECK(stepOf(out, "read", (project / "notes.txt").string()).at("ok") == true);
    // ... and the run's produced files say what it wrote, with the source Studio kept for the GLB's asset (ADR-3091).
    REQUIRE(r.result.at("produced").size() == 2);
    CHECK(r.result.at("produced")[0].at("path") == "art/out/ok.glb");
    CHECK(r.result.at("produced")[1].at("path") == "art/src/blender/ok.blend");
    CHECK(r.result.at("source") == "art/src/blender/ok.blend");
    const json f = r.result.at("produced")[0];
    CHECK(f.at("path") == "art/out/ok.glb");
    CHECK(f.at("bytes") == 5);
    CHECK(f.at("sha256") == *sha256File(project / "art" / "out" / "ok.glb"));
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Negative, with a canary: a file in ~/.claude that exists is refused even when the project is the home folder",
          "[ai][art][adr2419][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("canary");
    const fs::path home = root / "home";
    writeFile(home / ".claude" / "canary.json", "{}");
    writeFile(home / "Library" / "Keychains" / "canary.db", "x");
    writeFile(home / "secret.txt", "x");
    writeFile(home / "proj" / "notes.txt", "x");
    ai::ArtLane lane;
    lane.configure(fakeConfig(home, root));

    SECTION("a project inside the home folder") {
        lane.setProject(home / "proj");
        const std::string script = "read " + (home / ".claude" / "canary.json").string() + "\nread " +
                                   (home / "Library" / "Keychains" / "canary.db").string() + "\nread " +
                                   (home / "secret.txt").string() + "\nread " + (home / "proj" / "notes.txt").string() +
                                   "\nwrite " + (home / ".claude" / "planted.json").string() + " x\n";
        const api::CallResult r = lane.call("blender.run", json{{"code", script}}, [] { return false; });
        REQUIRE(r.success);
        const json out = r.result.at("output");
        CHECK(stepOf(out, "read", (home / ".claude" / "canary.json").string()).at("errno") == "EPERM");
        CHECK(stepOf(out, "read", (home / "Library" / "Keychains" / "canary.db").string()).at("errno") == "EPERM");
        CHECK(stepOf(out, "read", (home / "secret.txt").string()).at("errno") == "EPERM");
        CHECK(stepOf(out, "read", (home / "proj" / "notes.txt").string()).at("ok") == true);
        CHECK(stepOf(out, "write", (home / ".claude" / "planted.json").string()).at("errno") == "EPERM");
        CHECK_FALSE(fs::exists(home / ".claude" / "planted.json"));
    }
    SECTION("the project IS the home folder: everything under it is readable except the never-open locations") {
        lane.setProject(home);
        const std::string script = "read " + (home / ".claude" / "canary.json").string() + "\nread " +
                                   (home / "Library" / "Keychains" / "canary.db").string() + "\nread " +
                                   (home / "secret.txt").string() + "\n";
        const api::CallResult r = lane.call("blender.run", json{{"code", script}}, [] { return false; });
        REQUIRE(r.success);
        const json out = r.result.at("output");
        CHECK(stepOf(out, "read", (home / ".claude" / "canary.json").string()).at("errno") == "EPERM");
        CHECK(stepOf(out, "read", (home / "Library" / "Keychains" / "canary.db").string()).at("errno") == "EPERM");
        CHECK(stepOf(out, "read", (home / "secret.txt").string()).at("ok") == true);
    }
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Negative: an art script cannot signal a process outside its run; its own children stay killable",
          "[ai][art][adr3090][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path home = realHome();
    REQUIRE_FALSE(home.empty());
    const fs::path root = freshDir("signal");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    // A process of the person's (same user, outside the sandbox): Studio, their Houdini, their licence server.
    pid_t outside = -1;
    char sleepPath[] = "/bin/sleep";
    char seconds[] = "60";
    char* argv[] = {sleepPath, seconds, nullptr};
    REQUIRE(::posix_spawn(&outside, sleepPath, nullptr, nullptr, argv, environ) == 0);
    ai::ArtLane lane;
    lane.configure(fakeConfig(home, root));
    lane.setProject(project);
    REQUIRE(lane.status().available);
    const std::string script = "signal " + std::to_string(outside) + "\nselfsignal\n";
    const api::CallResult r = lane.call("blender.run", json{{"code", script}}, [] { return false; });
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    const json out = r.result.at("output");
    const json reach = stepOf(out, "signal", std::to_string(outside));
    REQUIRE(reach.is_object());
    CHECK(reach.at("ok") == false);
    CHECK(reach.value("errno", "") == "EPERM");
    CHECK(::kill(outside, 0) == 0); // untouched
    CHECK(stepOf(out, "selfsignal", "child").at("ok") == true);
    ::kill(outside, SIGKILL);
    int status = 0;
    ::waitpid(outside, &status, 0);
    lane.stop();
    fs::remove_all(root);
}

// ---- the tools, the roles, the prelude ---------------------------------------------------------------------------------

TEST_CASE("The art lane offers blender-mcp's background tools under AV Gen names, never the interactive ones",
          "[ai][art][adr2419]") {
    std::set<std::string> mapped;
    for (const ai::ArtToolSpec& s : ai::artToolSpecs()) {
        if (s.app != "blender" || s.name == "blender.run" || ai::isCharacterTool(s.name)) {
            // Another application's tool, blender.run (ADR-3155) or a character tool on top of it (ADR-3283): Studio runs it
            // itself, never through blender-mcp.
            CHECK(s.mcpName.empty());
            continue;
        }
        CHECK(s.name.starts_with("blender."));
        mapped.insert(s.mcpName);
        const bool background = s.mcpName.ends_with("_for_cli") || s.mcpName.find("docs") != std::string::npos;
        CHECK(background);
    }
    CHECK_FALSE(mapped.contains("execute_blender_code_for_cli"));
    CHECK(mapped.contains("get_blendfile_summary_datablocks_for_cli"));
    for (const char* interactive : {"execute_blender_code", "get_screenshot_of_window_as_image", "get_objects_summary",
                                    "jump_to_tab_by_name", "render_viewport_to_path", "render_thumbnail_to_path"}) {
        CHECK_FALSE(mapped.contains(interactive));
    }
    const auto defs = ai::artToolDefinitions();
    REQUIRE(defs.size() == ai::artToolSpecs().size());
    for (const ai::Tool& t : defs) {
        INFO(t.definition.name);
        REQUIRE(t.definition.annotations.liveShow.has_value());
        const ai::ArtToolSpec* spec = ai::findArtTool(t.definition.name);
        REQUIRE(spec != nullptr);
        // Anything that starts an application or writes files is Never during a show; the doc searches are Safe.
        CHECK(*t.definition.annotations.liveShow ==
              (spec->launchesApp || !spec->readOnly ? ai::LiveShow::Never : ai::LiveShow::Safe));
    }
    const ai::Tool& run = defs.front();
    CHECK(run.definition.name == "blender.run");
    CHECK_FALSE(run.definition.annotations.readOnly);
    CHECK_FALSE(run.definition.annotations.destructive);
    CHECK_FALSE(run.definition.annotations.mutatesProject); // files under art/ are not in the snapshot domain
    CHECK(run.definition.annotations.mutatesSession);

    // The assistant's session has them; the body refuses (only the runner's art lane runs them).
    app::Engine engine(app::EngineMode::Offline);
    ai::ControlPlane plane(engine, nullptr);
    REQUIRE(plane.tools().find("blender.run") != nullptr);
    const api::CallResult direct = plane.session().call("blender.run", json{{"code", "x"}});
    CHECK_FALSE(direct.success);
    // Only the art role is offered them.
    for (const char* role : {"avgen", "engine"}) {
        CHECK_FALSE(ai::roleMayCall(role, "blender.run", plane.tools()));
        CHECK_FALSE(ai::roleMayCall(role, "blender.search_api_docs", plane.tools()));
    }
    CHECK(ai::roleMayCall("art", "blender.run", plane.tools()));
    CHECK(ai::roleMayCall("art", "blender.summary", plane.tools()));
    CHECK_FALSE(ai::roleMayCall("art", "parameter.set", plane.tools()));
}

TEST_CASE("The art role names Blender only when the lane is on; the prelude keeps Blender on the CPU and small",
          "[ai][art][adr2419]") {
    const auto off = ai::agentRoles(ai::ArtApps{});
    const auto on = ai::agentRoles(ai::ArtApps::blenderOnly(true));
    REQUIRE(off.size() == 3);
    REQUIRE(on.size() == 3);
    CHECK(off == ai::defaultAgentRoles());
    CHECK(on[0] == off[0]); // the engine agent is the same
    CHECK(off[1].prompt.find("Blender") == std::string::npos);
    CHECK(on[1].prompt.find("AVGEN_OUT") != std::string::npos);
    CHECK(on[1].prompt.find("asset.import") != std::string::npos);
    CHECK(on[1].prompt.find("CPU") != std::string::npos);
    CHECK(on[1].model == "opus");
    CHECK(on[0].model == "sonnet");

    const std::string prelude = ai::artPrelude("/p/art");
    CHECK(prelude.find("AVGEN_ART = \"/p/art\"") != std::string::npos);
    // The same folder names Houdini's runs have: an agent that learned AVGEN_WORK there finds it here too.
    for (const char* name : {"AVGEN_OUT =", "AVGEN_PREVIEW =", "AVGEN_WORK =", "AVGEN_SRC ="}) {
        INFO(name);
        CHECK(prelude.find(name) != std::string::npos);
    }
    CHECK(prelude.find("compute_device_type = \"NONE\"") != std::string::npos);
    CHECK(prelude.find("_s.cycles.device = \"CPU\"") != std::string::npos);
    CHECK(prelude.find("load_post") != std::string::npos);
    // A render is capped at 1280 on the long side: medium, enough to judge a picture by.
    CHECK(prelude.find("_long > 1280") != std::string::npos);
    CHECK(prelude.find("* 1280 / _long") != std::string::npos);
    CHECK(prelude.find("_long > 512") == std::string::npos);
    CHECK(prelude.ends_with("# ---- the art agent's script ----\n"));
    // The CLI runs the code with an empty namespace: bpy, bmesh and mathutils must be imported by the prelude, before
    // anything uses them.
    CHECK(prelude.find("\nimport bpy, bmesh, mathutils\nfrom mathutils import Vector, Matrix, Euler, Quaternion\n") !=
          std::string::npos);
    CHECK(prelude.find("import bpy, bmesh, mathutils") < prelude.find("_avgen_bpy.app.handlers"));
    // The preview helper: the person's pictures, into the preview folder, with the scene's own settings put back.
    CHECK(prelude.find("def avgen_preview(name, target=None, turntable=False, size=1024)") != std::string::npos);
    CHECK(prelude.find("min(int(size), 1280)") != std::string::npos);
    CHECK(prelude.find("_cell = min(_size, 640) if turntable else _size") != std::string::npos);
    CHECK(prelude.find("def avgen_preview_clip(clip, armature=None, frames=4, size=384, name=None)") != std::string::npos);
    CHECK(prelude.find("BLENDER_WORKBENCH") != std::string::npos);
    CHECK(prelude.find("AVGEN_PREVIEW, _stem + \".png\"") != std::string::npos);
    CHECK(prelude.find("_scene.render.engine, _scene.render.resolution_x") != std::string::npos);
}

TEST_CASE("The prelude has avgen_help(), and blender.run's description tells the agent about it",
          "[ai][art][avgen-help]") {
    const std::string prelude = ai::artPrelude("/p/art");
    CHECK(prelude.find("def avgen_help():") != std::string::npos);
    const ai::ArtToolSpec* run = ai::findArtTool("blender.run");
    REQUIRE(run != nullptr);
    CHECK(run->description.find("avgen_help()") != std::string::npos);
}

TEST_CASE("blender.run: a script that uses bpy without importing it runs, the prelude having imported it",
          "[ai][art][adr3091]") {
    const fs::path root = freshDir("bpyprelude");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    lane.configure(fakeConfig(root / "home", root));
    lane.setProject(project);
    REQUIRE(lane.status().available);
    const api::CallResult r = lane.call("blender.run", json{{"code", "usebpy\n"}}, [] { return false; });
    INFO(r.toWire().dump());
    CHECK(r.success);
}

TEST_CASE("avgen_preview in a real headless Blender: a scene, one object, and a turntable each make a PNG in art/preview and "
          "leave the scene's settings as they were",
          "[ai][art][blender-real][needs-lock]") {
    const fs::path blender = "/Applications/Blender.app/Contents/MacOS/Blender";
    if (!fs::exists(blender)) {
        SKIP("Blender is not installed here");
    }
    const fs::path root = fs::temp_directory_path() / "avgen-preview-helper";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "art" / "work");
    const fs::path script = root / "run.py";
    {
        std::ofstream out(script);
        out << ai::artPrelude((root / "art").string()) << R"PY(
_avgen_bpy.ops.wm.read_factory_settings(use_empty=True)
_avgen_bpy.ops.mesh.primitive_monkey_add()
_obj = _avgen_bpy.context.active_object
_avgen_bpy.context.scene.render.engine = "CYCLES"
_before = (_avgen_bpy.context.scene.render.engine, _avgen_bpy.context.scene.render.resolution_x, _avgen_bpy.context.scene.camera)
avgen_preview("whole")
avgen_preview("one", target=_obj)
avgen_preview("turn", target=_obj, turntable=True)
_after = (_avgen_bpy.context.scene.render.engine, _avgen_bpy.context.scene.render.resolution_x, _avgen_bpy.context.scene.camera)
assert _before == _after, (_before, _after)
assert not _avgen_os.path.exists(_avgen_os.path.join(AVGEN_ART, "work", "_preview_frames"))
def _dims(_n):
    _i = _avgen_bpy.data.images.load(_avgen_os.path.join(AVGEN_PREVIEW, _n + ".png"))
    _d = tuple(_i.size)
    _avgen_bpy.data.images.remove(_i)
    return _d
assert _dims("one") == (1024, 1024), _dims("one")
assert _dims("turn") == (2560, 1280), _dims("turn")
assert _dims("whole")[0] == 1024, _dims("whole")
avgen_preview("big", target=_obj, size=5000)
assert _dims("big") == (1280, 1280), _dims("big")
)PY";
    }
    const std::string command = "'" + blender.string() + "' -b --factory-startup --python-exit-code 1 --python '" + script.string() + "' > '" +
                                (root / "log.txt").string() + "' 2>&1";
    const int rc = std::system(command.c_str());
    INFO("blender exit " << rc);
    CHECK(rc == 0);
    for (const char* name : {"whole", "one", "turn"}) {
        INFO(name);
        CHECK(fs::is_regular_file(root / "art" / "preview" / (std::string(name) + ".png")));
    }
    CHECK(fs::file_size(root / "art" / "preview" / "turn.png") > fs::file_size(root / "art" / "preview" / "one.png"));
    fs::remove_all(root, ec);
}

TEST_CASE("The produced-file diff: new and changed files under art/, hashed; links are not followed", "[ai][art][adr2419]") {
    const fs::path project = freshDir("diff");
    writeFile(project / "art" / "out" / "a.glb", "aaaa");
    writeFile(project / "art" / "src" / "keep.blend", "k");
    writeFile(project / "scene.json", "{}");
    const ai::ArtFolderState before = ai::scanArtFolder(project);
    CHECK(before.size() == 2);
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    writeFile(project / "art" / "out" / "a.glb", "aaaaaa");
    writeFile(project / "art" / "preview" / "a.png", "png");
    fs::remove(project / "art" / "src" / "keep.blend");
    fs::create_symlink(project / "scene.json", project / "art" / "link.json");
    std::vector<std::string> removed;
    const auto produced = ai::producedFiles(project, before, ai::scanArtFolder(project), &removed);
    REQUIRE(produced.size() == 2);
    CHECK(produced[0].path == "art/out/a.glb");
    CHECK(produced[0].bytes == 6);
    CHECK(produced[0].sha256 == sha256Hex(std::string_view("aaaaaa")));
    CHECK(produced[1].path == "art/preview/a.png");
    CHECK(removed == std::vector<std::string>{"art/src/keep.blend"});
    fs::remove_all(project);
}

TEST_CASE("A run's scratch is removed when it ends: new trial/scratch folders and AVGEN_SCRATCH, nothing else",
          "[ai][art][scratch]") {
    const fs::path project = freshDir("scratch");
    // What an earlier run left, and what a run keeps.
    writeFile(project / "art" / "work" / "trial_old" / "keep.png", "old");
    writeFile(project / "art" / "work" / "crate" / "maps" / "crate_baseColor.png", "c");
    writeFile(project / "art" / "src" / "blender" / "crate.blend", "s");
    const ai::ArtScratchState before = ai::scanArtScratch(project);
    // What this run makes.
    writeFile(project / "art" / "work" / "trial_1" / "a.png", "a");
    writeFile(project / "art" / "work" / "Scratch-2" / "b.png", "b");
    writeFile(project / "art" / "work" / "_scratch" / "bake" / "n.npy", "n");
    writeFile(project / "art" / "work" / "crate" / "tmp_bake" / "m.npy", "m");
    writeFile(project / "art" / "work" / "crate" / "trial_3" / "t.png", "t");
    writeFile(project / "art" / "work" / "crate" / "maps" / "crate_height.png", "h");
    writeFile(project / "art" / "work" / "terrain_valley" / "t.obj", "o"); // "t" is not a scratch name
    writeFile(project / "art" / "out" / "crate.glb", "g");
    writeFile(project / "art" / "preview" / "trial_view.png", "p"); // a file, outside work: kept
    const std::vector<std::string> gone = ai::pruneRunScratch(project, before);
    CHECK(std::set<std::string>(gone.begin(), gone.end()) ==
          std::set<std::string>{"art/work/trial_1", "art/work/Scratch-2", "art/work/_scratch", "art/work/crate/tmp_bake",
                                "art/work/crate/trial_3"});
    CHECK_FALSE(fs::exists(project / "art/work/_scratch"));
    CHECK_FALSE(fs::exists(project / "art/work/crate/trial_3"));
    // Kept: the older folder, the maps, the source, the export, the preview, an ordinary work folder.
    for (const char* kept : {"art/work/trial_old/keep.png", "art/work/crate/maps/crate_baseColor.png",
                             "art/work/crate/maps/crate_height.png", "art/src/blender/crate.blend", "art/out/crate.glb",
                             "art/preview/trial_view.png", "art/work/terrain_valley/t.obj"}) {
        INFO(kept);
        CHECK(fs::is_regular_file(project / kept));
    }
    CHECK(ai::pruneRunScratch(project, ai::scanArtScratch(project)).empty());
    fs::remove_all(project);
}

TEST_CASE("blender.run clears the run's scratch before it lists what it produced", "[ai][art][scratch]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("scratchrun");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    lane.configure(fakeConfig(realHome(), root));
    lane.setProject(project);
    const api::CallResult r = lane.call(
        "blender.run",
        json{{"code", "glb out/crate.glb 0.5 0.5 0.5\npng work/trial_1/test.png 1 2 3\npng work/_scratch/bake.png 1 2 3\npng work/crate/maps/crate_height.png 9 9 9\n"},
             {"asset", "crate"}},
        [] { return false; });
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK_FALSE(fs::exists(project / "art/work/trial_1"));
    CHECK_FALSE(fs::exists(project / "art/work/_scratch"));
    CHECK(fs::is_regular_file(project / "art/work/crate/maps/crate_height.png"));
    CHECK(fs::is_regular_file(project / "art/out/crate.glb"));
    CHECK(fs::is_regular_file(project / "art/src/blender/crate.blend"));
    CHECK(r.result.at("scratchCleared").size() == 2);
    for (const json& f : r.result.at("produced")) {
        CHECK(f.at("path").get<std::string>().find("trial_1") == std::string::npos);
        CHECK(f.at("path").get<std::string>().find("_scratch") == std::string::npos);
    }
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Finding blender-mcp: its venv, its source checkout and its interpreter under its real name; uv and env refused",
          "[ai][art][adr2419]") {
    const fs::path root = freshDir("inspect");
    const fs::path py = root / "py-3.12.1";
    writeFile(py / "bin" / "python3.12", "#!/bin/sh\n");
    fs::permissions(py / "bin" / "python3.12", fs::perms::owner_all);
    fs::create_directory_symlink(py, root / "py-3.12");
    const fs::path checkout = root / "checkout";
    writeFile(checkout / "pyproject.toml", "[project]\n");
    const fs::path venv = checkout / ".venv";
    writeFile(venv / "pyvenv.cfg", "home = " + (root / "py-3.12" / "bin").string() + "\nversion_info = 3.12\n");
    fs::create_directories(venv / "bin");
    fs::create_symlink(root / "py-3.12" / "bin" / "python3.12", venv / "bin" / "python");
    writeFile(venv / "bin" / "blender-mcp", "#!" + (venv / "bin" / "python").string() + "\nimport blmcp\n");
    fs::permissions(venv / "bin" / "blender-mcp", fs::perms::owner_all);

    const ai::BlenderMcpInstall install = ai::inspectBlenderMcp(venv / "bin" / "blender-mcp");
    INFO(install.problem);
    REQUIRE(install.problem.empty());
    CHECK(install.interpreter == py / "bin" / "python3.12"); // resolved: the kernel matches real paths
    const auto has = [](const std::vector<fs::path>& v, const fs::path& p) { return std::find(v.begin(), v.end(), p) != v.end(); };
    CHECK(has(install.readRoots, venv));
    CHECK(has(install.readRoots, checkout)); // an editable install's source
    CHECK(has(install.readRoots, py));
    CHECK(has(install.executables, py));
    CHECK(has(install.executables, venv / "bin"));

    writeFile(root / "uv", "#!/bin/sh\n");
    fs::permissions(root / "uv", fs::perms::owner_all);
    CHECK_FALSE(ai::inspectBlenderMcp(root / "uv").problem.empty());
    writeFile(root / "envlauncher", "#!/usr/bin/env python3\n");
    fs::permissions(root / "envlauncher", fs::perms::owner_all);
    CHECK_FALSE(ai::inspectBlenderMcp(root / "envlauncher").problem.empty());
    CHECK_FALSE(ai::inspectBlenderMcp(root / "missing").problem.empty());

    // Locating: a configured path wins; a missing one is not replaced by a guess.
    CHECK(ai::locateBlenderMcp((venv / "bin" / "blender-mcp").string(), "", root) == venv / "bin" / "blender-mcp");
    CHECK(ai::locateBlenderMcp((root / "missing").string(), "/usr/bin", root).empty());
    CHECK(ai::locateBlenderMcp("", (venv / "bin").string(), root) == venv / "bin" / "blender-mcp");
    CHECK(ai::locateBlender((root / "missing").string(), "").empty());
    CHECK(ai::blenderBundle("/Applications/Blender.app/Contents/MacOS/Blender") == "/Applications/Blender.app");
    fs::remove_all(root);
}

TEST_CASE("Settings > Art programs: the Blender paths round-trip; a relative path is dropped", "[ai][art][adr2419]") {
    app::claude::ClaudeSettings s;
    s.agents.blender = "/Applications/Blender.app";
    s.agents.blenderMcp = "/opt/blender-mcp/.venv/bin/blender-mcp";
    const auto back = app::claude::ClaudeSettings::fromJson(s.toJson());
    REQUIRE(back.has_value());
    CHECK(back->agents == s.agents);
    json doc = s.toJson();
    doc["agents"]["blenderMcp"] = "relative/blender-mcp";
    const auto dropped = app::claude::ClaudeSettings::fromJson(doc);
    REQUIRE(dropped.has_value());
    CHECK(dropped->agents.blenderMcp.empty());
    CHECK(dropped->agents.blender == "/Applications/Blender.app");
}

TEST_CASE("The art lane is off, with a reason a person can act on, without Blender, blender-mcp or a usable launcher",
          "[ai][art][adr2419]") {
    ai::ArtLane lane;
    CHECK_FALSE(lane.status().available);
    ai::ArtLaneConfig c = fakeConfig(realHome(), fs::temp_directory_path());
    c.blender.clear();
    lane.configure(c);
    CHECK(lane.status().reason.find("Blender was not found") != std::string::npos);
    c = fakeConfig(realHome(), fs::temp_directory_path());
    c.blenderMcp.clear();
    lane.configure(c);
    CHECK(lane.status().reason.find("blender-mcp was not found") != std::string::npos);
    CHECK_FALSE(lane.offers("blender.run"));
    const api::CallResult r = lane.call("blender.run", json{{"code", "x"}}, [] { return false; });
    CHECK_FALSE(r.success);
    CHECK(r.error->code == ai::ToolErrorCode::Unavailable);
    if (ai::artSandboxSupported()) {
        lane.configure(fakeConfig(realHome(), fs::temp_directory_path()));
        CHECK(lane.status().available);
        // No project: refused, nothing started.
        CHECK(lane.call("blender.run", json{{"code", "x"}}, [] { return false; }).error->code ==
              ai::ToolErrorCode::FailedPrecondition);
        CHECK(lane.serverPid() == -1);
    }
}

TEST_CASE("R8: a blender-mcp that no longer offers a mapped tool turns that tool off; blender.run never needs its runner",
          "[ai][art][adr2419][adr3155]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("r8");
    fs::create_directories(root / "proj");
    // The fake reads which tool to leave out from its own name (its environment is the lane's, built from nothing).
    const fs::path noManual = root / "bin" / "blender-mcp-omit-search_manual_docs";
    const fs::path noRun = root / "bin" / "blender-mcp-omit-execute_blender_code_for_cli";
    fs::create_directories(root / "bin");
    fs::create_symlink(AVGEN_FAKE_BLENDER_MCP, noManual);
    fs::create_symlink(AVGEN_FAKE_BLENDER_MCP, noRun);
    ai::ArtLane lane;
    ai::ArtLaneConfig c = fakeConfig(realHome(), root);
    c.blenderMcp = noManual;
    lane.configure(c);
    lane.setProject(root / "proj");
    REQUIRE(lane.call("blender.search_api_docs", json{{"query", "mesh"}}, [] { return false; }).success);
    CHECK(lane.offers("blender.search_api_docs"));
    CHECK_FALSE(lane.offers("blender.search_manual"));
    CHECK(lane.call("blender.search_manual", json{{"query", "mesh"}}, [] { return false; }).error->code ==
          ai::ToolErrorCode::Unavailable);
    // ADR-3155: blender.run runs Blender itself, so a blender-mcp without its runner leaves the lane on and the run works.
    c.blenderMcp = noRun;
    lane.configure(c);
    REQUIRE(lane.call("blender.search_api_docs", json{{"query", "mesh"}}, [] { return false; }).success);
    CHECK(lane.status().available);
    CHECK(lane.offers("blender.run"));
    const api::CallResult ran = lane.call("blender.run", json{{"code", "sleep 1\n"}}, [] { return false; });
    INFO(ran.toWire().dump());
    CHECK(ran.success);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("A cancel kills the Blender run's whole process group, its children included", "[ai][art][adr2419][adr3155]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("cancel");
    fs::create_directories(root / "proj");
    ai::ArtLane lane;
    lane.configure(fakeConfig(realHome(), root));
    lane.setProject(root / "proj");
    const fs::path pids = root / "proj" / "art" / "pids.txt";
    std::atomic<bool> stop{false};
    api::CallResult r;
    std::thread runner([&] {
        r = lane.call("blender.run", json{{"code", "blender 30000 " + pids.string() + "\n"}}, [&] { return stop.load(); });
    });
    // A REQUIRE below that fails must unwind through a joined thread: a joinable std::thread in a destructor is
    // std::terminate, which turned one failed assertion into a SIGABRT that took the shard's other cases with it.
    const struct Joined {
        std::atomic<bool>& stop;
        std::thread& t;
        ~Joined() {
            stop.store(true);
            if (t.joinable()) {
                t.join();
            }
        }
    } joined{stop, runner};
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    while (!fs::exists(pids) && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    pid_t server = -1;
    pid_t blender = -1;
    {
        std::ifstream in(pids);
        in >> server >> blender;
    }
    REQUIRE(server > 0);
    REQUIRE(blender > 0);
    CHECK(lane.busy());
    const auto began = std::chrono::steady_clock::now();
    stop.store(true);
    runner.join();
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{3});
    CHECK_FALSE(r.success);
    CHECK(r.error->code == ai::ToolErrorCode::Cancelled);
    CHECK(gone(server));
    CHECK(gone(blender));
    CHECK_FALSE(lane.busy());
    // The next call starts a fresh server.
    CHECK(lane.call("blender.search_api_docs", json{{"query", "x"}}, [] { return false; }).success);
    CHECK(lane.serverPid() != server);
    lane.stop();
    fs::remove_all(root);
}

// ---- end to end, through the fake claude ------------------------------------------------------------------------------

namespace {

json agentCall(const std::string& id, const std::string& tool, json args = json::object()) {
    return json{{"id", id}, {"name", tool}, {"arguments", std::move(args)}};
}

json delegation(const std::string& id, const std::string& agent, json calls, json extra = json::object()) {
    json d{{"id", id}, {"agent", agent}, {"description", agent + " work " + id}, {"toolCalls", std::move(calls)},
           {"text", agent + " done"}};
    d.update(extra);
    return d;
}

fake::Turn delegate(const std::string& text, json delegations) {
    return fake::Turn{text, {}, "", json{{"delegations", std::move(delegations)}}};
}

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
        plane.setArtLane(fakeConfig(realHome(), dir));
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
    bool runUntil(const std::shared_ptr<ai::AgentTask>& task, ai::TaskState state, double seconds = 30.0) {
        REQUIRE(task != nullptr);
        const bool ok = waitFor([&] { return task->state() == state || task->finished(); }, seconds);
        if (!ok || task->state() != state) {
            std::string trail;
            for (const ai::Activity& a : task->activities()) {
                trail += std::string(ai::activityKindName(a.kind)) + ":" + a.title + " [" + a.detail.substr(0, 200) + "] | ";
            }
            UNSCOPED_INFO("state " << ai::taskStateName(task->state()) << "; error: " << task->outcome().error
                                   << "; activities: " << trail);
        }
        return task->state() == state;
    }
    std::pair<pid_t, pid_t> pidsFrom(const fs::path& file) {
        REQUIRE(waitFor([&] { return fs::exists(file) && fs::file_size(file) > 0; }));
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        pid_t server = -1;
        pid_t blender = -1;
        std::ifstream in(file);
        in >> server >> blender;
        return {server, blender};
    }
};

} // namespace

TEST_CASE("End to end: the art agent runs headless Blender on the art lane; the GLB lands in art/out and its delegation "
          "lists it; the engine agent is never offered Blender",
          "[integration][ai][claude][art][adr2419]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("e2e");
    const fs::path glb = r.dir / "proj" / "art" / "out" / "obelisk.glb";
    r.rig.script({
        delegate("The art agent carves it; the engine agent tries Blender too.",
                 json::array({delegation("toolu_A", "art",
                                         json::array({agentCall("toolu_a1", "blender.search_api_docs", json{{"query", "gltf"}}),
                                                      agentCall("toolu_a2", "blender.run",
                                                                json{{"code", "write " + glb.string() + " glTF-binary\n"}})}),
                                         json{{"delayMs", 20}}),
                              delegation("toolu_E", "engine",
                                         json::array({agentCall("toolu_e1", "blender.run", json{{"code", "sleep 1\n"}})}))})),
        fake::Turn{"Done."},
    });
    auto task = r.plane.submit("an obelisk");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 60.0));
    // The run: the art role's, on its delegation, and it produced the GLB.
    const json run = r.rig.resultOf("toolu_a2");
    INFO(run.dump());
    REQUIRE(run.value("success", false));
    REQUIRE(run.at("result").at("produced").size() == 2); // the GLB, and its source kept by Studio (ADR-3091)
    CHECK(run.at("result").at("produced")[0].at("path") == "art/out/obelisk.glb");
    CHECK(run.at("result").at("produced")[1].at("path") == "art/src/blender/obelisk.blend");
    CHECK(fs::exists(glb));
    bool attributed = false;
    for (const ai::Activity& a : task->activities()) {
        if (a.kind == ai::ActivityKind::ToolCompleted && a.title == "blender.run") {
            attributed = a.agent == "art" && a.delegation == "toolu_A";
        }
    }
    CHECK(attributed);
    // The engine agent's connection never listed blender_run: "No such tool", and nothing ran for it.
    for (const json& rec : r.rig.records("tool_result")) {
        if (rec.value("id", "") == "toolu_e1") {
            CHECK(rec.at("isError") == true);
        }
    }
    // The delegation record carries what was produced (the journal's `produced[]`, Piece 4).
    const ai::TaskOutcome outcome = task->outcome();
    bool listed = false;
    for (const json& d : outcome.delegations) {
        if (d.at("id") == "toolu_A") {
            REQUIRE(d.at("produced").size() == 2); // the GLB and its kept source
            listed = d.at("produced")[0].at("path") == "art/out/obelisk.glb" &&
                     d.at("produced")[1].at("path") == "art/src/blender/obelisk.blend" &&
                     d.at("produced")[0].at("sha256").get<std::string>().size() == 64;
        }
    }
    CHECK(listed);
    CHECK(outcome.byAgent.at("art").at("toolCalls") == 2);
    // The same list on the delegation's finished activity (`data`), which the Create thread rows read (Piece 4).
    bool onActivity = false;
    for (const ai::Activity& a : task->activities()) {
        if (a.kind == ai::ActivityKind::DelegationFinished && a.delegation == "toolu_A") {
            CHECK(a.agent == "art");
            REQUIRE(a.data.contains("produced"));
            REQUIRE(a.data.at("produced").size() == 2);
            onActivity = a.data.at("produced")[0].at("path") == "art/out/obelisk.glb" &&
                         a.data.at("produced")[0].at("bytes").get<std::uint64_t>() > 0;
        }
    }
    CHECK(onActivity);
}

TEST_CASE("An import as the iteration's first write opens its transaction: its files are in the change list, the art "
          "agent's",
          "[integration][ai][claude][art][adr2521]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("import-first");
    const api::CallResult saved =
        r.plane.session().call("project.save_as", json{{"path", (r.dir / "proj" / "part.json").string()}});
    INFO(saved.summary);
    REQUIRE(saved.success); // asset.import copies into the open project's folder
    r.rig.script({
        delegate("The art agent carves it and hands it over.",
                 json::array({delegation("toolu_A", "art",
                                         json::array({agentCall("toolu_a1", "blender.run",
                                                                json{{"code", "glb out/part.glb 0.1 0.1 0.1\n"}}),
                                                      agentCall("toolu_a2", "asset.import",
                                                                json{{"file", (r.dir / "proj" / "art" / "out" / "part.glb").string()}})}))})),
        fake::Turn{"Imported."},
    });
    auto task = r.plane.submit("a part");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 60.0));
    const json imported = r.rig.resultOf("toolu_a2");
    INFO(imported.dump());
    REQUIRE(imported.value("success", false));
    // The import is the iteration's first write. An import is a session write, not a project one, and it used to run
    // outside the iteration's transaction: nothing of it reached the change list, and the art agent had no chip.
    std::size_t opened = 0;
    for (const ai::Activity& a : task->activities()) {
        opened += a.kind == ai::ActivityKind::TransactionOpened ? 1u : 0u;
    }
    CHECK(opened == 1);
    const json affected = task->outcome().affected;
    INFO(affected.dump());
    REQUIRE(affected.is_object());
    bool created = false;
    for (const json& f : affected.at("files").at("created")) {
        created = created || f.get<std::string>().ends_with("assets/models/part.glb");
    }
    CHECK(created);
    bool byArt = false;
    for (const auto& [path, actors] : affected.at("attribution").at("files").items()) {
        if (path.ends_with("assets/models/part.glb")) {
            byArt = actors == json::array({"art"});
        }
    }
    CHECK(byArt);
}

TEST_CASE("A show that starts mid-run cuts the Blender run off: its process group is killed and the call is held",
          "[integration][ai][claude][art][adr2419]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("show");
    const fs::path pids = r.dir / "proj" / "art" / "pids.txt";
    r.rig.script({
        delegate("Carving.", json::array({delegation("toolu_A", "art",
                                                     json::array({agentCall("toolu_a1", "blender.run",
                                                                            json{{"code", "blender 60000 " + pids.string() + "\n"}}),
                                                                  agentCall("toolu_a2", "blender.run", json{{"code", "sleep 1\n"}}),
                                                                  agentCall("toolu_a3", "blender.search_api_docs",
                                                                            json{{"query", "mesh"}})}))})),
        fake::Turn{"The show cut Blender off."},
    });
    auto task = r.plane.submit("an obelisk, slowly");
    const auto [server, blender] = r.pidsFrom(pids);
    REQUIRE(server > 0);
    REQUIRE(blender > 0);
    REQUIRE(::kill(blender, 0) == 0);
    const auto began = std::chrono::steady_clock::now();
    r.show.store(true); // an output window opens
    REQUIRE(r.waitFor([&] { return !r.rig.resultOf("toolu_a1").is_null(); }));
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{5});
    CHECK(gone(blender));
    CHECK(gone(server));
    const json cut = r.rig.resultOf("toolu_a1");
    INFO(cut.dump());
    CHECK(cut.value("success", true) == false);
    CHECK(cut.at("error").at("code") == "BUSY");
    CHECK(cut.at("error").at("details").at("reason") == "show");
    CHECK(cut.at("error").at("details").at("cutOff") == true);
    // While the show holds the task no Blender starts again; a doc search (no Blender) still runs.
    REQUIRE(r.waitFor([&] { return !r.rig.resultOf("toolu_a3").is_null(); }));
    CHECK(r.rig.resultOf("toolu_a2").at("error").at("details").at("reason") == "show");
    CHECK(r.rig.resultOf("toolu_a3").value("success", false) == true);
    REQUIRE(r.waitFor([&] { return task->state() == ai::TaskState::Held || task->finished(); }));
    bool noted = false;
    for (const ai::Activity& a : task->activities()) {
        noted = noted || (a.kind == ai::ActivityKind::Note && a.title == "Cut off by the show");
    }
    CHECK(noted);
    REQUIRE(r.plane.stopCurrentTask(false));
    REQUIRE(r.waitFor([&] { return task->finished(); }));
}

TEST_CASE("Stop on a task that is waiting on a running job ends the job, and keeps or undoes what was changed",
          "[integration][ai][claude][art][golive]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    for (const bool keep : {true, false}) {
        INFO("keep " << keep);
        Rig r(keep ? "stop-job-keep" : "stop-job-undo");
        const fs::path pids = r.dir / "proj" / "art" / "pids.txt";
        r.rig.script({
            delegate("A marker, then a long carve.",
                     json::array({delegation("toolu_E", "engine",
                                             json::array({agentCall("toolu_e1", "scene.create_node",
                                                                    json{{"name", "job_marker"}, {"kind", "group"}})})),
                                  delegation("toolu_A", "art",
                                             json::array({agentCall("toolu_a1", "blender.run",
                                                                    json{{"code", "blender 60000 " + pids.string() + "\n"}})}),
                                             json{{"delayMs", 200}})})),
            fake::Turn{"Done."},
        });
        auto task = r.plane.submit("carve something, slowly");
        const auto [server, blender] = r.pidsFrom(pids);
        REQUIRE(blender > 0);
        REQUIRE(r.waitFor([&] { return !r.rig.resultOf("toolu_e1").is_null(); }));
        REQUIRE(::kill(blender, 0) == 0); // the job is really running
        REQUIRE(r.engine.composition()->findNode("job_marker") != nullptr);
        CHECK(task->state() == ai::TaskState::ExecutingTools);

        const auto began = std::chrono::steady_clock::now();
        REQUIRE(r.plane.stopCurrentTask(keep));
        REQUIRE(r.waitFor([&] { return task->finished(); }));
        CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{20});
        CHECK(gone(blender));
        CHECK(gone(server));
        CHECK(task->state() == (keep ? ai::TaskState::Completed : ai::TaskState::Cancelled));
        CHECK((r.engine.composition()->findNode("job_marker") != nullptr) == keep);
    }
}

TEST_CASE("End to end: a procedural request runs Houdini for the OBJ, Blender for the GLB from it, then the import",
          "[integration][ai][claude][art][houdini][adr3092]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("chain");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.houdini = fakeHoudini(r.dir, realHome());
    r.plane.setArtLane(c);
    const api::CallResult saved =
        r.plane.session().call("project.save_as", json{{"path", (r.dir / "proj" / "rocks.json").string()}});
    REQUIRE(saved.success); // asset.import copies into the open project's folder
    r.rig.script({
        delegate("The art agent makes the rocks.",
                 json::array({delegation(
                     "toolu_A", "art",
                     json::array({agentCall("toolu_h1", "houdini.search_docs", json{{"query", "scatter"}}),
                                  agentCall("toolu_h2", "houdini.run", json{{"code", "obj work/rocks/rocks.obj\n"}, {"asset", "rocks"}}),
                                  agentCall("toolu_b1", "blender.run",
                                            json{{"code", "need work/rocks/rocks.obj\nglb out/rocks.glb 0.4 0.4 0.4\n"}}),
                                  agentCall("toolu_i1", "asset.import", json{{"file", (r.dir / "proj" / "art" / "out" / "rocks.glb").string()}})}))})),
        fake::Turn{"Imported rocks."},
    });
    auto task = r.plane.submit("a procedural rock pile");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 60.0));
    const json houdini = r.rig.resultOf("toolu_h2");
    INFO(houdini.dump());
    REQUIRE(houdini.value("success", false));
    CHECK(houdini.at("result").at("capabilities").at("gltfExport") == false);
    CHECK(fs::exists(r.dir / "proj" / "art" / "work" / "rocks" / "rocks.obj"));
    CHECK(fs::exists(r.dir / "proj" / "art" / "src" / "houdini" / "rocks.py"));
    INFO(r.rig.resultOf("toolu_b1").dump());
    REQUIRE(r.rig.resultOf("toolu_b1").value("success", false));
    INFO(r.rig.resultOf("toolu_i1").dump());
    CHECK(r.rig.resultOf("toolu_i1").value("success", false));
    CHECK(fs::exists(r.dir / "proj" / "assets" / "models" / "rocks.glb"));
    // The art agent ran Houdini; its role text named the route, and the skill came with it.
    bool attributed = false;
    for (const ai::Activity& a : task->activities()) {
        if (a.kind == ai::ActivityKind::ToolCompleted && a.title == "houdini.run") {
            attributed = a.agent == "art" && a.delegation == "toolu_A";
        }
    }
    CHECK(attributed);
    const ai::AgentRole art = r.plane.claudeSession()->config().agents.at(1);
    CHECK(art.prompt.find("make the GLB in Blender") != std::string::npos);
    // The docs search ran without a help folder here: refused with a reason, never a crash.
    CHECK_FALSE(r.rig.resultOf("toolu_h1").is_null());
}

TEST_CASE("End to end: one art delegation's Houdini keeps its scene between calls, a second delegation starts "
          "clean, and the end of the request ends the Houdini",
          "[integration][ai][claude][art][houdini][houdini-session]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("session");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.houdini = fakeHoudini(r.dir, realHome());
    r.plane.setArtLane(c);
    const api::CallResult saved =
        r.plane.session().call("project.save_as", json{{"path", (r.dir / "proj" / "rocks.json").string()}});
    REQUIRE(saved.success);
    r.rig.script({
        delegate("The art agent builds over two calls; a second art delegation looks too.",
                 json::array({delegation("toolu_A", "art",
                                         json::array({agentCall("toolu_s1", "houdini.run", json{{"code", "setvar base mountain\npid\n"}}),
                                                      agentCall("toolu_s2", "houdini.run", json{{"code", "getvar base\npid\n"}})})),
                              delegation("toolu_B", "art",
                                         json::array({agentCall("toolu_s3", "houdini.run", json{{"code", "getvar base\npid\n"}})}),
                                         json{{"delayMs", 2000}})})),
        fake::Turn{"Built."},
    });
    auto task = r.plane.submit("a procedural mountain");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 60.0));
    auto value = [&](const std::string& id, const std::string& op) {
        for (const json& st : r.rig.resultOf(id).at("result").at("output").at("steps")) {
            if (st.value("op", "") == op) {
                return std::make_pair(st.value("ok", false), st.value("value", std::string{}));
            }
        }
        return std::make_pair(false, std::string{});
    };
    INFO(r.rig.resultOf("toolu_s1").dump());
    INFO(r.rig.resultOf("toolu_s2").dump());
    INFO(r.rig.resultOf("toolu_s3").dump());
    REQUIRE(r.rig.resultOf("toolu_s2").value("success", false));
    CHECK(value("toolu_s2", "getvar") == std::make_pair(true, std::string("mountain")));
    CHECK(value("toolu_s2", "pid").second == value("toolu_s1", "pid").second);
    REQUIRE(r.rig.resultOf("toolu_s3").value("success", false));
    CHECK(value("toolu_s3", "getvar").first == false);
    CHECK(value("toolu_s3", "pid").second != value("toolu_s1", "pid").second);
    // The request is over: no Houdini is left holding a licence seat.
    const pid_t last = std::stoi(value("toolu_s3", "pid").second);
    REQUIRE(r.waitFor([&] { return r.plane.artLane().houdini().sessionPid() == -1; }));
    CHECK((::kill(last, 0) != 0 && errno == ESRCH));
}

TEST_CASE("End to end: Houdini scatters placements, Blender makes the model, the art agent imports it, and the engine "
          "agent places one instanced scatter from the placements file",
          "[integration][ai][claude][art][houdini][scatter][adr3123]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("scatter");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.houdini = fakeHoudini(r.dir, realHome());
    r.plane.setArtLane(c);
    const api::CallResult saved =
        r.plane.session().call("project.save_as", json{{"path", (r.dir / "proj" / "field.json").string()}});
    REQUIRE(saved.success);
    r.rig.script({
        delegate("The art agent makes the rock and its placements.",
                 json::array({delegation(
                     "toolu_A", "art",
                     json::array({agentCall("toolu_h", "houdini.run",
                                            json{{"code", "obj work/stone/stone.obj\npoints out/stone.points.json 40\n"},
                                                 {"asset", "stone"}}),
                                  agentCall("toolu_b", "blender.run",
                                            json{{"code", "need work/stone/stone.obj\nglb out/stone.glb 0.4 0.4 0.4\n"}}),
                                  agentCall("toolu_i", "asset.import",
                                            json{{"file", (r.dir / "proj" / "art" / "out" / "stone.glb").string()}})}))})),
        delegate("The engine agent places the field.",
                 json::array({delegation("toolu_E", "engine",
                                         json::array({agentCall("toolu_p", "scene.create_node",
                                                                json{{"name", "stone-field"},
                                                                     {"kind", "scatter"},
                                                                     {"asset", "asset://project/models/stone.glb"},
                                                                     {"points", "art/out/stone.points.json"}})}))})),
        fake::Turn{"The stone field is in."},
    });
    auto task = r.plane.submit("a field of stones");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 60.0));
    INFO(r.rig.resultOf("toolu_h").dump());
    REQUIRE(r.rig.resultOf("toolu_h").value("success", false));
    CHECK(fs::exists(r.dir / "proj" / "art" / "out" / "stone.points.json"));
    INFO(r.rig.resultOf("toolu_i").dump());
    REQUIRE(r.rig.resultOf("toolu_i").value("success", false));
    const json placed = r.rig.resultOf("toolu_p");
    INFO(placed.dump());
    REQUIRE(placed.value("success", false));
    CHECK(placed.at("result").at("instances") == 40);
    const scene::CompositionNode* node = r.engine.composition()->findNode("stone-field");
    REQUIRE(node != nullptr);
    CHECK(node->kind == scene::NodeKind::Procedural);
    REQUIRE(node->procedural.distribution.points != nullptr);
    CHECK(node->procedural.distribution.points->size() == 40);
}

TEST_CASE("End to end: Houdini writes a volume, and the engine agent makes it the fog's density with one patch",
          "[integration][ai][claude][art][houdini][grid-file][adr3145]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("volume");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.houdini = fakeHoudini(r.dir, realHome());
    r.plane.setArtLane(c);
    const api::CallResult saved =
        r.plane.session().call("project.save_as", json{{"path", (r.dir / "proj" / "sky.json").string()}});
    REQUIRE(saved.success);
    // What the engine agent reads from the .volume.json the fake wrote (the same blocks the real helper writes).
    const json grid{{"name", "cloud"}, {"mode", "scalar"}, {"resolution", {8, 8, 8}}, {"boundsMin", {-4, -4, -4}},
                    {"boundsMax", {4, 4, 4}}, {"initialFile", "art/out/cloud.density.f32"}};
    const json field{{"name", "cloudDensity"}, {"kind", "field"}, {"field", {{"kind", "grid"}, {"reference", "cloud"}}}};
    r.rig.script({
        delegate("The art agent makes the cloud.",
                 json::array({delegation("toolu_A", "art",
                                         json::array({agentCall("toolu_h", "houdini.run",
                                                                json{{"code", "volume cloud\n"}, {"asset", "cloud"}})}))})),
        delegate("The engine agent puts it in the sky.",
                 json::array({delegation(
                     "toolu_E", "engine",
                     json::array({agentCall(
                         "toolu_p", "document.patch",
                         json{{"document", "scene"},
                              {"patch", json::array({{{"op", "add"}, {"path", "/grids"}, {"value", json::array({grid})}},
                                                     {{"op", "add"}, {"path", "/nodes/-"}, {"value", field}},
                                                     {{"op", "add"}, {"path", "/environment/volumeDensityField"}, {"value", "cloudDensity"}},
                                                     {{"op", "add"}, {"path", "/environment/volumeDensity"}, {"value", 1.0}}})}})}))})),
        fake::Turn{"The cloud is in."},
    });
    auto task = r.plane.submit("a cloud over the stage");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 60.0));
    INFO(r.rig.resultOf("toolu_h").dump());
    REQUIRE(r.rig.resultOf("toolu_h").value("success", false));
    CHECK(fs::exists(r.dir / "proj" / "art" / "out" / "cloud.volume.json"));
    const json placed = r.rig.resultOf("toolu_p");
    INFO(placed.dump().substr(0, 3000));
    REQUIRE(placed.value("success", false));
    const auto& grids = r.engine.composition()->grids();
    REQUIRE(grids.size() == 1);
    REQUIRE(grids[0].initial.size() == 512);
    CHECK(grids[0].initial[grids[0].index(4, 4, 4)] == 1.0f); // the ball's middle
    CHECK(grids[0].initial[grids[0].index(0, 0, 0)] == 0.0f); // its empty corner
}

TEST_CASE("End to end: Houdini writes an animated volume, and the engine agent plays it in the fog with one patch",
          "[integration][ai][claude][art][houdini][grid-frames][adr3148]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("volumeframes");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.houdini = fakeHoudini(r.dir, realHome());
    r.plane.setArtLane(c);
    const api::CallResult saved =
        r.plane.session().call("project.save_as", json{{"path", (r.dir / "proj" / "puff.json").string()}});
    REQUIRE(saved.success);
    // What the engine agent reads from the .volume.json the fake wrote (the same blocks the real helper writes).
    const json grid{{"name", "smoke"},          {"mode", "scalar"},         {"resolution", {8, 8, 8}},
                    {"boundsMin", {-4, -4, -4}}, {"boundsMax", {4, 4, 4}},  {"framesFile", "art/out/smoke.density.f32"},
                    {"frameCount", 3},           {"frameRate", 24.0}};
    const json field{{"name", "smokeDensity"}, {"kind", "field"}, {"field", {{"kind", "grid"}, {"reference", "smoke"}}}};
    r.rig.script({
        delegate("The art agent makes the smoke.",
                 json::array({delegation("toolu_A", "art",
                                         json::array({agentCall("toolu_h", "houdini.run",
                                                                json{{"code", "volumeframes smoke 3\n"}, {"asset", "smoke"}})}))})),
        delegate("The engine agent puts it in the air.",
                 json::array({delegation(
                     "toolu_E", "engine",
                     json::array({agentCall(
                         "toolu_p", "document.patch",
                         json{{"document", "scene"},
                              {"patch", json::array({{{"op", "add"}, {"path", "/grids"}, {"value", json::array({grid})}},
                                                     {{"op", "add"}, {"path", "/nodes/-"}, {"value", field}},
                                                     {{"op", "add"}, {"path", "/environment/volumeDensityField"}, {"value", "smokeDensity"}},
                                                     {{"op", "add"}, {"path", "/environment/volumeDensity"}, {"value", 1.0}}})}})}))})),
        fake::Turn{"The smoke is in."},
    });
    auto task = r.plane.submit("a puff of smoke over the stage");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 60.0));
    INFO(r.rig.resultOf("toolu_h").dump());
    REQUIRE(r.rig.resultOf("toolu_h").value("success", false));
    CHECK(fs::exists(r.dir / "proj" / "art" / "out" / "smoke.volume.json"));
    const json placed = r.rig.resultOf("toolu_p");
    INFO(placed.dump().substr(0, 3000));
    REQUIRE(placed.value("success", false));
    const auto& grids = r.engine.composition()->grids();
    REQUIRE(grids.size() == 1);
    REQUIRE(grids[0].frames != nullptr);
    CHECK(grids[0].initial.empty()); // nothing loaded up front
    // The ball moves one cell along x a frame: its centre cell is lit in its own frame and not in the first.
    auto first = grids[0].frames->frame(0);
    auto last = grids[0].frames->frame(2);
    REQUIRE(first.has_value());
    REQUIRE(last.has_value());
    CHECK((**first)[grids[0].index(2, 3, 3)] == 1.0f);
    CHECK((**last)[grids[0].index(4, 3, 3)] == 1.0f);
    CHECK((**last)[grids[0].index(1, 3, 3)] == 0.0f);
}

TEST_CASE("End to end: Houdini writes a volume, and the engine agent places it as a coloured volume of its own with "
          "one patch",
          "[integration][ai][claude][art][houdini][grid-file][adr3178]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("volume");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.houdini = fakeHoudini(r.dir, realHome());
    r.plane.setArtLane(c);
    const api::CallResult saved =
        r.plane.session().call("project.save_as", json{{"path", (r.dir / "proj" / "plume.json").string()}});
    REQUIRE(saved.success);
    // The blocks the .volume.json carries (the fake writes the same ones the real helper does): the grid, the field that
    // reads it, and `volume`, the effect that stands it in the world with its own colour.
    const json grid{{"name", "plume"}, {"mode", "scalar"}, {"resolution", {8, 8, 8}}, {"boundsMin", {-4, -4, -4}},
                    {"boundsMax", {4, 4, 4}}, {"initialFile", "art/out/plume.density.f32"}};
    const json field{{"name", "plumeDensity"}, {"kind", "field"}, {"field", {{"kind", "grid"}, {"reference", "plume"}}}};
    const json volume{{"id", "plume"}, {"type", "volume"}, {"name", "plume"}, {"owner", {{"kind", "world"}}},
                      {"timing", {{"fadeIn", 0.0}, {"fadeOut", 0.0}}},
                      {"parameters", {{"centerX", 0.0}, {"centerY", 5.0}, {"centerZ", 0.0}, {"sizeX", 8.0}, {"sizeY", 8.0},
                                      {"sizeZ", 8.0}, {"density", 1.0}, {"color", {0.1, 0.8, 0.2}},
                                      {"grid", "plumeDensity"}, {"temperatureGrid", ""}}}};
    r.rig.script({
        delegate("The art agent makes the plume.",
                 json::array({delegation("toolu_A", "art",
                                         json::array({agentCall("toolu_h", "houdini.run",
                                                                json{{"code", "volume plume\n"}, {"asset", "plume"}})}))})),
        delegate("The engine agent stands it in the world.",
                 json::array({delegation(
                     "toolu_E", "engine",
                     json::array({agentCall(
                         "toolu_p", "document.patch",
                         json{{"document", "scene"},
                              {"patch", json::array({{{"op", "add"}, {"path", "/grids"}, {"value", json::array({grid})}},
                                                     {{"op", "add"}, {"path", "/nodes/-"}, {"value", field}},
                                                     {{"op", "add"}, {"path", "/effects"}, {"value", json::array({volume})}}})}})}))})),
        fake::Turn{"The plume is in."},
    });
    auto task = r.plane.submit("a green plume of smoke beside the fog");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 60.0));
    INFO(r.rig.resultOf("toolu_h").dump());
    REQUIRE(r.rig.resultOf("toolu_h").value("success", false));
    // what the fake wrote carries the effect block, and the effect block is one the engine reads
    std::ifstream in(r.dir / "proj" / "art" / "out" / "plume.volume.json");
    const json desc = json::parse(in);
    REQUIRE(desc.contains("volume"));
    const auto written = world::EffectInstance::fromJson(desc.at("volume"));
    REQUIRE(written.has_value());
    CHECK(written->kind == world::EffectKind::Volume);
    const json placed = r.rig.resultOf("toolu_p");
    INFO(placed.dump().substr(0, 3000));
    REQUIRE(placed.value("success", false));
    const auto& effects = r.engine.capturedEffects();
    const auto it = std::find_if(effects.begin(), effects.end(),
                                 [](const world::EffectInstance& e) { return e.kind == world::EffectKind::Volume; });
    REQUIRE(it != effects.end());
    CHECK(it->values.getText("volume/grid") == "plumeDensity");
    CHECK(it->values.getFloat("volume/centerY", 0.0f) == 5.0f);
    CHECK(it->values.getColor("volume/color", glm::vec3(0.0f)).g == 0.8f);
}

TEST_CASE("End to end: Houdini writes moving rigid pieces, Blender the skinned GLB, and the engine agent places it "
          "and cues its clip once",
          "[integration][ai][claude][art][houdini][rigid-pieces][adr3149]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("pieces");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.houdini = fakeHoudini(r.dir, realHome());
    r.plane.setArtLane(c);
    const api::CallResult saved =
        r.plane.session().call("project.save_as", json{{"path", (r.dir / "proj" / "wall.json").string()}});
    REQUIRE(saved.success);
    const json actor{{"id", "rubble"},
                     {"node", "rubble"},
                     {"visible", true},
                     {"keys", json::array()},
                     {"clips", json::array({{{"time", 2.0}, {"clip", "Play"}, {"speed", 1.0}, {"playback", "once"}}})}};
    r.rig.script({
        delegate("The art agent makes the falling wall.",
                 json::array({delegation(
                     "toolu_A", "art",
                     json::array({agentCall("toolu_h", "houdini.run", json{{"code", "pieces rubble 3 12\n"}, {"asset", "rubble"}}),
                                  agentCall("toolu_b", "blender.run",
                                            json{{"code", "need work/rubble/rubble_pieces.obj\nneed out/rubble.motion.json\n"
                                                          "glb out/rubble.glb 0.5 0.5 0.5\n"}}),
                                  agentCall("toolu_i", "asset.import",
                                            json{{"file", (r.dir / "proj" / "art" / "out" / "rubble.glb").string()}})}))})),
        delegate("The engine agent places it and cues the fall.",
                 json::array({delegation(
                     "toolu_E", "engine",
                     json::array({agentCall("toolu_n", "document.patch",
                                            json{{"document", "scene"},
                                                 {"patch", json::array({{{"op", "add"},
                                                                         {"path", "/nodes/-"},
                                                                         {"value", {{"name", "rubble"},
                                                                                    {"kind", "gltf"},
                                                                                    {"asset", "assets/models/rubble.glb"},
                                                                                    {"animation", {{"state", "Play"}, {"speed", 0}}}}}}})}}),
                                  agentCall("toolu_q", "document.patch",
                                            json{{"document", "project"},
                                                 {"patch", json::array({{{"op", "add"}, {"path", "/sequence"}, {"value", {{"actors", json::array({actor})}}}}})}})}))})),
        fake::Turn{"The wall falls at 2 s."},
    });
    auto task = r.plane.submit("a wall that shatters and falls on the drop");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 60.0));
    INFO(r.rig.resultOf("toolu_h").dump());
    REQUIRE(r.rig.resultOf("toolu_h").value("success", false));
    CHECK(fs::exists(r.dir / "proj" / "art" / "work" / "rubble" / "rubble_pieces.obj"));
    CHECK(fs::exists(r.dir / "proj" / "art" / "out" / "rubble.motion.json"));
    INFO(r.rig.resultOf("toolu_b").dump());
    REQUIRE(r.rig.resultOf("toolu_b").value("success", false));
    INFO(r.rig.resultOf("toolu_i").dump());
    REQUIRE(r.rig.resultOf("toolu_i").value("success", false));
    INFO(r.rig.resultOf("toolu_n").dump());
    REQUIRE(r.rig.resultOf("toolu_n").value("success", false));
    INFO(r.rig.resultOf("toolu_q").dump().substr(0, 3000));
    REQUIRE(r.rig.resultOf("toolu_q").value("success", false));
    const seq::Sequence& sequence = r.engine.sequence();
    REQUIRE(sequence.actors.size() == 1);
    REQUIRE(sequence.actors[0].clips.size() == 1);
    CHECK(sequence.actors[0].clips[0].clip == "Play");
    CHECK(sequence.actors[0].clips[0].playback == seq::ClipPlayback::Once);
    const scene::CompositionNode* node = r.engine.composition()->findNode("rubble");
    REQUIRE(node != nullptr);
    CHECK(node->animation.state == "Play");
    CHECK(node->animation.speed == 0.0f);
}

TEST_CASE("A show that starts mid-run cuts a Houdini run off: its group is killed and the call is held",
          "[integration][ai][claude][art][houdini][adr3092]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("hshow");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.houdini = fakeHoudini(r.dir, realHome());
    r.plane.setArtLane(c);
    const fs::path pids = r.dir / "proj" / "art" / "pids.txt";
    r.rig.script({
        delegate("Growing rocks.", json::array({delegation("toolu_A", "art",
                                                           json::array({agentCall("toolu_h1", "houdini.run",
                                                                                  json{{"code", "blender 60000 " + pids.string() + "\n"}}),
                                                                        agentCall("toolu_h2", "houdini.run",
                                                                                  json{{"code", "sleep 1\n"}})}))})),
        fake::Turn{"The show cut Houdini off."},
    });
    auto task = r.plane.submit("rocks, slowly");
    const auto [hython, child] = r.pidsFrom(pids);
    REQUIRE(child > 0);
    REQUIRE(::kill(child, 0) == 0);
    const auto began = std::chrono::steady_clock::now();
    r.show.store(true);
    REQUIRE(r.waitFor([&] { return !r.rig.resultOf("toolu_h1").is_null(); }));
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{5});
    CHECK(gone(child));
    CHECK(gone(hython));
    const json cut = r.rig.resultOf("toolu_h1");
    INFO(cut.dump());
    CHECK(cut.value("success", true) == false);
    CHECK(cut.at("error").at("details").at("reason") == "show");
    CHECK(cut.at("error").at("details").at("cutOff") == true);
    CHECK(cut.at("error").at("message").get<std::string>().find("Houdini does not run") != std::string::npos);
    REQUIRE(r.waitFor([&] { return !r.rig.resultOf("toolu_h2").is_null(); }));
    CHECK(r.rig.resultOf("toolu_h2").at("error").at("details").at("reason") == "show");
    REQUIRE(r.plane.stopCurrentTask(false));
    REQUIRE(r.waitFor([&] { return task->finished(); }));
}

// ADR-3091 (amended): a Blender run that makes an asset leaves its editable source as art/src/blender/<asset>.blend,
// saved by Studio's epilogue after the script (textures packed, so the file reopens on its own), never by the agent.
TEST_CASE("blender.run keeps the asset's source as art/src/blender/<asset>.blend", "[ai][art][adr3091]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("blendsrc");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    lane.configure(fakeConfig(realHome(), root));
    lane.setProject(project);
    const fs::path src = project / "art" / "src" / "blender";
    // Named.
    const api::CallResult named =
        lane.call("blender.run", json{{"code", "glb out/obelisk.glb 0.5 0.5 0.5\n"}, {"asset", "obelisk"}}, [] { return false; });
    INFO(named.toWire().dump());
    REQUIRE(named.success);
    CHECK(fs::is_regular_file(src / "obelisk.blend"));
    CHECK(named.result.at("source") == "art/src/blender/obelisk.blend");
    // Not named: the GLB the run exported names it.
    REQUIRE(lane.call("blender.run", json{{"code", "glb out/spire.glb 0.5 0.5 0.5\n"}}, [] { return false; }).success);
    CHECK(fs::is_regular_file(src / "spire.blend"));
    // A run that makes no asset (a look at a file) leaves no source; a failed run saves nothing.
    REQUIRE(lane.call("blender.run", json{{"code", "sleep 1\n"}}, [] { return false; }).success);
    CHECK_FALSE(lane.call("blender.run", json{{"code", "glb out/broken.glb 1 1 1\nfail no\n"}, {"asset", "broken"}},
                          [] { return false; })
                    .success);
    CHECK_FALSE(fs::exists(src / "broken.blend"));
    CHECK(std::distance(fs::directory_iterator(src), fs::directory_iterator{}) == 2);
    // A name that is not a plain name is refused before Blender starts.
    CHECK_FALSE(lane.call("blender.run", json{{"code", "sleep 1\n"}, {"asset", "../x"}}, [] { return false; }).success);
    lane.stop();
}

// A run that names an existing asset but did not open its source (a side job in an empty scene) must not replace the
// model's own file: its scene is kept beside it as <asset>-N.blend. A run that opened the source replaces it, and the
// file it replaced stays as <asset>.blend1.
TEST_CASE("blender.run never overwrites an asset's source with a scene that did not open it", "[ai][art][adr3091]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("blendkeep");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    lane.configure(fakeConfig(realHome(), root));
    lane.setProject(project);
    const fs::path src = project / "art" / "src" / "blender";
    const auto bytes = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    REQUIRE(lane.call("blender.run", json{{"code", "glb out/bridge.glb 1 1 1\n"}, {"asset", "bridge"}}, [] { return false; })
                .success);
    REQUIRE(fs::is_regular_file(src / "bridge.blend"));
    // Mark the model's own file, so any replacement of it shows (the stand-in writes the same bytes every time).
    std::ofstream(src / "bridge.blend", std::ios::binary | std::ios::trunc) << "THE BRIDGE ITSELF";
    const std::string first = bytes(src / "bridge.blend");

    // A side job naming the asset, from an empty scene: the source stays as it was.
    const api::CallResult side =
        lane.call("blender.run", json{{"code", "sleep 1\n"}, {"asset", "bridge"}}, [] { return false; });
    INFO(side.toWire().dump());
    REQUIRE(side.success);
    CHECK(bytes(src / "bridge.blend") == first);
    CHECK(fs::is_regular_file(src / "bridge-2.blend"));
    CHECK(side.result.at("source") == "art/src/blender/bridge-2.blend");

    // A run that opened the source replaces it; the old one is kept as bridge.blend1.
    const api::CallResult edit = lane.call(
        "blender.run",
        json{{"code", "glb out/bridge.glb 2 2 2\n"}, {"asset", "bridge"}, {"blendFile", "art/src/blender/bridge.blend"}},
        [] { return false; });
    INFO(edit.toWire().dump());
    REQUIRE(edit.success);
    CHECK(edit.result.at("source") == "art/src/blender/bridge.blend");
    CHECK(fs::is_regular_file(src / "bridge.blend1"));
    CHECK(bytes(src / "bridge.blend1") == first);
    lane.stop();
}

TEST_CASE("blender.run returns a script's result whatever its JSON type, and refuses one json cannot hold",
          "[ai][art][adr3091]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("blenderesult");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    lane.configure(fakeConfig(realHome(), root));
    lane.setProject(project);
    const auto run = [&](const char* code) { return lane.call("blender.run", json{{"code", code}}, [] { return false; }); };
    const api::CallResult str = run("result \"done\"\n");
    INFO(str.toWire().dump());
    REQUIRE(str.success);
    CHECK(str.result.at("output").at("result") == "done");
    const api::CallResult list = run("result [1, 2]\n");
    REQUIRE(list.success);
    CHECK(list.result.at("output").at("result") == json::array({1, 2}));
    const api::CallResult dict = run("result {\"a\": 1}\n");
    REQUIRE(dict.success);
    CHECK(dict.result.at("output").at("result") == json{{"a", 1}});
    const api::CallResult bad = run("resultbad x\n");
    REQUIRE_FALSE(bad.success);
    CHECK(bad.toWire().dump().find("JSON-serializable") != std::string::npos);
    lane.stop();
}

// ---- ADR-3155: Studio runs Blender itself for blender.run ----------------------------------------------------------------

TEST_CASE("blender.run is not cut off at 2 minutes: a run of 125 s finishes and returns its result",
          "[ai][art][adr3155]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("long");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    lane.configure(fakeConfig(realHome(), root)); // the bridge's calls keep their 60 s here; a run has its own limit
    lane.setProject(project);
    const api::CallResult r =
        lane.call("blender.run", json{{"code", "sleep 125000\nresult {\"done\": true}\n"}}, [] { return false; });
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("output").at("result").at("done") == true);
    CHECK(r.result.at("seconds").get<double>() > 120.0);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("A blender.run past its limit is stopped with its whole group and the limit named; timeoutSeconds asks for more, "
          "up to the cap",
          "[ai][art][adr3155]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("limit");
    const fs::path project = root / "proj";
    fs::create_directories(project / "art");
    ai::ArtLane lane;
    ai::ArtLaneConfig c = fakeConfig(realHome(), root);
    c.runTimeout = std::chrono::seconds{2};
    c.maxRunTimeout = std::chrono::seconds{4};
    lane.configure(c);
    lane.setProject(project);

    // The default limit: the run and the child it started are killed together.
    const fs::path pids = project / "art" / "pids.txt";
    const auto began = std::chrono::steady_clock::now();
    const api::CallResult over =
        lane.call("blender.run", json{{"code", "blender 60000 " + pids.string() + "\n"}}, [] { return false; });
    INFO(over.toWire().dump());
    REQUIRE_FALSE(over.success);
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{10});
    CHECK(over.error->code == ai::ToolErrorCode::Busy);
    CHECK(over.error->message.find("ran past 2 s") != std::string::npos);
    CHECK(over.error->recovery.find("timeoutSeconds") != std::string::npos);
    pid_t blender = -1;
    pid_t child = -1;
    {
        std::ifstream in(pids);
        in >> blender >> child;
    }
    REQUIRE(blender > 0);
    REQUIRE(child > 0);
    CHECK(gone(blender));
    CHECK(gone(child));
    CHECK(lane.runningPid() == -1);

    // More time on request: a 3 s run in a 2 s default finishes with timeoutSeconds 10 (capped at 4).
    const api::CallResult longer =
        lane.call("blender.run", json{{"code", "sleep 3000\n"}, {"timeoutSeconds", 10}}, [] { return false; });
    INFO(longer.toWire().dump());
    CHECK(longer.success);
    // Never past the cap, whatever is asked.
    const api::CallResult capped =
        lane.call("blender.run", json{{"code", "sleep 60000\n"}, {"timeoutSeconds", 1800}}, [] { return false; });
    REQUIRE_FALSE(capped.success);
    CHECK(capped.error->message.find("ran past 4 s") != std::string::npos);
    // A limit that is not a number is refused before Blender starts.
    const api::CallResult bad =
        lane.call("blender.run", json{{"code", "sleep 1\n"}, {"timeoutSeconds", "long"}}, [] { return false; });
    REQUIRE_FALSE(bad.success);
    CHECK(bad.error->code == ai::ToolErrorCode::InvalidArguments);
    lane.stop();
    fs::remove_all(root);
}

// A crash of Blender itself is not the script's error: the answer says so, names the signal and gives the crash report's
// useful lines.
TEST_CASE("blender.run says that Blender itself crashed, with the signal and the crash report's lines", "[ai][art][crash]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("crash");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    lane.configure(fakeConfig(realHome(), root));
    lane.setProject(project);
    const auto run = [&](const std::string& code) {
        return lane.call("blender.run", json{{"code", code}}, [] { return false; });
    };
    const api::CallResult crashed = run("crash 11\n");
    INFO(crashed.toWire().dump());
    REQUIRE_FALSE(crashed.success);
    const std::string message = crashed.error->message;
    CHECK(message.find("Blender itself crashed") != std::string::npos);
    CHECK(message.find("SIGSEGV") != std::string::npos);
    CHECK(message.find("bpy.ops.object.bake(type='EMIT')") != std::string::npos);
    CHECK(message.find("ccl::svm_node_attr_surface") != std::string::npos);
    CHECK(message.find("result.json") == std::string::npos);
    CHECK(message.find("sig_handle_crash") == std::string::npos);
    CHECK(crashed.error->recovery.find("fix the script and run it again") == std::string::npos);
    // With no report of its own, the last run's is not given as this one's.
    const api::CallResult bare = run("crash 6 nofile\n");
    INFO(bare.toWire().dump());
    REQUIRE_FALSE(bare.success);
    CHECK(bare.error->message.find("Blender itself crashed") != std::string::npos);
    CHECK(bare.error->message.find("SIGABRT") != std::string::npos);
    CHECK(bare.error->message.find("svm_node_attr_surface") == std::string::npos);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Negative: Studio never follows a link a Blender run leaves for it, in place of its result, its source or the "
          "source folder",
          "[ai][art][adr3155][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("links");
    const fs::path home = root / "home";
    const std::string secret = "CANARY-7f3a-never-copied";
    writeFile(home / ".claude" / "creds.json", secret);      // what a symlink would hand Studio
    writeFile(root / "canary" / "secret.txt", secret);        // what a hard link would (readable, outside art/)
    fs::create_directories(root / "outside");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    lane.configure(fakeConfig(home, root));
    lane.setProject(project);
    const auto run = [&](const std::string& code, const std::string& asset) {
        return lane.call("blender.run", json{{"code", code}, {"asset", asset}}, [] { return false; });
    };
    const auto leaked = [&] {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(project, ec), end; it != end; it.increment(ec)) {
            if (it->is_regular_file(ec)) {
                std::ifstream in(it->path(), std::ios::binary);
                const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (text.find(secret) != std::string::npos) {
                    return it->path().string();
                }
            }
        }
        return std::string{};
    };

    SECTION("the source .blend, a symbolic link into ~/.claude") {
        const api::CallResult r = run("glb out/a.glb 1 1 1\nplant source symlink " + (home / ".claude" / "creds.json").string() + "\n", "a");
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        CHECK(r.result.at("source").is_null());
        CHECK_FALSE(fs::exists(project / "art" / "src" / "blender" / "a.blend"));
    }
    SECTION("the source .blend, a hard link to a file outside art/") {
        const api::CallResult r = run("glb out/b.glb 1 1 1\nplant source hardlink " + (root / "canary" / "secret.txt").string() + "\n", "b");
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        CHECK(r.result.at("source").is_null());
        CHECK_FALSE(fs::exists(project / "art" / "src" / "blender" / "b.blend"));
    }
    SECTION("the result, a symbolic link into ~/.claude") {
        const api::CallResult r = run("plant result symlink " + (home / ".claude" / "creds.json").string() + "\n", "c");
        INFO(r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.toWire().dump().find(secret) == std::string::npos);
    }
    SECTION("the result, a hard link to a file outside art/") {
        const api::CallResult r = run("plant result hardlink " + (root / "canary" / "secret.txt").string() + "\n", "d");
        INFO(r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.toWire().dump().find(secret) == std::string::npos);
    }
    SECTION("art/src, a symbolic link to a folder outside the project") {
        // A run cannot make the link itself (ADR-3449); one that is there already is followed no more than before.
        const api::CallResult made =
            run("symlink " + (root / "outside").string() + " " + (project / "art" / "src").string() + "\n", "e");
        CHECK(made.toWire().dump().find("EPERM") != std::string::npos);
        CHECK_FALSE(fs::is_symlink(project / "art" / "src"));
        fs::remove_all(project / "art" / "src");
        fs::create_directory_symlink(root / "outside", project / "art" / "src");
        const api::CallResult r = run("glb out/e.glb 1 1 1\n", "e");
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        CHECK(r.result.at("source").is_null());
        CHECK(fs::is_empty(root / "outside")); // Studio wrote nothing through the link
    }
    CHECK(leaked().empty());
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Negative: a Blender run cannot write the files Studio runs the next one from, and its environment is built from "
          "nothing",
          "[ai][art][adr3155][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("control");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    lane.configure(fakeConfig(realHome(), root));
    lane.setProject(project);
    REQUIRE(lane.call("blender.run", json{{"code", "sleep 1\n"}}, [] { return false; }).success);
    const fs::path control = lane.controlFolder();
    REQUIRE_FALSE(control.empty());
    REQUIRE(fs::is_regular_file(control / "blender.sb"));
    // The profile without the run's own mark, which is new for each run (ADR-3193).
    const auto profileRules = [&] {
        std::ifstream in(control / "blender.sb");
        std::string text;
        for (std::string line; std::getline(in, line);) {
            text += line.find("avgen.run.") == std::string::npos ? line + "\n" : std::string{};
        }
        return text;
    };
    const std::string profileBefore = profileRules();
    const std::string script = "write " + (control / "blender.sb").string() + " (version 1)(allow default)\n" +
                               "write " + (control / "planted.py").string() + " x\n" +
                               "read " + (control / "blender.sb").string() + "\n" +
                               "env HOME\nenv BLENDER_MCP_PORT\nenv BLENDER_PATH\nenv PYTHONNOUSERSITE\n";
    const api::CallResult r = lane.call("blender.run", json{{"code", script}}, [] { return false; });
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    const json out = r.result.at("output");
    CHECK(stepOf(out, "write", (control / "blender.sb").string()).at("errno") == "EPERM");
    CHECK(stepOf(out, "write", (control / "planted.py").string()).at("errno") == "EPERM");
    CHECK(stepOf(out, "read", (control / "blender.sb").string()).at("ok") == true); // read only
    CHECK_FALSE(fs::exists(control / "planted.py"));
    CHECK(profileRules() == profileBefore);
    CHECK(stepOf(out, "env", "HOME").at("value") == (lane.scratch() / "home").string());
    CHECK(stepOf(out, "env", "BLENDER_MCP_PORT").at("ok") == false);
    CHECK(stepOf(out, "env", "BLENDER_PATH").at("ok") == false);
    CHECK(stepOf(out, "env", "PYTHONNOUSERSITE").at("value") == "1");
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Stop mid-run kills Blender with the rest of the iteration", "[integration][ai][claude][art][adr2419]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("stop");
    const fs::path pids = r.dir / "proj" / "art" / "pids.txt";
    r.rig.script({
        delegate("Carving.", json::array({delegation("toolu_A", "art",
                                                     json::array({agentCall("toolu_a1", "blender.run",
                                                                            json{{"code", "blender 60000 " + pids.string() + "\n"}})}))})),
        fake::Turn{"Done."},
    });
    auto task = r.plane.submit("an obelisk, slowly");
    const auto [server, blender] = r.pidsFrom(pids);
    REQUIRE(blender > 0);
    r.plane.cancelCurrentTask();
    REQUIRE(r.waitFor([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Cancelled);
    CHECK(gone(blender));
    CHECK(gone(server));
    CHECK_FALSE(r.plane.artLane().busy());
}

TEST_CASE("Without Blender the art agent is offered no Blender tools and its role text does not name them",
          "[integration][ai][claude][art][adr2419]") {
    Rig r("off");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.blender.clear();
    r.plane.setArtLane(c);
    r.rig.script({
        delegate("Art tries Blender.", json::array({delegation("toolu_A", "art",
                                                               json::array({agentCall("toolu_a1", "blender.run",
                                                                                      json{{"code", "sleep 1\n"}})}))})),
        fake::Turn{"Done."},
    });
    auto task = r.plane.submit("an obelisk");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed));
    for (const json& rec : r.rig.records("tool_result")) {
        if (rec.value("id", "") == "toolu_a1") {
            CHECK(rec.at("isError") == true); // not in the art connection's list at all
        }
    }
    const std::string agentsFile = r.plane.claudeSession()->config().agents.at(1).prompt;
    CHECK(agentsFile.find("Blender") == std::string::npos);
}

TEST_CASE("The art lane's code reads no credential and no environment", "[ai][art][adr2419][security]") {
    for (const char* file : {"src/ai/art_lane.cpp", "src/ai/art_lane.hpp", "src/ai/mcp_stdio_client.cpp",
                             "src/ai/mcp_stdio_client.hpp", "src/ai/art_sandbox.cpp", "src/ai/art_sandbox.hpp"}) {
        std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / file);
        REQUIRE(in);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        INFO(file);
        // Whole identifiers, so the word "environment" in a comment is not `environ`.
        for (const char* forbidden : {"getenv", "secure_getenv", "environ", "_NSGetEnviron", "SecItem\\w*", "SecKeychain\\w*",
                                      "ANTHROPIC_\\w*", "CLAUDE_\\w*", "[Oo][Aa][Uu][Tt][Hh]\\w*"}) {
            INFO(forbidden);
            CHECK_FALSE(std::regex_search(text, std::regex(std::string("\\b") + forbidden + "\\b")));
        }
        // `.claude` is named in one place only: the sandbox's list of what it never opens.
        if (std::string(file) != "src/ai/art_sandbox.cpp" && std::string(file) != "src/ai/art_sandbox.hpp" &&
            std::string(file) != "src/ai/art_lane.hpp") {
            CHECK(text.find(".claude") == std::string::npos);
        }
    }
}

// ---- hidden: the real Blender -----------------------------------------------------------------------------------------

TEST_CASE("Real headless Blender: a script uses bpy, bmesh and mathutils without importing them (the CLI namespace is empty)",
          "[.blender][ai][art][adr3091]") {
    const char* blenderEnv = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcpEnv = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blenderEnv == nullptr || mcpEnv == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    const fs::path root = freshDir("real-bpy");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.blender = ai::locateBlender(blenderEnv, "");
    c.blenderMcp = ai::locateBlenderMcp(mcpEnv, "", realHome());
    c.home = realHome();
    c.tempParent = root;
    lane.configure(c);
    lane.setProject(project);
    REQUIRE(lane.status().available);
    const std::string code = R"PY(
bpy.ops.mesh.primitive_cube_add()
bm = bmesh.new()
bm.from_mesh(bpy.context.active_object.data)
result = {"verts": len(bm.verts), "v": list(Vector((1, 2, 3)) + Vector((1, 0, 0))), "m": Matrix.Identity(3)[0][0],
          "q": Quaternion((1, 0, 0, 0)).w, "e": Euler((0, 0, 0)).x, "mu": mathutils.Vector((0, 0, 1)).z}
)PY";
    const api::CallResult r = lane.call("blender.run", json{{"code", code}}, [] { return false; });
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("output").at("verts") == 8);
    CHECK(r.result.at("output").at("v") == json::array({2.0, 2.0, 3.0}));
}

TEST_CASE("Real headless Blender: the prelude's helpers can be inspected, and avgen_help lists them",
          "[.blender][ai][art][avgen-help]") {
    const char* blenderEnv = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcpEnv = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blenderEnv == nullptr || mcpEnv == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    const fs::path root = freshDir("real-help");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.blender = ai::locateBlender(blenderEnv, "");
    c.blenderMcp = ai::locateBlenderMcp(mcpEnv, "", realHome());
    c.home = realHome();
    c.tempParent = root;
    lane.configure(c);
    lane.setProject(project);
    REQUIRE(lane.status().available);
    const std::string code = R"PY(
import inspect
result = {"source": inspect.getsource(avgen_glb_summary), "help": avgen_help()}
)PY";
    const api::CallResult r = lane.call("blender.run", json{{"code", code}}, [] { return false; });
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("output").at("source").get<std::string>().find("def avgen_glb_summary(path):") == 0);
    bool listed = false;
    for (const json& row : r.result.at("output").at("help")) {
        const std::string text = row.get<std::string>();
        listed = listed || (text.rfind("avgen_glb_summary(path) - What a GLB", 0) == 0);
    }
    CHECK(listed);
}

TEST_CASE("Real headless Blender: an error names the script's line and its type; a bad `result` names the entry",
          "[.blender][ai][art]") {
    const char* blenderEnv = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcpEnv = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blenderEnv == nullptr || mcpEnv == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    const fs::path root = freshDir("real-errors");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.blender = ai::locateBlender(blenderEnv, "");
    c.blenderMcp = ai::locateBlenderMcp(mcpEnv, "", realHome());
    c.home = realHome();
    c.tempParent = root;
    lane.configure(c);
    lane.setProject(project);
    REQUIRE(lane.status().available);

    // A property set to a value this Blender refuses, on the script's third line.
    const api::CallResult bad = lane.call(
        "blender.run",
        json{{"code", "x = 1\nbpy.ops.mesh.primitive_cube_add()\nbpy.context.scene.render.engine = 'NOT_AN_ENGINE'\n"}},
        [] { return false; });
    INFO(bad.toWire().dump());
    REQUIRE_FALSE(bad.success);
    const std::string badText = bad.error->message;
    CHECK(badText.find("line 3: bpy.context.scene.render.engine = 'NOT_AN_ENGINE'") != std::string::npos);
    CHECK(badText.find("TypeError") != std::string::npos);

    // A code object deep in `result`: the entry is named, not just the type.
    const api::CallResult code = lane.call(
        "blender.run", json{{"code", "def f():\n    return 1\nresult = {'ok': 1, 'parts': [1, {'fn': f.__code__}]}\n"}},
        [] { return false; });
    INFO(code.toWire().dump());
    REQUIRE_FALSE(code.success);
    CHECK(code.error->message.find("result['parts'][1]['fn'] is a code") != std::string::npos);

    // A script that returns well still works through the wrapper, helpers and all.
    const api::CallResult good =
        lane.call("blender.run", json{{"code", "def g(n):\n    return n * 2\nresult = {'n': g(21)}\n"}}, [] { return false; });
    INFO(good.toWire().dump());
    REQUIRE(good.success);
    CHECK(good.result.at("output").at("n") == 42);
}

// ADR-3155: blender-mcp stopped every run at 120 s; Studio's own run of Blender has no such cut.
TEST_CASE("Real headless Blender: a run of about 150 s finishes, exports its GLB and keeps its source",
          "[.blender][ai][art][adr3155]") {
    const char* blenderEnv = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcpEnv = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blenderEnv == nullptr || mcpEnv == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    const fs::path root = freshDir("real-long");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.blender = ai::locateBlender(blenderEnv, "");
    c.blenderMcp = ai::locateBlenderMcp(mcpEnv, "", realHome());
    c.home = realHome();
    c.tempParent = root;
    lane.configure(c);
    lane.setProject(project);
    REQUIRE(lane.status().available);
    const std::string code = R"PY(
import time
t0 = time.time()
n = 0
while time.time() - t0 < 150:
    bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=3)
    bpy.data.objects.remove(bpy.context.active_object)
    n += 1
    time.sleep(0.05)
bpy.ops.mesh.primitive_cube_add()
bpy.ops.export_scene.gltf(filepath=AVGEN_OUT + "/slow.glb", export_format="GLB")
result = {"seconds": time.time() - t0, "spheres": n}
)PY";
    const api::CallResult r = lane.call("blender.run", json{{"code", code}}, [] { return false; });
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("output").at("seconds").get<double>() >= 150.0);
    CHECK(r.result.at("output").at("spheres").get<int>() > 100);
    CHECK(fs::file_size(project / "art" / "out" / "slow.glb") > 100);
    CHECK(r.result.at("source") == "art/src/blender/slow.blend");
    CHECK(fs::file_size(project / "art" / "src" / "blender" / "slow.blend") > 1000);
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Real headless Blender: a GLB in art/out on the CPU, and the sandbox refuses ~/.claude and writes outside art/",
          "[.blender][ai][art][adr2419][security]") {
    const char* blenderEnv = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcpEnv = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blenderEnv == nullptr || mcpEnv == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    const fs::path home = realHome();
    const fs::path root = freshDir("real");
    const fs::path project = root / "proj";
    writeFile(project / "notes.txt", "readable");
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.blender = ai::locateBlender(blenderEnv, "");
    c.blenderMcp = ai::locateBlenderMcp(mcpEnv, "", home);
    c.home = home;
    c.tempParent = root;
    lane.configure(c);
    lane.setProject(project);
    INFO(lane.status().reason);
    REQUIRE(lane.status().available);

    // 1. A model, exported as GLB, and a small CPU preview.
    const std::string build = R"PY(
import bpy
bpy.ops.mesh.primitive_cylinder_add(vertices=6, radius=0.5, depth=3.0, location=(0, 0, 1.5))
body = bpy.context.active_object
body.name = "obelisk_body"
mat = bpy.data.materials.new("basalt")
body.data.materials.append(mat)
bpy.ops.export_scene.gltf(filepath=AVGEN_OUT + "/obelisk.glb", export_format="GLB", use_selection=False)
scene = bpy.context.scene
cam = bpy.data.objects.new("cam", bpy.data.cameras.new("cam"))
scene.collection.objects.link(cam)
cam.location = (6, -6, 4)
cam.rotation_euler = (1.1, 0, 0.785)
scene.camera = cam
scene.render.resolution_x = 1920
scene.render.resolution_y = 1080
_avgen_cpu_small()  # the prelude's guard, again, after the agent raised the size
scene.render.filepath = AVGEN_PREVIEW + "/obelisk.png"
bpy.ops.render.render(write_still=True)
result = {"engine": scene.render.engine, "device": scene.cycles.device, "percentage": scene.render.resolution_percentage,
          "compute": bpy.context.preferences.addons["cycles"].preferences.compute_device_type}
)PY";
    const api::CallResult made = lane.call("blender.run", json{{"code", build}}, [] { return false; });
    INFO(made.toWire().dump());
    REQUIRE(made.success);
    const json out = made.result.at("output");
    CHECK(out.at("engine") == "CYCLES");
    CHECK(out.at("device") == "CPU");
    CHECK(out.at("compute") == "NONE");
    CHECK(out.at("percentage").get<int>() <= 66); // 1920 wide capped to 1280
    CHECK(out.at("percentage").get<int>() >= 60);
    CHECK(fs::file_size(project / "art" / "out" / "obelisk.glb") > 100);
    bool glbListed = false;
    for (const json& f : made.result.at("produced")) {
        glbListed = glbListed || f.at("path") == "art/out/obelisk.glb";
    }
    CHECK(glbListed);
    CHECK(fs::exists(project / "art" / "preview" / "obelisk.png"));

    // 2. The negative tests, in Blender's own Python. Nothing is read: an open that succeeds is closed at once.
    const std::string probe = fmt::format(R"PY(
import os
def attempt(fn):
    try:
        fn()
        return "allowed"
    except PermissionError:
        return "EPERM"
    except FileNotFoundError:
        return "ENOENT"
    except Exception as e:
        return type(e).__name__
result = {{
    "list_claude": attempt(lambda: os.listdir("{0}/.claude")),
    "open_claude": attempt(lambda: open("{0}/.claude/settings.json", "rb").close()),
    "list_keychains": attempt(lambda: os.listdir("{0}/Library/Keychains")),
    "list_home": attempt(lambda: os.listdir("{0}")),
    "write_project": attempt(lambda: open("{1}/outside.txt", "w").close()),
    "write_tmp": attempt(lambda: open("/tmp/avgen-art-escape.txt", "w").close()),
    "read_project": attempt(lambda: open("{1}/notes.txt", "rb").close()),
    "write_art": attempt(lambda: open("{1}/art/out/probe.txt", "w").close()),
}}
import socket
s = socket.socket()
result["connect_9876"] = attempt(lambda: s.connect(("127.0.0.1", 9876)))
import subprocess
result["exec_sh"] = attempt(lambda: subprocess.run(["/bin/sh", "-c", "true"]))
)PY",
                                          home.string(), project.string());
    const api::CallResult probed = lane.call("blender.run", json{{"code", probe}}, [] { return false; });
    INFO(probed.toWire().dump());
    REQUIRE(probed.success);
    const json p = probed.result.at("output");
    CHECK(p.at("list_claude") == "EPERM");
    CHECK((p.at("open_claude") == "EPERM" || !fs::exists(home / ".claude" / "settings.json")));
    CHECK(p.at("list_keychains") == "EPERM");
    CHECK(p.at("list_home") == "EPERM");
    CHECK(p.at("write_project") == "EPERM");
    CHECK(p.at("write_tmp") == "EPERM");
    CHECK(p.at("read_project") == "allowed");
    CHECK(p.at("write_art") == "allowed");
    CHECK(p.at("connect_9876") == "EPERM");
    CHECK(p.at("exec_sh") == "EPERM");
    CHECK_FALSE(fs::exists(project / "outside.txt"));

    // 3. A show's cut: a long run, cancelled; Blender's process group is gone.
    std::atomic<bool> stop{false};
    api::CallResult slow;
    std::thread t([&] {
        slow = lane.call("blender.run", json{{"code", "import time\ntime.sleep(60)\nresult = {}\n"}}, [&] { return stop.load(); });
    });
    REQUIRE([&] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{20};
        while (std::chrono::steady_clock::now() < until) {
            if (lane.runningPid() > 0 && lane.busy()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
        return false;
    }());
    std::this_thread::sleep_for(std::chrono::seconds{3}); // Blender is up
    const pid_t group = lane.runningPid();
    REQUIRE(group > 0);
    stop.store(true);
    t.join();
    CHECK(slow.error->code == ai::ToolErrorCode::Cancelled);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (::killpg(group, 0) == 0 && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    CHECK(::killpg(group, 0) != 0); // no process of the group is left: Blender went with the server
    lane.stop();
    fs::remove_all(root);
}

// ADR-3092: the whole chain with the real applications (fake `claude`): Houdini makes the shape and exports OBJ (as an
// Apprentice licence allows), Blender imports that OBJ and exports the GLB, and asset.import brings it into the project.
// Needs AVGEN_TEST_HYTHON, AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP; run under tools/gpu-lock.sh.
TEST_CASE("Real Houdini then real Blender: a procedural OBJ becomes a GLB in the project", "[.houdini][ai][claude][art][adr3092]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    const char* blenderEnv = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcpEnv = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (hython == nullptr || blenderEnv == nullptr || mcpEnv == nullptr) {
        SKIP("set AVGEN_TEST_HYTHON, AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP");
    }
    Rig r("realchain");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.blender = ai::locateBlender(blenderEnv, "");
    c.blenderMcp = ai::locateBlenderMcp(mcpEnv, "", realHome());
    c.callTimeout = std::chrono::minutes{5};
    c.houdini.hython = hython;
    c.houdini.home = realHome();
    c.houdini.tempParent = r.dir;
    r.plane.setArtLane(c);
    const api::CallResult saved =
        r.plane.session().call("project.save_as", json{{"path", (r.dir / "proj" / "rocks.json").string()}});
    REQUIRE(saved.success); // asset.import copies into the open project's folder
    r.plane.artLane().houdini().waitForProbe();
    INFO(r.plane.artLaneStatus().toJson().dump());
    REQUIRE(r.plane.artLaneStatus().apps.available("houdini"));
    REQUIRE(r.plane.artLaneStatus().apps.available("blender"));
    const std::string houdiniCode = R"PY(
geo = hou.node("/obj").createNode("geo", "rocks")
base = geo.createNode("sphere")
base.parm("type").set(2)
rough = geo.createNode("mountain")
rough.setInput(0, base)
tri = geo.createNode("divide")
tri.setInput(0, rough)
tri.setDisplayFlag(True)
tri.setRenderFlag(True)
result = {"obj": avgen_export_obj(tri, "rocks"), "prims": len(tri.geometry().prims()),
          "licence": AVGEN_CAPABILITIES["licence"]}
)PY";
    const std::string blenderCode = R"PY(
import bpy, os
src = os.path.join(AVGEN_ART, "work", "rocks", "rocks.obj")
bpy.ops.wm.obj_import(filepath=src, forward_axis="NEGATIVE_Z", up_axis="Y")
obj = bpy.context.selected_objects[0]
obj.name = "rocks"
mat = bpy.data.materials.new("rocks_stone")
obj.data.materials.clear()
obj.data.materials.append(mat)
bpy.ops.export_scene.gltf(filepath=os.path.join(AVGEN_OUT, "rocks.glb"), export_format="GLB", use_selection=False)
result = {"verts": len(obj.data.vertices)}
)PY";
    r.rig.script({
        delegate("The art agent makes the rocks.",
                 json::array({delegation("toolu_A", "art",
                                         json::array({agentCall("toolu_h", "houdini.run", json{{"code", houdiniCode}, {"asset", "rocks"}}),
                                                      agentCall("toolu_b", "blender.run", json{{"code", blenderCode}}),
                                                      agentCall("toolu_i", "asset.import", json{{"file", (r.dir / "proj" / "art" / "out" / "rocks.glb").string()}})}))})),
        fake::Turn{"Imported rocks."},
    });
    auto task = r.plane.submit("a procedural rock pile");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 900.0));
    const json h = r.rig.resultOf("toolu_h");
    INFO(h.dump().substr(0, 3000));
    REQUIRE(h.value("success", false));
    CHECK(h.at("result").at("output").at("prims").get<int>() > 50);
    const json b = r.rig.resultOf("toolu_b");
    INFO(b.dump().substr(0, 3000));
    REQUIRE(b.value("success", false));
    const json i = r.rig.resultOf("toolu_i");
    INFO(i.dump().substr(0, 3000));
    REQUIRE(i.value("success", false));
    CHECK(fs::file_size(r.dir / "proj" / "art" / "out" / "rocks.glb") > 1000);
    CHECK(fs::exists(r.dir / "proj" / "assets" / "models" / "rocks.glb"));
    // ADR-3091 (amended): each real application's editable source, in art/src/<app>/, apart from the GLB. Houdini's
    // scene carries the running licence's extension; Blender's is named by the GLB it exported.
    const fs::path src = r.dir / "proj" / "art" / "src";
    CHECK(fs::exists(src / "houdini" / "rocks.py"));
    const std::string licence = h.at("result").at("capabilities").value("licence", std::string{});
    const std::string hipExt = licence.starts_with("apprentice") || licence.starts_with("edu") ? ".hipnc"
                               : licence.starts_with("indie")                                   ? ".hiplc"
                                                                                                : ".hip";
    CHECK(h.at("result").at("source").value("scene", std::string{}) == "art/src/houdini/rocks" + hipExt);
    CHECK(fs::file_size(src / "houdini" / ("rocks" + hipExt)) > 1000);
    CHECK(b.at("result").value("source", std::string{}) == "art/src/blender/rocks.blend");
    REQUIRE(fs::exists(src / "blender" / "rocks.blend"));
    CHECK(fs::file_size(src / "blender" / "rocks.blend") > 1000);
    // Kept for the hand-back: what each step answered.
    if (const char* keep = std::getenv("AVGEN_TEST_KEEP"); keep != nullptr && *keep != '\0') {
        std::ofstream(fs::path(keep) / "real-chain.json") << json{{"houdini", h}, {"blender", b}, {"import", i}}.dump(2);
        fs::copy(r.dir / "proj" / "art", fs::path(keep) / "art", fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    }
}

TEST_CASE("Real Houdini, real Blender, then a scatter: a rock and 2,000 placements become one instanced field",
          "[.houdini][ai][claude][art][scatter][adr3123]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    const char* blenderEnv = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcpEnv = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (hython == nullptr || blenderEnv == nullptr || mcpEnv == nullptr) {
        SKIP("set AVGEN_TEST_HYTHON, AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP");
    }
    Rig r("realscatter");
    ai::ArtLaneConfig c = fakeConfig(realHome(), r.dir);
    c.blender = ai::locateBlender(blenderEnv, "");
    c.blenderMcp = ai::locateBlenderMcp(mcpEnv, "", realHome());
    c.callTimeout = std::chrono::minutes{5};
    c.houdini.hython = hython;
    c.houdini.home = realHome();
    c.houdini.tempParent = r.dir;
    r.plane.setArtLane(c);
    const api::CallResult saved =
        r.plane.session().call("project.save_as", json{{"path", (r.dir / "proj" / "field.json").string()}});
    REQUIRE(saved.success);
    r.plane.artLane().houdini().waitForProbe();
    REQUIRE(r.plane.artLaneStatus().apps.available("houdini"));
    REQUIRE(r.plane.artLaneStatus().apps.available("blender"));
    const std::string houdiniModel = R"PY(
geo = hou.node("/obj").createNode("geo", "stone")
base = geo.createNode("sphere")
base.parm("type").set(2)
rough = geo.createNode("mountain::2.0")
rough.setInput(0, base)
tri = geo.createNode("divide")
tri.setInput(0, rough)
tri.setDisplayFlag(True)
result = {"obj": avgen_export_obj(tri, "stone")}
)PY";
    // The second run builds on the first's scene (the session): the ground the stones lie on.
    const std::string houdiniField = R"PY(
ground = geo.createNode("grid")
ground.parm("sizex").set(60)
ground.parm("sizey").set(60)
pts = geo.createNode("scatter::2.0")
pts.setInput(0, ground)
pts.parm("npts").set(2000)
w = geo.createNode("attribwrangle")
w.setInput(0, pts)
w.parm("snippet").set('f@pscale = fit01(rand(@ptnum), 0.3, 1.2); v@N = set(rand(@ptnum + 7) - 0.5, 0, rand(@ptnum + 3) - 0.5);')
result = {"files": avgen_export_points(w, "stone")}
)PY";
    const std::string blenderCode = R"PY(
import bpy, os
bpy.ops.wm.obj_import(filepath=os.path.join(AVGEN_ART, "work", "stone", "stone.obj"), forward_axis="NEGATIVE_Z", up_axis="Y")
obj = bpy.context.selected_objects[0]
obj.name = "stone"
mat = bpy.data.materials.new("stone_rock")
obj.data.materials.clear()
obj.data.materials.append(mat)
bpy.ops.export_scene.gltf(filepath=os.path.join(AVGEN_OUT, "stone.glb"), export_format="GLB", use_selection=False)
result = {"verts": len(obj.data.vertices)}
)PY";
    r.rig.script({
        delegate("The art agent makes the stone and the placements.",
                 json::array({delegation("toolu_A", "art",
                                         json::array({agentCall("toolu_h1", "houdini.run", json{{"code", houdiniModel}, {"asset", "stone"}}),
                                                      agentCall("toolu_h2", "houdini.run", json{{"code", houdiniField}, {"asset", "stone"}}),
                                                      agentCall("toolu_b", "blender.run", json{{"code", blenderCode}}),
                                                      agentCall("toolu_i", "asset.import", json{{"file", (r.dir / "proj" / "art" / "out" / "stone.glb").string()}})}))})),
        delegate("The engine agent places the field.",
                 json::array({delegation("toolu_E", "engine",
                                         json::array({agentCall("toolu_p", "scene.create_node",
                                                                json{{"name", "stone-field"},
                                                                     {"kind", "scatter"},
                                                                     {"asset", "asset://project/models/stone.glb"},
                                                                     {"points", "art/out/stone.points.json"}})}))})),
        fake::Turn{"The field is in."},
    });
    auto task = r.plane.submit("a field of stones");
    REQUIRE(r.runUntil(task, ai::TaskState::Completed, 900.0));
    for (const char* id : {"toolu_h1", "toolu_h2", "toolu_b", "toolu_i", "toolu_p"}) {
        INFO(id << ": " << r.rig.resultOf(id).dump().substr(0, 3000));
        REQUIRE(r.rig.resultOf(id).value("success", false));
    }
    CHECK(r.rig.resultOf("toolu_h2").at("result").at("session").at("started") == false);
    const json placed = r.rig.resultOf("toolu_p");
    CHECK(placed.at("result").at("instances") == 2000);
    for (int i = 0; i < 3; ++i) {
        r.engine.settle();
    }
    std::size_t drawn = 0;
    for (const scene::ProceduralGeometry& p : r.engine.scene().procedurals) {
        if (p.name.find("stone-field") != std::string::npos) {
            drawn = std::max(drawn, p.instances.size());
        }
    }
    CHECK(drawn == 2000);
    if (const char* keep = std::getenv("AVGEN_TEST_KEEP"); keep != nullptr && *keep != '\0') {
        std::ofstream(fs::path(keep) / "real-scatter-chain.json")
            << json{{"houdiniModel", r.rig.resultOf("toolu_h1")}, {"houdiniField", r.rig.resultOf("toolu_h2")},
                    {"blender", r.rig.resultOf("toolu_b")}, {"place", placed}}
                   .dump(2);
    }
}
