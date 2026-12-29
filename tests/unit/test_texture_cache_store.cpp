// ADR-3385: the one folder prepared textures are kept in, on temporary folders.
#include "assets/texture_cache_store.hpp"
#include "assets/texture_compression.hpp"

#include <catch2/catch_test_macros.hpp>

#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <fstream>
#include <iterator>
#include <string>

using namespace avgen;
namespace fs = std::filesystem;

namespace {
struct Folder {
    fs::path base, project, shared;
    Folder() {
        std::string name = (fs::temp_directory_path() / "avgen-textures-XXXXXX").string();
        base = fs::weakly_canonical(::mkdtemp(name.data()));
        project = base / "cave";
        shared = assets::sharedTextureCacheDir(base / "caches");
        fs::create_directories(assets::projectTextureCacheDir(project));
    }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
};
std::string name(char c) { return std::string(32, c) + ".astc"; }
void put(const fs::path& file, std::size_t bytes, int daysOld, char fill = 'x') {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << std::string(bytes, fill);
    fs::last_write_time(file, fs::file_time_type::clock::now() - std::chrono::hours(24 * daysOld));
}
} // namespace

TEST_CASE("a project's prepared textures move to the shared folder, and the project's folder goes", "[cleanup][texture-compression]") {
    const Folder f;
    const fs::path old = assets::projectTextureCacheDir(f.project);
    put(old / name('a'), 10, 1, 'p');
    put(old / name('b'), 10, 1, 'p');
    put(old / (name('c') + ".tmp123"), 10, 1);
    put(f.shared / name('b'), 10, 1, 's'); // another project had it
    SECTION("everything in it is the cache's") {
        REQUIRE(assets::retireProjectTextureCache(f.project, f.shared));
        CHECK_FALSE(fs::exists(old));
        CHECK(fs::exists(f.project / ".avgen"));
    }
    SECTION("a file that is not the cache's stays, and the folder with it") {
        put(old / "notes.txt", 5, 1);
        REQUIRE(assets::retireProjectTextureCache(f.project, f.shared));
        CHECK(fs::exists(old / "notes.txt"));
        CHECK_FALSE(fs::exists(old / name('a')));
    }
    SECTION("a folder that is a link is left alone") {
        fs::rename(old, f.base / "elsewhere");
        fs::create_directory_symlink(f.base / "elsewhere", old);
        REQUIRE(assets::retireProjectTextureCache(f.project, f.shared));
        CHECK(fs::exists(f.base / "elsewhere" / name('a')));
        return;
    }
    CHECK(fs::exists(f.shared / name('a')));
    std::ifstream in(f.shared / name('b'));
    CHECK(std::string(std::istreambuf_iterator<char>(in), {}) == std::string(10, 's'));
    CHECK_FALSE(fs::exists(f.shared / (name('c') + ".tmp123")));
}

TEST_CASE("the shared texture folder keeps within its size, the least recently used going first", "[cleanup][texture-compression]") {
    const Folder f;
    put(f.shared / name('a'), 400, 9);
    put(f.shared / name('b'), 400, 5);
    put(f.shared / name('c'), 400, 1);
    put(f.shared / "keep.txt", 5000, 30); // not this cache's
    put(f.shared / (name('d') + ".tmp99"), 50, 3);
    CHECK(assets::trimTextureCache(f.shared, 1200) == 50); // only what a write that was cut off left
    assets::noteTextureUsed(f.shared / name('a'));         // used now: the oldest is b
    CHECK(assets::trimTextureCache(f.shared, 1000) == 400);
    CHECK(fs::exists(f.shared / name('a')));
    CHECK_FALSE(fs::exists(f.shared / name('b')));
    CHECK(fs::exists(f.shared / name('c')));
    CHECK(fs::exists(f.shared / "keep.txt"));

    // While another copy tidies this one leaves it alone.
    const int fd = ::open((f.shared / ".tidying").c_str(), O_RDWR | O_CREAT, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(::flock(fd, LOCK_EX | LOCK_NB) == 0);
    CHECK(assets::trimTextureCache(f.shared, 100) == 0);
    ::close(fd);
    CHECK(assets::trimTextureCache(f.shared, 100) == 800);
}
