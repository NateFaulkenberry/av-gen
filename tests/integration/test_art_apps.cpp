// ADR-3091: the art agent's applications as one availability set, and what the art sandbox can open for one of them.
//
//   - ArtApps: lookup, availability, the JSON Studio reports (window, GPU, licence ports, capabilities);
//   - the art role, its skills and its text follow the set: no application, one, several;
//   - the sandbox's per-application openings: a localhost licence port (only that port), the GPU denied, a further
//     never-open folder; and what it refuses to express;
//   - NEGATIVE, against the real sandbox: a connect to a port the profile does not name is refused while the named one
//     connects, and a never-open folder stays closed even inside a readable root;
//   - NEGATIVE, against the real sandbox and the real cfprefsd: a run cannot save a preference into the person's
//     ~/Library/Preferences through the daemon (a positive control saves one outside the sandbox first).

#include "ai/agent_roles.hpp"
#include "ai/art_apps.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/studio_plugin.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pwd.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_apps_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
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

// Runs `argv` under the profile; its exit code (-1 when it could not start).
int runUnder(const fs::path& profile, const std::vector<std::string>& argv) {
    const std::vector<std::string> full = ai::sandboxedArgv(profile, argv);
    std::vector<char*> raw;
    for (const std::string& a : full) {
        raw.push_back(const_cast<char*>(a.c_str()));
    }
    raw.push_back(nullptr);
    pid_t pid = -1;
    // Not this process's own output: that may be a file of the person's, which the run may not even look at.
    posix_spawn_file_actions_t files;
    ::posix_spawn_file_actions_init(&files);
    ::posix_spawn_file_actions_addopen(&files, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    ::posix_spawn_file_actions_addopen(&files, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    const int spawned = ::posix_spawn(&pid, raw[0], &files, nullptr, raw.data(), environ);
    ::posix_spawn_file_actions_destroy(&files);
    if (spawned != 0) {
        return -1;
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

ai::AppStatus app(const std::string& name, bool available) {
    ai::AppStatus s;
    s.app = name;
    s.title = ai::artAppTitle(name);
    s.available = available;
    s.installed = true;
    if (!available) {
        s.reason = name + " is off";
    }
    return s;
}

} // namespace

TEST_CASE("ArtApps: lookup, availability and the JSON each application reports", "[ai][art][adr3091]") {
    ai::ArtApps none;
    CHECK_FALSE(none.any());
    CHECK(none.find("blender") == nullptr);

    ai::AppStatus painter = app("painter", true);
    painter.window = ai::AppWindow::StudioOwned;
    painter.needsGpu = true;
    painter.licencePorts = {15292};
    painter.capabilities = json{{"export", true}};
    const ai::ArtApps apps{{app("blender", false), app("houdini", true), painter}};
    CHECK(apps.any());
    CHECK_FALSE(apps.available("blender"));
    CHECK(apps.available("houdini"));
    CHECK_FALSE(apps.available("designer"));
    REQUIRE(apps.find("painter") != nullptr);

    const json j = painter.toJson();
    CHECK(j.at("app") == "painter");
    CHECK(j.at("title") == "Substance 3D Painter");
    CHECK(j.at("window") == "studioOwned");
    CHECK(j.at("needsGpu") == true);
    CHECK(j.at("licencePorts") == json::array({15292}));
    CHECK(j.at("capabilities").at("export") == true);
    CHECK(app("blender", true).toJson().at("window") == "none");

    CHECK(ai::artAppTitle("blender") == "Blender");
    CHECK(ai::artAppTitle("designer") == "Substance 3D Designer");
    CHECK(ai::artAppTitle("other") == "other");
    CHECK(ai::ArtApps::blenderOnly(true).available("blender"));
    CHECK_FALSE(ai::ArtApps::blenderOnly(false).any());
}

TEST_CASE("The art role, its skills and its text follow the application set", "[ai][art][skills][adr3091]") {
    const auto none = ai::agentRoles(ai::ArtApps{}, {}, true);
    const auto blender = ai::agentRoles(ai::ArtApps{{app("blender", true), app("houdini", false)}}, {}, true);
    const auto two = ai::agentRoles(ai::ArtApps{{app("blender", true), app("houdini", true)}}, {}, true);
    REQUIRE(none.size() == 3);
    REQUIRE(blender.size() == 3);
    REQUIRE(two.size() == 3);
    // The engine agent is the same whatever the art agent has.
    CHECK(none[0] == blender[0]);
    CHECK(none[0] == two[0]);
    // No application: no lane text, no chooser.
    CHECK(none[1].prompt.find("AVGEN_OUT") == std::string::npos);
    CHECK(std::find(none[1].skills.begin(), none[1].skills.end(), "avgen-studio:art-apps") == none[1].skills.end());
    // One application: its text, the chooser skill, no "choose the application" line; an unavailable one is not named.
    CHECK(blender[1].prompt.find("Blender") != std::string::npos);
    CHECK(blender[1].prompt.find("Houdini") == std::string::npos);
    CHECK(blender[1].prompt.find("Choose the application") == std::string::npos);
    CHECK(std::find(blender[1].skills.begin(), blender[1].skills.end(), "avgen-studio:art-apps") != blender[1].skills.end());
    // Several: both named, and the agent chooses (the person never has to name one).
    CHECK(two[1].prompt.find("Blender and Houdini") != std::string::npos);
    CHECK(two[1].prompt.find("Choose the application") != std::string::npos);
    CHECK(two[1].description.find("Blender and Houdini") != std::string::npos);
    // Every skill a role preloads is one the plugin carries.
    for (const auto* roles : {&none, &blender, &two}) {
        for (const ai::AgentRole& r : *roles) {
            for (const std::string& s : r.skills) {
                const auto& all = ai::studioSkillNames();
                CHECK(std::find(all.begin(), all.end(), s) != all.end());
            }
        }
    }
    CHECK(ai::studioSkillsFor("engine", ai::ArtApps{{app("blender", true)}}) ==
          std::vector<std::string>{"avgen-studio:scene-authoring", "avgen-studio:art-handoff",
                                   "avgen-studio:shader-layers", "avgen-studio:audio-analysis",
                                   "avgen-studio:audio-visual-direction"});
}

TEST_CASE("The art sandbox opens a named licence port, denies the GPU and closes further folders only when asked",
          "[ai][art][adr3091][security]") {
    const fs::path root = freshDir("profile");
    ai::ArtSandbox box;
    box.home = root / "home";
    box.project = root / "home" / "proj";
    box.art = box.project / "art";
    box.scratch = root / "scratch";
    for (const fs::path& p : {box.art, box.scratch}) {
        fs::create_directories(p);
    }
    auto plain = ai::artSandboxProfile(box);
    REQUIRE(plain);
    CHECK(plain->find("network-outbound") == std::string::npos);
    CHECK(plain->find("iokit-open") == std::string::npos);

    box.localTcpPorts = {1714, 2000};
    box.denyGpu = true;
    box.neverOpen = {box.home / "Library" / "Preferences" / "someapp"};
    auto opened = ai::artSandboxProfile(box);
    REQUIRE(opened);
    CHECK(opened->find("(deny network*)\n") != std::string::npos);
    CHECK(opened->find("(allow network-outbound (remote ip \"localhost:1714\") (remote ip \"localhost:2000\"))\n") !=
          std::string::npos);
    CHECK(opened->find("(deny iokit-open)\n") != std::string::npos);
    // The further folder is in the last word, with ~/.claude and the Keychains.
    const auto never = opened->find("(deny file-read-data file-read-metadata file-write*");
    REQUIRE(never != std::string::npos);
    CHECK(opened->find((root / "home" / "Library" / "Preferences" / "someapp").string(), never) != std::string::npos);
    CHECK(opened->find("/.claude\"", never) != std::string::npos);

    SECTION("a never-open prefix closes every name that starts with it, and may not hold the art or scratch folder") {
        box.neverOpenPrefixes = {box.home / "Library" / "Preferences" / "com.someapp."};
        auto withPrefix = ai::artSandboxProfile(box);
        REQUIRE(withPrefix);
        const auto last = withPrefix->find("(deny file-read-data file-read-metadata file-write*");
        CHECK(withPrefix->find("(prefix \"" + (root / "home" / "Library" / "Preferences" / "com.someapp.").string() + "\")",
                               last) != std::string::npos);
        box.neverOpenPrefixes = {root / "scr"}; // a string prefix of ".../scratch"
        CHECK_FALSE(ai::artSandboxProfile(box));
        box.neverOpenPrefixes = {fs::path("relative/com.x.")};
        CHECK_FALSE(ai::artSandboxProfile(box));
    }
    SECTION("a port that is not a TCP port is refused") {
        box.localTcpPorts = {0};
        CHECK_FALSE(ai::artSandboxProfile(box));
        box.localTcpPorts = {70000};
        CHECK_FALSE(ai::artSandboxProfile(box));
    }
    SECTION("a never-open folder that holds the art or scratch folder is refused") {
        box.neverOpen = {box.project};
        CHECK_FALSE(ai::artSandboxProfile(box));
        box.neverOpen = {box.scratch / "inner"};
        CHECK_FALSE(ai::artSandboxProfile(box));
    }
}

TEST_CASE("Negative: under the art sandbox only the named localhost port connects, and a never-open folder or prefix stays shut",
          "[ai][art][adr3091][security]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    const fs::path root = freshDir("negative");
    ai::ArtSandbox box;
    box.home = root / "home";
    box.project = root / "home" / "proj";
    box.art = box.project / "art";
    box.scratch = root / "scratch";
    const fs::path shelf = root / "shelf"; // a readable root, outside the home
    for (const fs::path& p : {box.art, box.scratch, shelf / "secret"}) {
        fs::create_directories(p);
    }
    std::ofstream(shelf / "open.txt") << "open";
    std::ofstream(shelf / "secret" / "closed.txt") << "closed";
    std::ofstream(shelf / "com.acme.tool.plist") << "closed by prefix";
    std::ofstream(shelf / "com.other.plist") << "open";
    Listener allowed;
    Listener other;
    box.readRoots = {shelf};
    box.executables = {"/usr/bin/nc", "/bin/cat"};
    box.localTcpPorts = {allowed.port};
    box.neverOpen = {shelf / "secret"};
    box.neverOpenPrefixes = {shelf / "com.acme."};
    auto text = ai::artSandboxProfile(box);
    REQUIRE(text);
    const fs::path profile = box.scratch / "p.sb";
    std::ofstream(profile) << *text;

    const auto nc = [&](int port) {
        return runUnder(profile, {"/usr/bin/nc", "-z", "-w", "3", "127.0.0.1", std::to_string(port)});
    };
    CHECK(nc(allowed.port) == 0);
    CHECK(nc(other.port) != 0); // a listening port, so the refusal is the sandbox's
    CHECK(runUnder(profile, {"/bin/cat", (shelf / "open.txt").string()}) == 0);
    CHECK(runUnder(profile, {"/bin/cat", (shelf / "secret" / "closed.txt").string()}) != 0);
    CHECK(runUnder(profile, {"/bin/cat", (shelf / "com.acme.tool.plist").string()}) != 0);
    CHECK(runUnder(profile, {"/bin/cat", (shelf / "com.other.plist").string()}) == 0);

    // Without the port the same connect is refused: the opening is the profile's, not the machine's.
    box.localTcpPorts.clear();
    auto closed = ai::artSandboxProfile(box);
    REQUIRE(closed);
    std::ofstream(profile, std::ios::trunc) << *closed;
    CHECK(nc(allowed.port) != 0);
}

TEST_CASE("Negative: under the art sandbox a run cannot save a preference into the person's ~/Library/Preferences",
          "[ai][art][adr3091][security]") {
#if !defined(AVGEN_PREF_WRITER)
    SKIP("no preference writer on this platform");
#else
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox here");
    }
    // A preference goes to the cfprefsd daemon, which writes the plist itself: no file rule of the run's covers it, and
    // the daemon writes into the account's real home whatever HOME says. So the file is checked in the real one.
    const passwd* pw = ::getpwuid(::getuid());
    REQUIRE(pw != nullptr);
    const std::string domain = "com.avgen.test.sandboxprefs." + std::to_string(::getpid());
    const fs::path plist = fs::path(pw->pw_dir) / "Library" / "Preferences" / (domain + ".plist");
    const auto exists = [&] {
        // The daemon writes the file soon after the save returns, not always before.
        for (int i = 0; i < 20; ++i) {
            if (fs::exists(plist)) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return false;
    };
    const auto forget = [&] {
        pid_t pid = -1;
        const std::string d = domain;
        char* argv[] = {const_cast<char*>("/usr/bin/defaults"), const_cast<char*>("delete"), const_cast<char*>(d.c_str()),
                        nullptr};
        if (::posix_spawn(&pid, argv[0], nullptr, nullptr, argv, environ) == 0) {
            int status = 0;
            ::waitpid(pid, &status, 0);
        }
        std::error_code ec;
        fs::remove(plist, ec);
    };
    forget();
    REQUIRE_FALSE(fs::exists(plist));

    // Positive control, outside the sandbox: the same program saves it, so the check below can see a write.
    {
        pid_t pid = -1;
        const std::string tool = AVGEN_PREF_WRITER;
        char* argv[] = {const_cast<char*>(tool.c_str()), const_cast<char*>(domain.c_str()), nullptr};
        REQUIRE(::posix_spawn(&pid, argv[0], nullptr, nullptr, argv, environ) == 0);
        int status = 0;
        ::waitpid(pid, &status, 0);
        CHECK((WIFEXITED(status) && WEXITSTATUS(status) == 0));
        CHECK(exists());
        forget();
        REQUIRE_FALSE(fs::exists(plist));
    }

    const fs::path root = freshDir("prefs");
    ai::ArtSandbox box;
    box.home = root / "home";
    box.project = root / "home" / "proj";
    box.art = box.project / "art";
    box.scratch = root / "scratch";
    for (const fs::path& p : {box.art, box.scratch}) {
        fs::create_directories(p);
    }
    box.executables = {AVGEN_PREF_WRITER};
    auto text = ai::artSandboxProfile(box);
    REQUIRE(text);
    const fs::path profile = box.scratch / "p.sb";
    std::ofstream(profile) << *text;
    const int rc = runUnder(profile, {AVGEN_PREF_WRITER, domain});
    CHECK(rc == 3); // the save did not reach the daemon
    CHECK_FALSE(exists());
    forget();
    std::error_code ec;
    fs::remove_all(root, ec);
#endif
}
