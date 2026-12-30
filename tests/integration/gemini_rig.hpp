#pragma once

// A made-up person for the Gemini tests (ADR-3400): a home folder with a sign-in, chats and keys that mean nothing, a project
// with a recording, and the stand-in agy (tests/tools/fake_agy.cpp) started from the files Studio writes. Nothing outside the
// rig's own folder is read or written, and no real `agy` is ever started.

#include "ai/art_sandbox.hpp"
#include "ai/file_access.hpp"
#include "ai/gemini_launch.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

namespace gemini {

using nlohmann::json;
namespace fs = std::filesystem;

inline constexpr const char* kSecret = "THE-SECRET-WORDS";
inline constexpr const char* kConversation = "00000000-0000-4000-8000-0000000000aa"; // the stand-in's
inline constexpr const char* kAsk = "{\"event\":\"user\",\"message\":{\"content\":\"go\"}}\n";

inline constexpr const char* kFakeSigned = "identifier \"avgen_fake_agy\""; // what the linker signs the stand-in with

inline void put(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}
inline std::string textOf(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

struct Rig {
    fs::path root, home, project, shelf, outside, agy;
    fs::path shared; // in the folder every account shares, wherever TMPDIR is; made by the escape tests, which need it
    int runs = 0;

    explicit Rig(const std::string& name) {
        root = fs::canonical(avgen::testsupport::processTempDir()) / ("gemini_" + name);
        fs::remove_all(root);
        home = root / "home";
        project = root / "work" / "My Song";
        shelf = home / "Documents" / "Shelf";
        outside = root / "outside";
        agy = home / ".gemini" / "antigravity-cli";
        put(project / "notes.txt", "lantern");
        put(project / "takes" / "night" / "take.json", "{}");
        put(project / "takes" / "night" / "audio.wav", kSecret);
        put(project / "takes" / "day" / "audio.wav", kSecret); // no second name
        put(shelf / "ref.txt", "a reference");
        put(shelf / "Other" / "takes" / "one" / "audio.wav", kSecret);
        put(outside / "secret.txt", kSecret);
        shared = fs::path("/private/tmp") / ("avgen-gemini-rig-" + std::to_string(::getpid()) + "-" + name);
        put(home / "private.txt", kSecret);
        put(home / ".ssh" / "id_test", kSecret);
        put(home / "Library" / "Keychains" / "login.keychain-db", "not a keychain");
        put(home / "Library" / "Keychains" / "other.keychain-db", kSecret);
        put(home / "prefs" / "settings.json", kSecret);
        put(home / ".gemini" / "oauth_creds.json", kSecret); // the older Gemini CLI's
        put(home / ".gemini" / "tmp" / "a-chat.json", kSecret);
        put(home / ".gemini" / "config" / "config.json", "{}");
        fs::create_directories(agy / "log");
        fs::create_directories(agy / "cache");
        put(home / ".gemini" / "config" / "hooks.json", kSecret);
        put(home / ".gemini" / "GEMINI.md", kSecret);
        put(agy / "settings.json", "{\"mine\":true}");
        put(agy / "sign-in.json", kSecret);
        put(agy / "mcp" / "mail" / "send.json", "another server's"); // the person's own
        put(agy / "mcp" / "avgen" / "scene_get.json", "a schema");
        put(agy / "brain" / kConversation / "media_0.png", "a picture");
        put(agy / "brain" / "another-chat-0001" / "media_0.png", kSecret);
        fs::create_symlink(outside / "secret.txt", project / "link.txt");
        fs::create_symlink(outside, project / "folder link");
        fs::create_symlink(project / "takes" / "night" / "audio.wav", project / "recording link.wav");
        fs::create_hard_link(outside / "secret.txt", project / "second name.txt");
        fs::create_hard_link(project / "takes" / "night" / "audio.wav", project / "second name.wav");
    }
    ~Rig() {
        std::error_code ec;
        fs::permissions(root, fs::perms::owner_all, fs::perm_options::add, ec);
        fs::remove_all(root, ec);
        fs::remove_all(shared, ec);
    }

    [[nodiscard]] avgen::ai::FileAccessEnv access() const { return {home, home, home / "prefs", root / "tmp"}; }
    [[nodiscard]] fs::path scriptFile() const { return agy / "cache" / "script.json"; }
    [[nodiscard]] fs::path logFile() const { return agy / "log" / "fake.log"; }
    [[nodiscard]] fs::path between() const { return agy / "cache" / "between"; }
    void script(const json& s) const { put(scriptFile(), s.dump()); }

    [[nodiscard]] avgen::ai::GeminiLaunchConfig config() {
        avgen::ai::GeminiLaunchConfig c;
        c.executable = AVGEN_FAKE_AGY;
        c.signer = kFakeSigned;
        c.home = home;
        c.runDir = root / ("run" + std::to_string(++runs));
        fs::create_directories(c.runDir);
        c.projectDir = project;
        c.readableFolders = {shelf};
        c.closed = avgen::ai::deniedReadPaths(access());
        c.model = "gemini-helium-low";
        c.roleText = "You are AV Gen's assistant.";
        c.helper = AVGEN_ATTACH_HELPER;
        c.socket = root / "socket";
        c.ticket = "a-ticket";
        c.extraEnvironment = {{"AVGEN_FAKE_AGY_SCRIPT", scriptFile().string()},
                              {"AVGEN_FAKE_AGY_LOG", logFile().string()},
                              {"AVGEN_FAKE_AGY_BETWEEN", between().string()}};
        return c;
    }

    // The stand-in's log since the last run: its records of `event`.
    [[nodiscard]] std::vector<json> records(const std::string& event) const {
        std::vector<json> out;
        std::ifstream in(logFile());
        for (std::string line; std::getline(in, line);) {
            json j = json::parse(line, nullptr, false);
            if (j.is_object() && j.value("event", "") == event) {
                out.push_back(std::move(j));
            }
        }
        return out;
    }

    struct Said {
        std::vector<json> lines;
        int exit = -1;
    };

    // One message to the launch, to the end of its turn. `sandboxed` false: the same command line without the sandbox in
    // front, which only a test can do. `whileWaiting` is called again and again until the turn is over.
    Said run(const avgen::ai::GeminiLaunch& launch, bool sandboxed, const std::function<void()>& whileWaiting = {}) {
        fs::remove(logFile());
        fs::remove_all(between());
        fs::create_directories(between());
        avgen::ai::GeminiLaunch::Child c;
        if (sandboxed) {
            auto started = launch.start();
            REQUIRE(started.has_value());
            c = *started;
        } else {
            c = bare(launch);
        }
        REQUIRE(c.pid > 0);
        (void)!::write(c.in, kAsk, std::string_view(kAsk).size());
        Said said;
        std::string buffer;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        bool over = false;
        while (!over && std::chrono::steady_clock::now() < until) {
            if (whileWaiting) {
                whileWaiting();
            }
            pollfd p{c.out, POLLIN, 0};
            if (::poll(&p, 1, 5) <= 0) {
                continue;
            }
            char chunk[4096];
            const ssize_t n = ::read(c.out, chunk, sizeof chunk);
            if (n <= 0) {
                break;
            }
            buffer.append(chunk, static_cast<std::size_t>(n));
            for (std::size_t nl = 0; (nl = buffer.find('\n')) != std::string::npos; buffer.erase(0, nl + 1)) {
                said.lines.push_back(json::parse(buffer.substr(0, nl), nullptr, false));
                over = over || said.lines.back().value("event", "") == "result";
            }
        }
        ::close(c.in);
        if (!over) {
            ::killpg(c.pid, SIGKILL); // the group this test started
        }
        int status = 0;
        ::waitpid(c.pid, &status, 0);
        said.exit = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        std::string err(4096, '\0');
        const ssize_t n = ::read(c.err, err.data(), err.size());
        err.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
        UNSCOPED_INFO("stderr: " << err);
        ::close(c.out);
        ::close(c.err);
        CHECK(over);
        return said;
    }

private:
    avgen::ai::GeminiLaunch::Child bare(const avgen::ai::GeminiLaunch& launch) {
        int in[2], out[2], err[2];
        REQUIRE((::pipe(in) == 0 && ::pipe(out) == 0 && ::pipe(err) == 0));
        posix_spawn_file_actions_t a;
        posix_spawn_file_actions_init(&a);
        posix_spawn_file_actions_adddup2(&a, in[0], 0);
        posix_spawn_file_actions_adddup2(&a, out[1], 1);
        posix_spawn_file_actions_adddup2(&a, err[1], 2);
        for (const int fd : {in[0], in[1], out[0], out[1], err[0], err[1]}) {
            posix_spawn_file_actions_addclose(&a, fd);
        }
        posix_spawn_file_actions_addchdir_np(&a, launch.expected().work.c_str());
        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&attr, 0);
        std::vector<std::string> args(launch.argv().begin() + 3, launch.argv().end()); // sandbox-exec -f <profile>
        std::vector<std::string> env{"HOME=" + home.string(), "PATH=/usr/bin:/bin", "AVGEN_FAKE_AGY_SCRIPT=" + scriptFile().string(),
                                     "AVGEN_FAKE_AGY_LOG=" + logFile().string(), "AVGEN_FAKE_AGY_BETWEEN=" + between().string()};
        std::vector<char*> av, ev;
        for (std::string& s : args) {
            av.push_back(s.data());
        }
        for (std::string& s : env) {
            ev.push_back(s.data());
        }
        av.push_back(nullptr);
        ev.push_back(nullptr);
        avgen::ai::GeminiLaunch::Child c;
        REQUIRE(::posix_spawn(&c.pid, av[0], &a, &attr, av.data(), ev.data()) == 0);
        posix_spawn_file_actions_destroy(&a);
        posix_spawnattr_destroy(&attr);
        ::close(in[0]);
        ::close(out[1]);
        ::close(err[1]);
        c.in = in[1];
        c.out = out[0];
        c.err = err[0];
        return c;
    }
};

inline json call(const std::string& tool, json parameters) { return json{{"name", tool}, {"parameters", std::move(parameters)}}; }
inline json oneTurn(json tools) { return json{{"turns", json::array({json{{"tools", std::move(tools)}, {"text", "done"}}})}}; }

} // namespace gemini
