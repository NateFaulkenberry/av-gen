// ADR-3454: what the splash says and when, which runs have one, and one preparation at a time.
#include "core/startup_state.hpp"

#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>
#include <unistd.h>
#include <filesystem>
#include <string>

using namespace avgen::startup;
namespace fs = std::filesystem;

namespace {
struct Folder {
    fs::path path;
    Folder() {
        std::string pattern = (fs::temp_directory_path() / "avgen-startup-XXXXXX").string();
        path = ::mkdtemp(pattern.data());
    }
    ~Folder() { fs::remove_all(path); }
};
} // namespace

TEST_CASE("the splash says Finishing installation only for a user's unfinished first start", "[adr3454][startup]") {
    const Folder f;
    const fs::path dir = f.path / "startup"; // not made yet
    const auto words = [&](bool cache) { return std::string(splashWords(readMarks(dir, "1|a"), cache)); };
    CHECK(words(false) == "Finishing installation"); // nothing was ever done
    CHECK(words(true) == "Loading");                 // in use since before the marks
    markStarted(dir);
    CHECK(words(true) == "Finishing installation");  // cut short, with part of a cache
    markDone(dir, "1|a");
    CHECK(words(true) == "Loading");
    markStarted(dir);
    CHECK(words(false) == "Loading"); // a later start, an update, or a cache cleared away: never again
    CHECK(std::string(splashWords(readMarks(dir, "2|a"), false)) == "Loading");
}

TEST_CASE("only a start that is prepared waits before it shows the splash", "[adr3454][startup]") {
    const Folder f;
    CHECK(splashDelay(readMarks(f.path, "1|a")) == 0.0);
    markStarted(f.path);
    CHECK(splashDelay(readMarks(f.path, "1|a")) == 0.0);
    markDone(f.path, "1|a");
    CHECK(splashDelay(readMarks(f.path, "1|a")) == kSplashDelayPrepared);
    CHECK(splashDelay(readMarks(f.path, "2|a")) == 0.0); // another build
}

TEST_CASE("only a person opening Studio sees a splash", "[adr3454][startup]") {
    CHECK(showsSplash({}));
    CHECK_FALSE(showsSplash({.headless = true}));
    CHECK_FALSE(showsSplash({.render = true}));
    CHECK_FALSE(showsSplash({.frameCount = true}));
    CHECK_FALSE(showsSplash({.scripted = true}));
    CHECK_FALSE(showsSplash({.measuring = true}));
    CHECK_FALSE(showsSplash({.assistant = true}));
}

TEST_CASE("one preparation at a time, and its progress can be read", "[adr3454][startup]") {
    const Folder f;
    CHECK_FALSE(readShare(f.path).has_value());
    {
        auto first = Lock::tryAcquire(f.path);
        REQUIRE(first.has_value());
        CHECK_FALSE(Lock::tryAcquire(f.path).has_value());
        writeShare(f.path, 0.25);
        REQUIRE(readShare(f.path).has_value());
        CHECK(*readShare(f.path) == 0.25);
        clearShare(f.path);
        CHECK_FALSE(readShare(f.path).has_value());
    }
    CHECK(Lock::tryAcquire(f.path).has_value()); // let go
}

TEST_CASE("a start that fails is said in plain words, with nothing from inside the program", "[adr3454][startup]") {
    const std::string missing = failureSentence("shader 'output_map.wgsl' not found in search directories:\n  /Users/x/a");
    CHECK(missing == "A part of the app is missing. Install AV Gen again.");
    const std::string graphics = failureSentence("no suitable GPU adapter: /var/x");
    CHECK(graphics == "This Mac's graphics could not be started. Restart the Mac, then open AV Gen again.");
    const std::string other = failureSentence("layout.json: parse error at byte 3");
    CHECK(other == "Something went wrong while it was loading. The log says what.");
}
