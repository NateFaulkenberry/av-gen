#pragma once

// A private copy of the repository's folder layout, for tests that must write a scene or project file NEXT TO the
// shipped ones (a scene names its entity profiles, meshes and audio by relative path, and `Composition::fromJson`
// has no base to resolve them against).
//
// Writing the scratch file into tests/fixtures/landscape itself made it visible to every other process: the D5 sweep
// (test_api_documents.cpp) enumerates examples/ recursively, and a sharded run found `_defect-900001-p.json` listed
// and then gone. The same files, left behind by a killed run, were committed by accident.
//
// ScratchWorld builds `<tmp>/<unique>/` as a shadow of the source tree: every top-level entry is a symlink back to
// the repository, except `examples/`, whose entries are symlinks too, except `tests/fixtures/landscape/`, which is a real
// folder holding a symlink per original entry plus whatever the test writes. Relative references (`../entities`,
// `../../assets`) resolve exactly as they do in the repository, and nothing the test writes reaches the checkout.
// Removing the shadow removes the symlinks, never their targets.

#include <atomic>
#include <filesystem>
#include <string>
#include <system_error>

#include <unistd.h>

namespace avgen::testsupport {

class ScratchWorld {
public:
    explicit ScratchWorld(const std::filesystem::path& sourceRoot) {
        namespace fs = std::filesystem;
        static std::atomic<int> counter{0};
        root_ = fs::temp_directory_path() /
                ("avgen_scratchworld_" + std::to_string(::getpid()) + "_" + std::to_string(counter++));
        std::error_code ec;
        fs::remove_all(root_, ec);
        fs::create_directories(root_ / "tests" / "fixtures" / "landscape");
        link(sourceRoot, root_, "tests/fixtures");
        link(sourceRoot / "tests/fixtures", root_ / "tests/fixtures", "world");
        link(sourceRoot / "tests" / "fixtures" / "landscape", root_ / "tests" / "fixtures" / "landscape", "");
        world_ = root_ / "tests" / "fixtures" / "landscape";
    }
    ScratchWorld(const ScratchWorld&) = delete;
    ScratchWorld& operator=(const ScratchWorld&) = delete;
    ~ScratchWorld() {
        std::error_code ec;
        std::filesystem::remove_all(root_, ec); // symlinks are removed, never followed
    }

    // The shadow of tests/fixtures/landscape: read the shipped files through it, write scratch files into it.
    const std::filesystem::path& worldDir() const { return world_; }

private:
    // A symlink in `into` for each entry of `from` (but `skip`, which the caller makes a real folder).
    static void link(const std::filesystem::path& from, const std::filesystem::path& into, const std::string& skip) {
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(from, ec)) {
            const std::string name = e.path().filename().string();
            if (name == skip) {
                continue;
            }
            std::filesystem::create_symlink(e.path(), into / name, ec);
        }
    }

    std::filesystem::path root_;
    std::filesystem::path world_;
};

} // namespace avgen::testsupport
