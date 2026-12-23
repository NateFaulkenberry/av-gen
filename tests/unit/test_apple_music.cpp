// ADR-3200 package K: Apple's MusicUnderstanding through a helper process.
//
// The helper is a separate program (src/music/providers/apple/), so everything here runs against a FAKE one, a shell
// script that prints what it is told. What these hold to: a good answer is parsed into sections, key changes and beats
// (the beats marked low confidence); and every failure -- helper missing, macOS too old, non-zero exit, output that is
// not JSON or not the helper's JSON, a timeout, a cancel -- is "not available, <reason>" for a log line, never a throw
// and never a partial answer. Nothing is tuned on Apple's output, and nothing here needs macOS 27.

#include "music/providers/apple_music.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstring>
#include <iterator>
#include <fstream>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using namespace avgen::music::providers;
using namespace avgen::music::providers::apple;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

fs::path scratch(const char* name) {
    const fs::path dir = avgen::testsupport::processTempDir() / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

// A helper that checks it was given one audio path, then runs `body` (shell).
fs::path fakeHelper(const fs::path& dir, const std::string& body) {
    const fs::path p = dir / "fake_apple_music";
    std::ofstream(p) << "#!/bin/sh\n" << body << "\n";
    ::chmod(p.c_str(), 0755);
    return p;
}

const char* kGood = R"({
 "format":"avgen-apple-music","version":1,"os":"27.2.1","seconds":3.1,"peakMemoryMb":412.5,"durationSeconds":212.5,
 "sections":[{"start":0.0,"end":16.2},{"start":16.2,"end":48.9},{"start":48.9,"end":212.5}],
 "keys":[{"start":0.0,"end":120.0,"tonic":"A","mode":"minor"},{"start":120.0,"end":212.5,"tonic":"C","mode":"major"}],
 "beats":[0.5,1.0,1.5,2.0,2.5],"bars":[0.5,2.5],"bpm":120.0,
 "unavailable":[]})";

// Prints `json` however the shell must, as the helper's whole stdout.
std::string printing(const std::string& json) {
    return "cat <<'AVGEN_EOF'\n" + json + "\nAVGEN_EOF";
}

// Runs a child the way the app's `app::runProcess` does (stdin closed, output to files, SIGTERM then SIGKILL on a
// cancel or a timeout). The app's own is passed in by the engine; this copy keeps these tests free of the engine.
avgen::Result<ChildResult> spawnAndWait(const std::vector<std::string>& argv, const fs::path& workDir,
                                        const std::atomic<bool>* cancel, double timeoutSeconds) {
    static std::atomic<int> serial{0};
    const std::string tag = std::to_string(::getpid()) + "-" + std::to_string(++serial);
    const fs::path outFile = workDir / (".child-" + tag + ".out");
    const fs::path errFile = workDir / (".child-" + tag + ".err");
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, outFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, errFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    std::vector<char*> args;
    for (const std::string& a : argv) {
        args.push_back(const_cast<char*>(a.c_str()));
    }
    args.push_back(nullptr);
    pid_t pid = 0;
    const int rc = ::posix_spawnp(&pid, argv[0].c_str(), &actions, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) {
        return avgen::fail("cannot start {}: {}", argv[0], std::strerror(rc));
    }
    ChildResult out;
    const auto begun = std::chrono::steady_clock::now();
    bool terminated = false;
    int status = 0;
    for (;;) {
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            break;
        }
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - begun).count();
        const bool asked = cancel != nullptr && cancel->load();
        if ((asked || elapsed > timeoutSeconds) && !terminated) {
            out.cancelled = asked;
            out.timedOut = !asked;
            ::kill(pid, SIGKILL);
            terminated = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    out.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
    auto slurp = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    out.out = slurp(outFile);
    out.err = slurp(errFile);
    std::error_code ec;
    fs::remove(outFile, ec);
    fs::remove(errFile, ec);
    return out;
}

Options optionsFor(const fs::path& helper) {
    Options o;
    o.helper = helper;
    o.osMajorVersion = 27;
    o.timeoutSeconds = 20.0;
    o.workDir = avgen::testsupport::processTempDir();
    o.runner = spawnAndWait;
    return o;
}

} // namespace

TEST_CASE("Apple music: a good answer is sections, key changes and low-confidence beats", "[apple_music][music]") {
    const fs::path dir = scratch("apple-good");
    const Options o = optionsFor(fakeHelper(dir, printing(kGood)));
    const fs::path audio = dir / "song.wav";
    std::ofstream(audio) << "x";
    auto r = analyse(audio, o);
    REQUIRE(r.has_value());
    REQUIRE(r->sections.size() == 3);
    CHECK(r->sections[1].start == Approx(16.2));
    CHECK(r->sections[1].end == Approx(48.9));
    REQUIRE(r->keys.size() == 2);
    CHECK(r->keys[0].tonic == "A");
    CHECK(r->keys[0].mode == "minor");
    CHECK(r->keys[1].tonic == "C");
    CHECK(r->keys[1].start == Approx(120.0));
    CHECK(r->beats.size() == 5);
    CHECK(r->bars.size() == 2);
    REQUIRE(r->bpm.has_value());
    CHECK(*r->bpm == Approx(120.0));
    CHECK(r->osVersion == "27.2.1");
    CHECK(r->seconds == Approx(3.1));
    CHECK(r->beatsConfidence == "low");
    CHECK(r->beatsNote.find("beatless") != std::string::npos);
}

TEST_CASE("Apple music: parts the framework did not give are named, not zero", "[apple_music][music]") {
    const std::string json = R"({"format":"avgen-apple-music","version":1,"os":"27.2.1","seconds":1.0,
        "sections":[{"start":0.0,"end":30.0}],
        "unavailable":[{"what":"keys","reason":"the framework gave no key result"},
                       {"what":"beats","reason":"the framework gave no rhythm result"}]})";
    const fs::path dir = scratch("apple-partial");
    auto r = analyse(dir / "a.wav", optionsFor(fakeHelper(dir, printing(json))));
    REQUIRE(r.has_value());
    CHECK(r->sections.size() == 1);
    CHECK(r->keys.empty());
    CHECK(r->beats.empty());
    CHECK_FALSE(r->bpm.has_value());
    REQUIRE(r->unavailable.size() == 2);
    CHECK(r->unavailable[0].find("keys") != std::string::npos);
}

TEST_CASE("Apple music: the helper is given the audio path and nothing else", "[apple_music][music]") {
    const fs::path dir = scratch("apple-args");
    const fs::path record = dir / "args.txt";
    const std::string body = "printf '%s\\n' \"$#\" \"$1\" > '" + record.string() + "'\n" + printing(kGood);
    auto r = analyse(dir / "my song.wav", optionsFor(fakeHelper(dir, body)));
    REQUIRE(r.has_value());
    std::ifstream in(record);
    std::string count;
    std::string first;
    std::getline(in, count);
    std::getline(in, first);
    CHECK(count == "1");
    CHECK(first == (dir / "my song.wav").string());
}

TEST_CASE("Apple music: every way it can fail is not available with a reason", "[apple_music][music]") {
    const fs::path dir = scratch("apple-fail");
    const fs::path audio = dir / "a.wav";

    SECTION("no helper installed") {
        Options o = optionsFor(dir / "does-not-exist");
        auto r = analyse(audio, o);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("not installed") != std::string::npos);
        CHECK_FALSE(r.error().cancelled);
        o.helper.clear();
        CHECK_FALSE(analyse(audio, o).has_value());
    }
    SECTION("a helper that is not executable") {
        const fs::path p = dir / "plain.txt";
        std::ofstream(p) << "hello";
        auto r = analyse(audio, optionsFor(p));
        REQUIRE_FALSE(r.has_value());
        CHECK_FALSE(r.error().reason.empty());
    }
    SECTION("macOS older than 27") {
        Options o = optionsFor(fakeHelper(dir, printing(kGood)));
        o.osMajorVersion = 26;
        auto r = analyse(audio, o);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("macOS 27") != std::string::npos);
        CHECK(r.error().reason.find("26") != std::string::npos);
    }
    SECTION("a non-zero exit carries the helper's own message") {
        auto r = analyse(audio, optionsFor(fakeHelper(dir, "echo 'apple_music: cannot read the file' >&2\nexit 1")));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("exit 1") != std::string::npos);
        CHECK(r.error().reason.find("cannot read the file") != std::string::npos);
    }
    SECTION("killed by a signal") {
        auto r = analyse(audio, optionsFor(fakeHelper(dir, "kill -SEGV $$")));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("exit") != std::string::npos);
    }
    SECTION("output that is not JSON") {
        auto r = analyse(audio, optionsFor(fakeHelper(dir, "echo 'this is not json'")));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("JSON") != std::string::npos);
    }
    SECTION("no output at all") {
        auto r = analyse(audio, optionsFor(fakeHelper(dir, "exit 0")));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("JSON") != std::string::npos);
    }
    SECTION("JSON that is not the helper's") {
        auto r = analyse(audio, optionsFor(fakeHelper(dir, printing(R"({"hello":"world"})"))));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("not the Apple music helper's") != std::string::npos);
    }
    SECTION("a newer format than this build reads") {
        auto r = analyse(audio, optionsFor(fakeHelper(dir, printing(R"({"format":"avgen-apple-music","version":9})"))));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("version") != std::string::npos);
    }
    SECTION("sections that make no sense are refused whole") {
        const std::string bad = R"({"format":"avgen-apple-music","version":1,"sections":[{"start":10.0,"end":5.0}]})";
        auto r = analyse(audio, optionsFor(fakeHelper(dir, printing(bad))));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("section") != std::string::npos);
    }
    SECTION("a field of the wrong type is a bad answer, never a throw") {
        const std::string bad = R"({"format":"avgen-apple-music","version":1,"sections":"none","beats":[0.5,"x"]})";
        auto r = analyse(audio, optionsFor(fakeHelper(dir, printing(bad))));
        REQUIRE_FALSE(r.has_value());
    }
    SECTION("a helper that never finishes is stopped at the timeout") {
        Options o = optionsFor(fakeHelper(dir, "sleep 30"));
        o.timeoutSeconds = 0.4;
        const auto begun = std::chrono::steady_clock::now();
        auto r = analyse(audio, o);
        const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - begun).count();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("timed out") != std::string::npos);
        CHECK_FALSE(r.error().cancelled);
        CHECK(took < 10.0);
    }
    SECTION("a runner that cannot start the helper") {
        Options o = optionsFor(fakeHelper(dir, printing(kGood)));
        o.runner = [](const std::vector<std::string>&, const fs::path&, const std::atomic<bool>*, double)
            -> avgen::Result<ChildResult> { return avgen::fail("cannot start: Operation not permitted"); };
        auto r = analyse(audio, o);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().reason.find("Operation not permitted") != std::string::npos);
    }
}

TEST_CASE("Apple music: a cancel stops the helper and is not a fault", "[apple_music][music]") {
    const fs::path dir = scratch("apple-cancel");
    Options o = optionsFor(fakeHelper(dir, "sleep 30"));
    std::atomic<bool> stop{false};
    RunControl control;
    control.cancel = &stop;
    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        stop = true;
    });
    const auto begun = std::chrono::steady_clock::now();
    auto r = analyse(dir / "a.wav", o, control);
    later.join();
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - begun).count();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().cancelled);
    CHECK(took < 10.0);

    std::atomic<bool> already{true};
    RunControl first;
    first.cancel = &already;
    auto r2 = analyse(dir / "a.wav", optionsFor(fakeHelper(dir, printing(kGood))), first);
    REQUIRE_FALSE(r2.has_value());
    CHECK(r2.error().cancelled);
}

TEST_CASE("Apple music: the timeout grows with the song and is bounded", "[apple_music][music]") {
    // Measured on 1070 runs: median 3 s, worst 41 s for a 12 minute song, at most 0.10 s per second of song (0.13 with
    // the machine busy).
    CHECK(timeoutFor(0.0) == Approx(120.0));
    CHECK(timeoutFor(60.0) == Approx(120.0));
    CHECK(timeoutFor(724.0) == Approx(60.0 + 0.5 * 724.0));
    CHECK(timeoutFor(724.0) > 9.0 * 41.3);
    CHECK(timeoutFor(240.0) > 3.0 * 0.13 * 240.0);
    CHECK(timeoutFor(100000.0) == Approx(1800.0));
    CHECK(timeoutFor(-5.0) == Approx(120.0));
}

TEST_CASE("Apple music: the helper is found beside the app, or not at all", "[apple_music][music]") {
    const fs::path dir = scratch("apple-find");
    CHECK_FALSE(locateHelper(dir).has_value());
    fakeHelper(dir, "exit 0");
    fs::rename(dir / "fake_apple_music", dir / kHelperName);
    auto found = locateHelper(dir);
    REQUIRE(found.has_value());
    CHECK(found->filename() == kHelperName);
    // not executable: not usable
    ::chmod((dir / kHelperName).c_str(), 0644);
    CHECK_FALSE(locateHelper(dir).has_value());
}

TEST_CASE("Apple music: the machine's macOS major version is read", "[apple_music][music]") {
    CHECK(macOsMajorVersion() >= 13);
}
