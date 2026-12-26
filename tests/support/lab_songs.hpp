#pragma once

// The Music Lab's generated songs (tools/music_lab/generate/make_songs.py, eight songs whose every event is written by
// the generator). AVGEN_MUSIC_LAB_SONGS names a folder that holds them already; without it the first case that needs a
// song generates that song into this process's temporary folder (a few seconds, a few hundred megabytes, gone when the
// process ends), so CI runs these cases too. With no Python 3 or no numpy the case SKIPs with the reason.

#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>

namespace avgen::testsupport {

inline const std::filesystem::path& requireLabSong(const std::string& id) {
    static std::map<std::string, std::filesystem::path> made;
    if (const auto it = made.find(id); it != made.end()) {
        return it->second;
    }
    std::error_code ec;
    if (const char* env = std::getenv("AVGEN_MUSIC_LAB_SONGS"); env != nullptr && *env != '\0') {
        const auto dir = std::filesystem::path(env) / id;
        INFO("AVGEN_MUSIC_LAB_SONGS is set but holds no " << id);
        REQUIRE(std::filesystem::exists(dir / "truth.json", ec)); // asked for by name: missing is a failure, not a skip
        return made.emplace(id, dir).first->second;
    }
    // Removed with the process: the temporary folder itself is not, and eight songs are 1.8 GB.
    struct Folder {
        std::filesystem::path path = processTempDir() / "lab-songs";
        ~Folder() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    };
    static const Folder folder;
    const auto& root = folder.path;
#ifdef AVGEN_SOURCE_DIR
    const auto script = std::filesystem::path(AVGEN_SOURCE_DIR) / "tools" / "music_lab" / "generate" / "make_songs.py";
    const std::string python = "python3";
    if (std::system((python + " -c \"import numpy\"").c_str()) != 0) {
        SKIP("the generated songs need python3 with numpy (tools/ci/requirements.txt), or AVGEN_MUSIC_LAB_SONGS");
    }
    const std::string command = python + " \"" + script.string() + "\" --out \"" + root.string() + "\" --only " + id;
    INFO(command);
    REQUIRE(std::system(command.c_str()) == 0); // the generator itself broke: a failure
#endif
    REQUIRE(std::filesystem::exists(root / id / "truth.json", ec));
    return made.emplace(id, root / id).first->second;
}

} // namespace avgen::testsupport
