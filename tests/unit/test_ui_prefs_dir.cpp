// ADR-2260: AVGEN_PREFS_DIR isolates every run of the app from the person's own preferences. What is checked: an unset
// or empty override means "use the person's folder", a set one is made absolute and created, and one that cannot be
// used gives NO folder rather than quietly falling back to the person's.

#include "platform/preferences_path.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
using avgen::platform::preferencesOverride;

TEST_CASE("AVGEN_PREFS_DIR: unset or empty means the person's own folder", "[ui][prefs]") {
    CHECK_FALSE(preferencesOverride(nullptr).has_value());
    CHECK_FALSE(preferencesOverride("").has_value());
    CHECK(std::string(avgen::platform::kPrefsDirEnv) == "AVGEN_PREFS_DIR");
}

TEST_CASE("AVGEN_PREFS_DIR: a set folder is used, made absolute and created", "[ui][prefs]") {
    const fs::path base = fs::temp_directory_path() / ("avgen-prefs-" + std::to_string(getpid()));
    fs::remove_all(base);
    const fs::path wanted = base / "nested" / "prefs";
    const auto got = preferencesOverride(wanted.string().c_str());
    REQUIRE(got.has_value());
    CHECK(*got == wanted.lexically_normal());
    CHECK(fs::is_directory(*got));

    SECTION("a relative override is made absolute against the working directory, once") {
        const fs::path cwd = fs::current_path();
        fs::current_path(base);
        const auto rel = preferencesOverride("rel-prefs");
        fs::current_path(cwd);
        REQUIRE(rel.has_value());
        CHECK(rel->is_absolute());
        CHECK(fs::is_directory(base / "rel-prefs"));
    }
    SECTION("an override naming a file is unusable: no folder at all, never the person's") {
        const fs::path file = base / "a-file";
        std::ofstream(file) << "x";
        const auto bad = preferencesOverride(file.string().c_str());
        REQUIRE(bad.has_value());
        CHECK(bad->empty());
    }
    fs::remove_all(base);
}
