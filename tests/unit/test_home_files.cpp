// Home's pictures and whether the recent projects are there, without waiting for a disk (ADR-3453).

#include "assets/image.hpp"
#include "ui/studio/home_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace avgen;
using namespace avgen::ui::studio;
namespace fs = std::filesystem;

namespace {
struct Place {
    fs::path root = fs::temp_directory_path() / ("avgen_home_files_" + std::to_string(::getpid()));
    Place() {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~Place() { fs::remove_all(root); }
    Place(const Place&) = delete;
    Place& operator=(const Place&) = delete;
    [[nodiscard]] fs::path result(const char* name, std::uint8_t level) const {
        const fs::path p = root / name;
        REQUIRE(assets::writePng(p, 1280, 720, std::vector<std::uint8_t>(1280u * 720u * 4u, level)).has_value());
        return p;
    }
};
const std::chrono::seconds kLong(20);
std::uint8_t levelOf(const fs::path& file) {
    const auto image = assets::loadImage(file, true);
    REQUIRE(image.has_value());
    CHECK(image->width == HomeFiles::kWidth);
    CHECK(image->height == HomeFiles::kHeight);
    return static_cast<std::uint8_t>(image->data[0]);
}
} // namespace

TEST_CASE("Home keeps a small picture of a project, made again only from another result", "[studio][home][home-files]") {
    const Place at;
    const fs::path project = at.root / "Night Harbour" / "Night Harbour.json";
    HomeFiles files(at.root / "pictures");
    CHECK_FALSE(files.picture(project).has_value());
    REQUIRE(files.waitIdle(kLong));
    CHECK_FALSE(files.picture(project).has_value()); // none was ever made
    CHECK_FALSE(fs::exists(at.root / "pictures"));   // ... and looking makes nothing

    files.keep(project, at.result("a.png", 40), "1");
    REQUIRE(files.waitIdle(kLong));
    const auto first = files.picture(project);
    REQUIRE(first.has_value());
    CHECK(levelOf(first->file) == 40);

    (void)at.result("a.png", 90);
    files.keep(project, at.root / "a.png", "1"); // the same one
    REQUIRE(files.waitIdle(kLong));
    CHECK(files.picture(project)->version == first->version);
    files.keep(project, at.root / "a.png", "2");
    REQUIRE(files.waitIdle(kLong));
    CHECK(files.picture(project)->version != first->version);
    CHECK(levelOf(first->file) == 90);

    files.keep(project, at.root / "not there.png", "3"); // the one it has stays
    REQUIRE(files.waitIdle(kLong));
    CHECK(files.picture(project).has_value());

    // The next start finds it, without a result.
    HomeFiles again(at.root / "pictures");
    CHECK_FALSE(again.picture(project).has_value());
    REQUIRE(again.waitIdle(kLong));
    CHECK(again.picture(project).has_value());
}

TEST_CASE("Home's picture goes with a project that is moved, and away with one that is removed", "[studio][home][home-files]") {
    const Place at;
    const fs::path a = at.root / "A" / "A.json";
    const fs::path b = at.root / "B" / "B.json";
    const fs::path other = at.root / "Other.json";
    HomeFiles files(at.root / "pictures");
    const fs::path result = at.result("a.png", 40);
    files.keep(a, result, "1");
    files.keep(other, result, "1");
    files.moved(a, b);
    REQUIRE(files.waitIdle(kLong));
    CHECK_FALSE(files.picture(a).has_value());
    REQUIRE(files.picture(b).has_value());
    CHECK(fs::exists(files.picture(b)->file));
    files.removed(b);
    REQUIRE(files.waitIdle(kLong));
    CHECK_FALSE(files.picture(b).has_value());
    CHECK_FALSE(fs::exists(files.fileFor(b)));

    std::ofstream(at.root / "pictures" / "mine.png") << "x"; // not one of these
    files.tidy({b});
    REQUIRE(files.waitIdle(kLong));
    CHECK_FALSE(fs::exists(files.fileFor(other)));
    CHECK(fs::exists(at.root / "pictures" / "mine.png"));
}

TEST_CASE("Home learns that a project is gone without waiting for the disk", "[studio][home][home-files]") {
    const Place at;
    const fs::path here = at.root / "here.json";
    std::ofstream(here) << "{}";
    HomeFiles files(at.root / "pictures");
    const app::RecentEntry one{here, {}};
    const app::RecentEntry gone{at.root / "gone.json", {}};
    CHECK(files.presence(gone) == app::RecentPresence::Present); // until it was looked for
    CHECK(files.presence(one) == app::RecentPresence::Present);
    files.pump();
    REQUIRE(files.waitIdle(kLong));
    CHECK(files.presence(gone) == app::RecentPresence::Missing);
    CHECK(files.presence(one) == app::RecentPresence::Present);
}
