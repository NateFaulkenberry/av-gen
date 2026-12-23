// ADR-3193, ADR-3194: what a run of the art lanes leaves behind.
//
//   - STOPPING. A script can start a process that leaves the run's process group (`setsid`, a double fork), or one whose
//     pid never stays the same. A cancel, a time-out, a show and the run's own end stop it all the same, and nothing else:
//     not a process started outside the run, not another run's. Each case is run against the stand-in Blender and hython
//     under the lane's real sandbox. (The Designer, Painter and Sampler cases are in their lanes' own files.)
//   - STARTING. A script cannot start anything outside its sandbox through Launch Services.
//   - READING. Studio follows no link a Houdini run leaves in place of its result, its scene, its next job's folder or the
//     sandbox profile, and never waits on a pipe left there. (Blender's are in test_art_lane.cpp.)

#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/houdini_lane.hpp"
#include "ai/mcp_stdio_client.hpp"
#include "ai/run_files.hpp"
#include "ai/run_processes.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_runs_" + name + "_" + std::to_string(::getpid()));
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
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool waitFor(const std::function<bool()>& ok, double seconds = 20.0) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (!ok()) {
        if (std::chrono::steady_clock::now() > until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return true;
}

bool alive(pid_t pid) { return pid > 0 && ::kill(pid, 0) == 0; }

pid_t pidIn(const fs::path& file) {
    pid_t pid = -1;
    std::ifstream(file) >> pid;
    return pid;
}

ai::ArtLaneConfig blenderConfig(const fs::path& root) {
    ai::ArtLaneConfig c;
    c.blender = AVGEN_FAKE_BLENDER_MCP;
    c.blenderMcp = AVGEN_FAKE_BLENDER_MCP;
    c.home = root / "home";
    c.tempParent = root / "tmp";
    fs::create_directories(c.home);
    fs::create_directories(c.tempParent);
    c.callTimeout = std::chrono::seconds{60};
    return c;
}

ai::HoudiniConfig houdiniConfig(const fs::path& root) {
    ai::HoudiniConfig c;
    fs::create_directories(root / "houdini" / "bin");
    fs::copy_file(AVGEN_FAKE_HYTHON, root / "houdini" / "bin" / "hython", fs::copy_options::overwrite_existing);
    writeFile(root / "houdini" / "bin" / "fake-licence", "apprentice\n");
    c.hython = root / "houdini" / "bin" / "hython";
    c.home = root / "home";
    c.tempParent = root / "tmp";
    fs::create_directories(c.home);
    fs::create_directories(c.tempParent);
    c.callTimeout = std::chrono::seconds{30};
    c.probeLicence = false;
    return c;
}

// A process of the person's: the same user, outside every run.
struct Bystander {
    pid_t pid = -1;
    Bystander() {
        char path[] = "/bin/sleep";
        char seconds[] = "120";
        char* argv[] = {path, seconds, nullptr};
        REQUIRE(::posix_spawn(&pid, path, nullptr, nullptr, argv, environ) == 0);
    }
    ~Bystander() {
        ::kill(pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
    }
};

// Whatever a failed case left behind goes with the case. Only pids the stand-ins reported.
struct KillAtEnd {
    std::vector<fs::path> files;
    ~KillAtEnd() {
        for (const fs::path& f : files) {
            if (const pid_t p = pidIn(f); p > 1) {
                ::kill(p, SIGKILL);
            }
        }
    }
};

struct Call {
    std::atomic<bool> cut{false};
    api::CallResult result;
    std::thread thread;
    template <class F>
    explicit Call(F f) : thread([this, f] { result = f([this] { return cut.load(); }); }) {}
    void join() {
        if (thread.joinable()) {
            thread.join();
        }
    }
    ~Call() {
        cut.store(true);
        join();
    }
};

// A bundle a script could write into art/, with no window and no Dock icon: it only says that it ran.
void writeProbeApp(const fs::path& app, const fs::path& ran) {
    writeFile(app / "Contents" / "Info.plist",
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>CFBundleIdentifier</key>"
              "<string>org.example.avgen-probe</string><key>CFBundleExecutable</key><string>probe</string>"
              "<key>CFBundlePackageType</key><string>APPL</string><key>LSBackgroundOnly</key><true/></dict></plist>\n");
    writeFile(app / "Contents" / "MacOS" / "probe", "#!/bin/sh\necho ran > '" + ran.string() + "'\n");
    fs::permissions(app / "Contents" / "MacOS" / "probe", fs::perms::owner_all);
}

} // namespace

TEST_CASE("A cancelled Blender run leaves nothing running: a process that left its group is stopped too, another run's and "
          "the person's are not",
          "[ai][art][adr3193][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    for (const char* how : {"setsid", "double", "hop"}) {
        DYNAMIC_SECTION(how) {
            const fs::path root = freshDir(std::string("blender_") + how);
            const fs::path mine = root / "one" / "proj" / "art" / "escaped.pid";
            const fs::path others = root / "two" / "proj" / "art" / "escaped.pid";
            const KillAtEnd cleanup{{mine, others}};
            fs::create_directories(mine.parent_path());
            fs::create_directories(others.parent_path());
            const Bystander person;
            ai::ArtLane one;
            one.configure(blenderConfig(root / "one"));
            one.setProject(root / "one" / "proj");
            ai::ArtLane two;
            two.configure(blenderConfig(root / "two"));
            two.setProject(root / "two" / "proj");
            Call second([&](const std::function<bool()>& cut) {
                return two.call("blender.run", json{{"code", "detach setsid " + others.string() + "\nsleep 60000\n"}}, cut);
            });
            REQUIRE(waitFor([&] { return fs::exists(others); }));
            Call first([&](const std::function<bool()>& cut) {
                return one.call("blender.run", json{{"code", fmt::format("detach {} {}\nsleep 60000\n", how, mine.string())}}, cut);
            });
            REQUIRE(waitFor([&] { return fs::exists(mine); }));
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            const auto began = std::chrono::steady_clock::now();
            first.cut.store(true);
            first.join();
            CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{5});
            CHECK_FALSE(first.result.success);
            CHECK(first.result.error->code == ai::ToolErrorCode::Cancelled);
            if (std::string(how) == "hop") {
                // Its pid changes: what is left is whatever still runs from the stand-in with the first run's folder.
                CHECK(std::system(fmt::format("pgrep -f '{}/one/tmp/[a]vgen-artctl' >/dev/null", root.string()).c_str()) != 0);
            } else {
                CHECK(waitFor([&] { return !alive(pidIn(mine)); }, 2.0));
            }
            CHECK(alive(person.pid));
            CHECK(alive(pidIn(others)));
            second.cut.store(true);
            second.join();
            CHECK(waitFor([&] { return !alive(pidIn(others)); }, 2.0));
            CHECK(alive(person.pid));
            one.stop();
            two.stop();
            fs::remove_all(root);
        }
    }
}

TEST_CASE("A Blender run past its limit, one cut off from another thread and one that ends by itself leave no process that "
          "left its group",
          "[ai][art][adr3193][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("blender_ends");
    const fs::path pid = root / "proj" / "art" / "escaped.pid";
    const KillAtEnd cleanup{{pid}};
    fs::create_directories(pid.parent_path());
    ai::ArtLaneConfig c = blenderConfig(root);
    ai::ArtLane lane;
    SECTION("the limit") {
        c.runTimeout = std::chrono::seconds{2};
        lane.configure(c);
        lane.setProject(root / "proj");
        const api::CallResult r = lane.call("blender.run", json{{"code", "detach double " + pid.string() + "\nsleep 60000\n"}},
                                            [] { return false; });
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
    }
    SECTION("a show or a shutdown, from another thread") {
        lane.configure(c);
        lane.setProject(root / "proj");
        Call call([&](const std::function<bool()>& cut) {
            return lane.call("blender.run", json{{"code", "detach double " + pid.string() + "\nsleep 60000\n"}}, cut);
        });
        REQUIRE(waitFor([&] { return fs::exists(pid); }));
        const auto began = std::chrono::steady_clock::now();
        CHECK(lane.cancelRunning());
        // The caller is the main thread as a show starts: it does not wait long.
        CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{1});
        call.join();
        CHECK(call.result.error->code == ai::ToolErrorCode::Cancelled);
    }
    SECTION("its own end") {
        lane.configure(c);
        lane.setProject(root / "proj");
        REQUIRE(lane.call("blender.run", json{{"code", "detach double " + pid.string() + "\n"}}, [] { return false; }).success);
    }
    REQUIRE(pidIn(pid) > 0);
    CHECK(waitFor([&] { return !alive(pidIn(pid)); }, 2.0));
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Houdini leaves no process that left its group: not after a cancel, a time-out, its session's end, or a call that "
          "ends while the session goes on",
          "[ai][art][houdini][adr3193][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("houdini");
    const fs::path project = root / "home" / "proj";
    const fs::path pid = project / "art" / "escaped.pid";
    const KillAtEnd cleanup{{pid}};
    fs::create_directories(pid.parent_path());
    ai::HoudiniLane lane;
    ai::HoudiniConfig c = houdiniConfig(root);
    const Bystander person;
    const std::string slow = "detach double " + pid.string() + "\nsleep 60000\n";
    SECTION("a cancel") {
        lane.configure(c);
        Call call([&](const std::function<bool()>& cut) { return lane.call("houdini.run", json{{"code", slow}}, project, cut); });
        REQUIRE(waitFor([&] { return fs::exists(pid); }));
        call.cut.store(true);
        call.join();
        CHECK(call.result.error->code == ai::ToolErrorCode::Cancelled);
    }
    SECTION("a time-out") {
        c.callTimeout = std::chrono::seconds{2};
        lane.configure(c);
        const api::CallResult r = lane.call("houdini.run", json{{"code", slow}}, project, [] { return false; });
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
    }
    SECTION("the session's end, mid-call") {
        lane.configure(c);
        Call call([&](const std::function<bool()>& cut) { return lane.call("houdini.run", json{{"code", slow}}, project, cut); });
        REQUIRE(waitFor([&] { return fs::exists(pid); }));
        lane.endSession();
        call.join();
        CHECK_FALSE(call.result.success);
    }
    SECTION("a call that ended: its session stays, with its variables; nothing else of it does") {
        lane.configure(c);
        REQUIRE(lane.call("houdini.run", json{{"code", "setvar a 1\ndetach double " + pid.string() + "\n"}}, project,
                          [] { return false; })
                    .success);
        const pid_t session = lane.sessionPid();
        CHECK(waitFor([&] { return !alive(pidIn(pid)); }, 2.0));
        const api::CallResult next = lane.call("houdini.run", json{{"code", "needvar a\n"}}, project, [] { return false; });
        INFO(next.toWire().dump());
        CHECK(next.success);
        CHECK(lane.sessionPid() == session);
    }
    REQUIRE(pidIn(pid) > 0);
    CHECK(waitFor([&] { return !alive(pidIn(pid)); }, 2.0));
    CHECK(alive(person.pid));
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("Negative: an art script cannot start a program outside its sandbox through Launch Services",
          "[ai][art][adr3193][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("launch");
    const fs::path project = root / "proj";
    const fs::path app = project / "art" / "Probe.app";
    const fs::path ran = root / "ran.txt";
    writeProbeApp(app, ran);
    ai::ArtLane lane;
    lane.configure(blenderConfig(root));
    lane.setProject(project);
    const api::CallResult r = lane.call("blender.run", json{{"code", "launch " + app.string() + "\n"}}, [] { return false; });
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("output").at("steps").at(0).at("ok") == false);
    CHECK_FALSE(waitFor([&] { return fs::exists(ran); }, 1.5));
    lane.stop();
    fs::remove_all(root);
}

// The applications themselves (hidden: set the variables and run under tools/gpu-lock.sh). A script in each one's own
// Python starts a process that leaves its group; the cancel stops that and the application, and the person's own copy of
// the application, open at the same time, goes on. The script also asks Launch Services to open a bundle: refused in the
// run, while the person's copy, asking the same way for its own, is answered (so the question itself is a good one).
TEST_CASE("Real Blender and Houdini: a cancel stops a process their script detached, and never the person's own copy",
          "[.][blender][houdini][art][adr3193]") {
    const char* blender = std::getenv("AVGEN_TEST_BLENDER");
    const char* blenderMcp = std::getenv("AVGEN_TEST_BLENDER_MCP");
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    const char* home = std::getenv("HOME");
    if (blender == nullptr || blenderMcp == nullptr || hython == nullptr || home == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER, AVGEN_TEST_BLENDER_MCP and AVGEN_TEST_HYTHON");
    }
    const fs::path root = freshDir("real");
    const fs::path project = root / "proj";
    const fs::path pid = project / "art" / "escaped.pid";
    const KillAtEnd cleanup{{pid}};
    fs::create_directories(pid.parent_path());
    const fs::path ran = root / "ran.txt";
    const fs::path personRan = root / "person_ran.txt";
    const fs::path status = project / "art" / "launch.txt";
    writeProbeApp(project / "art" / "Probe.app", ran);
    writeProbeApp(root / "person" / "Probe.app", personRan);
    const auto launch = [](const fs::path& app, const fs::path& answer) {
        return fmt::format("import ctypes\n"
                           "cf = ctypes.CDLL('/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation')\n"
                           "ls = ctypes.CDLL('/System/Library/Frameworks/CoreServices.framework/CoreServices')\n"
                           "cf.CFURLCreateFromFileSystemRepresentation.restype = ctypes.c_void_p\n"
                           "cf.CFURLCreateFromFileSystemRepresentation.argtypes = "
                           "[ctypes.c_void_p, ctypes.c_char_p, ctypes.c_long, ctypes.c_ubyte]\n"
                           "ls.LSOpenCFURLRef.argtypes = [ctypes.c_void_p, ctypes.c_void_p]\n"
                           "ls.LSOpenCFURLRef.restype = ctypes.c_int32\n"
                           "path = b'{}'\n"
                           "status = ls.LSOpenCFURLRef(cf.CFURLCreateFromFileSystemRepresentation(None, path, len(path), 1), None)\n"
                           "with open('{}', 'w') as f:\n"
                           "    f.write(str(status))\n",
                           app.string(), answer.string());
    };
    const std::string script = launch(project / "art" / "Probe.app", status) +
                               fmt::format("import os, time\n"
                                           "if os.fork() == 0:\n"
                                           "    os.setsid()\n"
                                           "    if os.fork() == 0:\n"
                                           "        with open('{0}.part', 'w') as f:\n"
                                           "            f.write(str(os.getpid()))\n"
                                           "        os.rename('{0}.part', '{0}')\n"
                                           "        time.sleep(600)\n"
                                           "    os._exit(0)\n"
                                           "time.sleep(600)\n",
                                           pid.string());
    const std::string personScript =
        launch(root / "person" / "Probe.app", root / "person" / "launch.txt") + "import time\ntime.sleep(600)\n";
    // The person's copy: the same program, outside every run, with preferences of its own under the test's folder.
    const auto personal = [&](const char* program, std::vector<std::string> args) {
        ::setenv("BLENDER_USER_RESOURCES", (root / "person").c_str(), 1);
        std::vector<char*> argv{const_cast<char*>(program)};
        for (std::string& a : args) {
            argv.push_back(a.data());
        }
        argv.push_back(nullptr);
        pid_t p = -1;
        REQUIRE(::posix_spawn(&p, program, nullptr, nullptr, argv.data(), environ) == 0);
        ::unsetenv("BLENDER_USER_RESOURCES");
        return p;
    };
    pid_t person = -1;
    api::CallResult result;
    SECTION("Blender") {
        person = personal(blender, {"-b", "--factory-startup", "--python-expr", personScript});
        ai::ArtLaneConfig c;
        c.blender = blender;
        c.blenderMcp = blenderMcp;
        c.home = home;
        c.tempParent = root;
        ai::ArtLane lane;
        lane.configure(c);
        lane.setProject(project);
        Call call([&](const std::function<bool()>& cut) { return lane.call("blender.run", json{{"code", script}}, cut); });
        const bool started = waitFor([&] { return fs::exists(pid); }, 90.0);
        call.cut.store(true);
        call.join();
        INFO(call.result.toWire().dump());
        CHECK(started);
        result = call.result;
        lane.stop();
    }
    SECTION("Houdini") {
        person = personal(hython, {"-c", personScript});
        ai::HoudiniConfig c;
        c.hython = hython;
        c.home = home;
        c.tempParent = root;
        ai::HoudiniLane lane;
        lane.configure(c);
        Call call([&](const std::function<bool()>& cut) { return lane.call("houdini.run", json{{"code", script}}, project, cut); });
        const bool started = waitFor([&] { return fs::exists(pid); }, 90.0);
        call.cut.store(true);
        call.join();
        INFO(call.result.toWire().dump());
        CHECK(started);
        result = call.result;
        lane.stop();
    }
    CHECK(waitFor([&] { return fs::exists(personRan); }, 60.0));
    const bool lives = ::waitpid(person, nullptr, WNOHANG) == 0;
    ::kill(person, SIGKILL);
    ::waitpid(person, nullptr, 0);
    CHECK(lives);
    // Refused, and nothing ran: the answer is Launch Services' own error, not a script that failed before it asked.
    REQUIRE(fs::exists(status));
    int code = 0;
    std::ifstream(status) >> code;
    CHECK(code != 0);
    CHECK_FALSE(fs::exists(ran));
    REQUIRE(pidIn(pid) > 1);
    CHECK(waitFor([&] { return !alive(pidIn(pid)); }, 2.0));
    REQUIRE(result.error.has_value());
    CHECK(result.error->code == ai::ToolErrorCode::Cancelled);
    fs::remove_all(root);
}

TEST_CASE("Negative: Studio never follows a link a Houdini run leaves for it, in place of its result, its scene, its next "
          "job's folder, the sandbox profile or the source folder",
          "[ai][art][houdini][adr3194][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("houdini_links");
    const fs::path project = root / "home" / "proj";
    fs::create_directories(project);
    const std::string secret = "CANARY-51c2-never-copied";
    const std::string planted = json{{"ok", true}, {"result", secret}, {"version", secret}}.dump();
    const fs::path hidden = root / "home" / ".claude" / "creds.json"; // what a symbolic link would hand Studio
    const fs::path outside = root / "canary" / "secret.json";         // what a hard link would (readable, outside art/)
    writeFile(hidden, planted);
    writeFile(outside, planted);
    ai::HoudiniLane lane;
    ai::HoudiniConfig c = houdiniConfig(root);
    c.callTimeout = std::chrono::seconds{5};
    lane.configure(c);
    const auto run = [&](const std::string& code, const std::string& asset = "rock") {
        return lane.call("houdini.run", json{{"code", code}, {"asset", asset}}, project, [] { return false; });
    };
    const auto leaked = [&] {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(project, ec), end; it != end; it.increment(ec)) {
            if (it->is_regular_file(ec) && slurp(it->path()).find(secret) != std::string::npos) {
                return it->path().string();
            }
        }
        return std::string{};
    };
    SECTION("the result, a symbolic link into ~/.claude") {
        const api::CallResult r = run("plant result symlink " + hidden.string() + "\n");
        CHECK_FALSE(r.success);
        CHECK(r.toWire().dump().find(secret) == std::string::npos);
        CHECK(lane.status().version != secret);
    }
    SECTION("the result, a hard link to a file outside art/") {
        const api::CallResult r = run("plant result hardlink " + outside.string() + "\n");
        CHECK_FALSE(r.success);
        CHECK(r.toWire().dump().find(secret) == std::string::npos);
    }
    SECTION("the result, a pipe nobody writes to: refused, not waited on") {
        const auto began = std::chrono::steady_clock::now();
        const api::CallResult r = run("plant result fifo x\n");
        CHECK_FALSE(r.success);
        CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{10});
    }
    SECTION("the scene, a symbolic link into ~/.claude, or a hard link") {
        for (const auto& [how, target] : {std::pair{"symlink", hidden}, std::pair{"hardlink", outside}}) {
            const api::CallResult r = run(fmt::format("obj work/rock/rock.obj\nplant source {} {}\n", how, target.string()));
            INFO(r.toWire().dump());
            REQUIRE(r.success);
            CHECK_FALSE(r.result.at("source").contains("scene"));
            CHECK_FALSE(fs::exists(project / "art" / "src" / "houdini" / "rock.hipnc"));
        }
    }
    SECTION("a job's folder and the profile, links the last run left") {
        REQUIRE(run("sleep 1\n").success);
        const fs::path scratch = lane.scratch();
        const fs::path elsewhere = root / "elsewhere";
        fs::create_directories(elsewhere);
        const std::string plan = "write " + (scratch / "sandbox.sb").string() + ".x x\n" +
                                 "symlink " + elsewhere.string() + " " + (scratch / "jobs" / "3").string() + "\n" +
                                 "symlink " + (elsewhere / "profile.sb").string() + " " + (scratch / "probe.sb").string() + "\n";
        REQUIRE(run(plan).success);
        const api::CallResult r = run("sleep 1\n");
        INFO(r.toWire().dump());
        CHECK(r.success);
        CHECK(fs::is_empty(elsewhere)); // Studio wrote nothing through them
        // Studio's own files for the runs are out of a run's reach.
        const fs::path control = lane.controlFolder();
        REQUIRE(fs::is_regular_file(control / "sandbox.sb"));
        const std::string profile = slurp(control / "sandbox.sb");
        const std::string runner = slurp(control / "runner.py");
        const api::CallResult w = run("write " + (control / "sandbox.sb").string() + " x\nwrite " +
                                      (control / "runner.py").string() + " x\n");
        REQUIRE(w.success);
        CHECK(slurp(control / "sandbox.sb") == profile);
        CHECK(slurp(control / "runner.py") == runner);
        CHECK_FALSE(runner.empty());
    }
    SECTION("art/src/houdini, a symbolic link to a folder outside the project") {
        const fs::path elsewhere = root / "elsewhere";
        fs::create_directories(elsewhere);
        fs::create_directories(project / "art" / "src");
        fs::create_directory_symlink(elsewhere, project / "art" / "src" / "houdini");
        const api::CallResult r = run("obj work/rock/rock.obj\n");
        INFO(r.toWire().dump());
        CHECK(fs::is_empty(elsewhere));
    }
    SECTION("the kept script, a symbolic link to a file outside the project") {
        const fs::path target = root / "home" / "notes.py";
        writeFile(target, "mine\n");
        fs::create_directories(project / "art" / "src" / "houdini");
        fs::create_symlink(target, project / "art" / "src" / "houdini" / "rock.py");
        const api::CallResult r = run("obj work/rock/rock.obj\n");
        INFO(r.toWire().dump());
        CHECK(r.success);
        CHECK(slurp(target) == "mine\n");
    }
    CHECK(leaked().empty());
    lane.stop();
    fs::remove_all(root);
}

TEST_CASE("The MCP client stops a process of its server that left the group, and does not wait for it to end",
          "[ai][art][adr3193][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const fs::path root = freshDir("mcp");
    const fs::path pid = root / "proj" / "art" / "escaped.pid";
    const KillAtEnd cleanup{{pid}};
    fs::create_directories(pid.parent_path());
    fs::create_directories(root / "home");
    fs::create_directories(root / "scratch");
    ai::ArtSandbox box;
    box.home = root / "home";
    box.project = root / "proj";
    box.art = root / "proj" / "art";
    box.scratch = root / "scratch";
    box.readRoots = {AVGEN_FAKE_BLENDER_MCP};
    box.executables = {AVGEN_FAKE_BLENDER_MCP};
    box.runMark = ai::newRunMark();
    const auto profile = ai::artSandboxProfile(box);
    REQUIRE(profile);
    writeFile(root / "mcp.sb", *profile);
    ai::McpLaunch launch;
    launch.argv = ai::sandboxedArgv(root / "mcp.sb", {AVGEN_FAKE_BLENDER_MCP});
    launch.env = {"HOME=" + (root / "home").string(), "PATH=/usr/bin:/bin"};
    launch.cwd = root / "proj" / "art";
    launch.runMark = box.runMark;
    ai::McpStdioClient client;
    REQUIRE(client.start(launch, std::chrono::seconds{20}));
    const std::string code = "# ---- the art agent's script ----\ndetach double " + pid.string() + "\n";
    const auto outcome = client.call("execute_blender_code_for_cli", json{{"code", code}}, [] { return false; }, std::chrono::seconds{20});
    INFO(outcome.message << outcome.result.dump());
    REQUIRE(pidIn(pid) > 0);
    REQUIRE(alive(pidIn(pid)));
    const auto began = std::chrono::steady_clock::now();
    client.stop(std::chrono::milliseconds{200}); // the escaped process holds the server's output open
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{5});
    CHECK(waitFor([&] { return !alive(pidIn(pid)); }, 2.0));
    fs::remove_all(root);
}

TEST_CASE("Run files: a plain file with one name, to a size; a kept file replaces a link and keeps the old one",
          "[ai][art][adr3194][security]") {
    const fs::path root = freshDir("files");
    fs::create_directories(root / "run");
    fs::create_directories(root / "art");
    writeFile(root / "secret", "secret");
    writeFile(root / "run" / "plain", "0123456789");
    fs::create_symlink(root / "secret", root / "run" / "soft");
    fs::create_hard_link(root / "secret", root / "run" / "hard");
    fs::create_directory_symlink(root / "run", root / "door");
    const auto folder = ai::openRunFolder(root / "run");
    REQUIRE(folder);
    CHECK_FALSE(ai::openRunFolder(root / "door"));
    CHECK_FALSE(ai::makeRunFolder(root / "door")); // a scratch folder a run replaced with a link
    CHECK(ai::isRealFolder(root / "run"));
    CHECK_FALSE(ai::isRealFolder(root / "door"));
    bool over = false;
    CHECK(ai::readRunFile(*folder, "plain", 100, over).value() == "0123456789");
    CHECK_FALSE(over);
    CHECK(ai::readRunFile(*folder, "plain", 10, over).value() == "0123456789");
    CHECK_FALSE(over);
    CHECK(ai::readRunFile(*folder, "plain", 4, over).value() == "0123");
    CHECK(over);
    CHECK(ai::readRunLog(root / "run" / "plain", 2, 100) == "23456789");
    CHECK(ai::readRunLog(root / "run" / "plain", 2, 3) == "789");
    CHECK(ai::readRunLog(root / "run" / "plain", 10, 3).empty());
    for (const char* name : {"soft", "hard", "missing", "../secret", ".", "..", ""}) {
        INFO(name);
        CHECK_FALSE(ai::readRunFile(*folder, name, 100, over));
    }
    CHECK(ai::runFileThere(*folder, "soft"));
    CHECK(ai::readRunLog(root / "run" / "soft", 0, 100).empty());
    CHECK_FALSE(ai::checkRunFile(root / "run" / "hard"));
    CHECK(ai::checkRunFile(root / "run" / "plain"));

    fs::create_directories(root / "outside");
    fs::create_directory_symlink(root / "outside", root / "art" / "linked");
    CHECK_FALSE(ai::openArtFolder(root / "art", "linked"));
    CHECK_FALSE(ai::openArtFolder(root / "art", "../outside"));
    const auto to = ai::openArtFolder(root / "art", "src/new");
    REQUIRE(to);
    fs::create_symlink(root / "secret", root / "art" / "src" / "new" / "a.txt");
    REQUIRE(ai::keepText(*to, "a.txt", "one", "a.bak"));
    CHECK(slurp(root / "secret") == "secret");
    REQUIRE(ai::keepRunFile(*folder, "plain", *to, "a.txt", "a.bak"));
    CHECK(slurp(root / "art" / "src" / "new" / "a.txt") == "0123456789");
    CHECK(slurp(root / "art" / "src" / "new" / "a.bak") == "one");
    // A step that fails leaves the person's file under its name, and the older backup.
    const fs::path kept = root / "art" / "src" / "new";
    CHECK_FALSE(ai::putInPlace(*to, "gone", "a.txt", "a.bak")); // the new file is not there to be renamed
    CHECK(slurp(kept / "a.txt") == "0123456789");
    CHECK(slurp(kept / "a.bak") == "one");
    writeFile(kept / "taken.bak" / "x", "x"); // the backup's name is a folder with something in it
    CHECK_FALSE(ai::keepText(*to, "a.txt", "two", "taken.bak"));
    CHECK(slurp(kept / "a.txt") == "0123456789");
    CHECK(std::distance(fs::directory_iterator(kept), fs::directory_iterator()) == 3); // nothing half-done left behind
    CHECK_FALSE(ai::keepRunFile(*folder, "soft", *to, "a.txt", ""));
    CHECK(slurp(root / "art" / "src" / "new" / "a.txt") == "0123456789"); // a refused copy leaves it as it was
    fs::remove(root / "art" / "src" / "new" / "a.txt");
    fs::create_symlink(root / "secret", root / "art" / "src" / "new" / "a.txt");
    REQUIRE(ai::clearArtTarget(root, root / "art" / "src" / "new" / "a.txt"));
    CHECK_FALSE(fs::exists(fs::symlink_status(root / "art" / "src" / "new" / "a.txt")));
    CHECK_FALSE(ai::clearArtTarget(root, root / "art" / "linked" / "a.txt"));
    CHECK_FALSE(ai::clearArtTarget(root, root / "secret"));
    CHECK(slurp(root / "secret") == "secret");
    fs::remove_all(root);
}
