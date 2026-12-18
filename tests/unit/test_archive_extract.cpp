// ADR-3088: unpacking an attached archive. Every archive here is built byte by byte at test time
// (support/archive_builder.hpp): zip-slip, absolute paths, links, devices, a bomb, too many entries, case collisions.

#include "assets/archive_extract.hpp"
#include "support/archive_builder.hpp"
#include "ui/workspace/create_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>

#include <sys/stat.h>

using namespace avgen;
namespace fs = std::filesystem;
using test::ArchiveEntry;

namespace {

struct Scratch {
    fs::path root;
    Scratch() {
        std::random_device rd;
        root = fs::canonical(fs::temp_directory_path()) / ("avgen-unpack-" + std::to_string(rd()));
        fs::create_directories(root / "in");
        fs::create_directories(root / "out");
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    fs::path archive(const std::string& name, const std::string& bytes) const {
        const fs::path p = root / "in" / name;
        test::writeBytes(p, bytes);
        return p;
    }
    // Nothing at all left in out/: no destination and no hidden temporary folder.
    [[nodiscard]] bool outEmpty() const { return fs::is_empty(root / "out"); }
};

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

} // namespace

TEST_CASE("Archives: what is one, and its folder's name", "[assets][archive][adr3088]") {
    for (const char* yes : {"a.zip", "A.ZIP", "a.tar", "a.tar.gz", "a.tgz", "a.tar.bz2", "a.tbz2", "a.7z", "a.rar"}) {
        INFO(yes);
        CHECK(assets::isArchiveFile(yes));
    }
    for (const char* no : {"a.gz", "a.txt", "zip", ".zip", "a.glb", "a.zipx"}) {
        INFO(no);
        CHECK_FALSE(assets::isArchiveFile(no));
    }
    CHECK(assets::archiveStem("refs.tar.gz") == "refs");
    CHECK(assets::archiveStem("Mood Board.ZIP") == "Mood Board");
    CHECK(assets::archiveStem("x.tgz") == "x");
    CHECK(assets::archiveStem("v1.2.7z") == "v1.2");
    CHECK_FALSE(assets::archiveLibraryVersion().empty());
}

TEST_CASE("Archives: a good zip and a good tar.gz unpack, links and devices skipped, no executable bit",
          "[assets][archive][adr3088]") {
    Scratch s;
    const fs::path zip = s.archive("pack.zip", test::makeZip({{"board/", "", '5'},
                                                              {"board/a.png", "PNGDATA"},
                                                              {"notes.txt", std::string(5000, 'n'), '0', 0644, true},
                                                              {"run.sh", "#!/bin/sh\n", '0', 0755},
                                                              {"escape", "/Users", '2'},
                                                              {"__MACOSX/._notes.txt", "meta"},
                                                              {"board/.DS_Store", "ds"}}));
    auto r = assets::unpackArchive(zip, s.root / "out" / "pack");
    REQUIRE(r.has_value());
    CHECK(r->files == std::vector<fs::path>{"board/a.png", "notes.txt", "run.sh"});
    CHECK(slurp(s.root / "out/pack/notes.txt") == std::string(5000, 'n'));
    CHECK_FALSE(fs::exists(fs::symlink_status(s.root / "out/pack/escape")));
    CHECK_FALSE(fs::exists(s.root / "out/pack/__MACOSX"));
    struct stat st {};
    REQUIRE(::stat((s.root / "out/pack/run.sh").c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0644);
    for (const auto& k : r->skipped) {
        UNSCOPED_INFO(k.name << ": " << k.why);
    }
    // The system libarchive's zip reader takes a __MACOSX/._x AppleDouble entry as x's own metadata and never hands it
    // over as an entry; Studio never applies metadata, so it is simply gone (and is not in `files` above).
    REQUIRE(r->skipped.size() == 2);
    CHECK(r->skipped[0].why == "a symbolic link");
    CHECK(r->skipped[1].why == "macOS metadata");

    const fs::path tgz = s.archive("t.tar.gz", test::gzip(test::makeTar({{"dir/", "", '5'},
                                                                         {"dir/f.txt", "tar file"},
                                                                         {"hard", "dir/f.txt", '1'},
                                                                         {"sym", "/etc/passwd", '2'},
                                                                         {"dev", "", '3'},
                                                                         {"fifo", "", '6'}})));
    auto t = assets::unpackArchive(tgz, s.root / "out" / "t");
    REQUIRE(t.has_value());
    CHECK(t->files == std::vector<fs::path>{"dir/f.txt"});
    CHECK(slurp(s.root / "out/t/dir/f.txt") == "tar file");
    REQUIRE(t->skipped.size() == 4);
    CHECK(t->skipped[0].why == "a hard link");
    CHECK(t->skipped[1].why == "a symbolic link");
    CHECK(t->skipped[2].why == "a device or special file");
    CHECK(t->skipped[3].why == "a device or special file");
    for (const char* n : {"hard", "sym", "dev", "fifo"}) {
        CHECK_FALSE(fs::exists(fs::symlink_status(s.root / "out/t" / n)));
    }
}

TEST_CASE("Archives: zip-slip, absolute paths and drive letters refuse the whole archive, leaving nothing",
          "[assets][archive][adr3088]") {
    Scratch s;
    const std::vector<std::pair<std::string, std::string>> bad{
        {"../evil.txt", "climbs out"},       {"a/../../evil.txt", "climbs out"}, {"a/b/../../../x", "climbs out"},
        {"/etc/evil", "absolute path"},      {"//evil", "absolute path"},       {"C:/evil.txt", "absolute path"},
        {"..\\..\\evil.txt", "climbs out"}, {"ok/..", "climbs out"}};
    for (const auto& [name, why] : bad) {
        INFO(name);
        const fs::path zip = s.archive("slip.zip", test::makeZip({{"fine.txt", "fine"}, {name, "evil"}}));
        auto r = assets::unpackArchive(zip, s.root / "out" / "slip");
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().message.find("slip.zip was not unpacked") != std::string::npos);
        CHECK(r.error().message.find(why) != std::string::npos);
        CHECK(s.outEmpty()); // not even fine.txt, and no temporary folder
        CHECK_FALSE(fs::exists(s.root / "evil.txt"));
        CHECK_FALSE(fs::exists(s.root / "in" / "evil.txt"));
    }
    // The same in a tar.
    const fs::path tar = s.archive("slip.tar", test::makeTar({{"ok.txt", "ok"}, {"../../evil.txt", "evil"}}));
    CHECK_FALSE(assets::unpackArchive(tar, s.root / "out" / "slip").has_value());
    CHECK(s.outEmpty());
}

TEST_CASE("Archives: a bomb, too many entries, a too-large file or a password refuses it, leaving nothing",
          "[assets][archive][adr3088]") {
    Scratch s;
    SECTION("ratio: 64 MiB of zeros deflates to a few KB") {
        const fs::path zip = s.archive("bomb.zip", test::makeZip({{"zeros.bin", std::string(64u << 20, '\0'), '0', 0644, true}}));
        REQUIRE(fs::file_size(zip) < (1u << 20));
        auto r = assets::unpackArchive(zip, s.root / "out" / "bomb");
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().message.find("times its own size") != std::string::npos);
        CHECK(s.outEmpty());
    }
    SECTION("the total, counted on what is written even when the header understates it") {
        assets::ArchiveLimits small;
        small.maxTotalBytes = 1000;
        small.ratioFloorBytes = 1u << 30;
        const fs::path zip = s.archive("big.zip", test::makeZip({{"a", std::string(600, 'a')}, {"b", std::string(600, 'b')}}));
        auto r = assets::unpackArchive(zip, s.root / "out" / "big", small);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().message.find("more than") != std::string::npos);
        CHECK(s.outEmpty());
    }
    SECTION("one file over its limit") {
        assets::ArchiveLimits small;
        small.maxFileBytes = 100;
        const fs::path zip = s.archive("one.zip", test::makeZip({{"a", std::string(101, 'a')}}));
        CHECK_FALSE(assets::unpackArchive(zip, s.root / "out" / "one", small).has_value());
        CHECK(s.outEmpty());
    }
    SECTION("too many entries (skipped ones count)") {
        assets::ArchiveLimits small;
        small.maxEntries = 50;
        std::vector<ArchiveEntry> many;
        for (int i = 0; i < 51; ++i) {
            many.push_back({"f" + std::to_string(i), "x", i % 2 == 0 ? '0' : '2'});
        }
        auto r = assets::unpackArchive(s.archive("many.tar", test::makeTar(many)), s.root / "out" / "many", small);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().message.find("more than 50 entries") != std::string::npos);
        CHECK(s.outEmpty());
        // The default allows 10,000.
        CHECK(assets::ArchiveLimits{}.maxEntries == 10'000);
    }
    SECTION("password-protected") {
        auto r = assets::unpackArchive(s.archive("locked.zip", test::makeZip({{"secret.txt", "xxxxxxxxxxxxxxxx", '0', 0644, false, true}})),
                                       s.root / "out" / "locked");
        REQUIRE_FALSE(r.has_value());
        CHECK(s.outEmpty());
    }
    SECTION("damaged, or not an archive at all") {
        CHECK_FALSE(assets::unpackArchive(s.archive("junk.zip", "this is not a zip"), s.root / "out" / "junk").has_value());
        CHECK_FALSE(assets::unpackArchive(s.archive("notes.txt", "text"), s.root / "out" / "notes").has_value());
        CHECK(s.outEmpty());
    }
    SECTION("cancelled") {
        std::atomic<bool> cancel{true};
        CHECK_FALSE(assets::unpackArchive(s.archive("c.zip", test::makeZip({{"a", "a"}})), s.root / "out" / "c", {}, &cancel)
                        .has_value());
        CHECK(s.outEmpty());
    }
}

TEST_CASE("Archives: case and Unicode collisions keep both; odd names made safe; the destination is never overwritten",
          "[assets][archive][adr3088]") {
    Scratch s;
    const std::string nfd = "Cafe\xCC\x81.txt"; // "Café" decomposed
    const std::string nfc = "Caf\xC3\xA9.txt";  // "Café" composed
    const fs::path zip = s.archive("names.zip", test::makeZip({{"Readme.txt", "1"},
                                                               {"README.TXT", "2"},
                                                               {"readme.txt", "3"},
                                                               {"Dir/a.txt", "da"},
                                                               {"dir/b.txt", "db"},
                                                               {nfd, "nfd"},
                                                               {nfc, "nfc"},
                                                               {"col:on\x01.txt", "c"},
                                                               {"./dot/./x.txt", "x"}}));
    auto r = assets::unpackArchive(zip, s.root / "out" / "names");
    REQUIRE(r.has_value());
    const fs::path o = s.root / "out" / "names";
    CHECK(r->files == std::vector<fs::path>{"Readme.txt", "README-2.TXT", "readme-3.txt", "Dir/a.txt", "Dir/b.txt", nfc,
                                            "Caf\xC3\xA9-2.txt", "col_on_.txt", "dot/x.txt"});
    CHECK(slurp(o / "Readme.txt") == "1");
    CHECK(slurp(o / "README-2.TXT") == "2");
    CHECK(slurp(o / "readme-3.txt") == "3");
    CHECK(slurp(o / "Dir" / "b.txt") == "db"); // folders that differ by case are one folder
    CHECK(slurp(o / nfc) == "nfd");
    CHECK(slurp(o / "Caf\xC3\xA9-2.txt") == "nfc");
    CHECK(r->renamed == 3);

    // The destination exists: refused, and what is there is untouched.
    auto again = assets::unpackArchive(zip, o);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().message.find("already there") != std::string::npos);
    CHECK(slurp(o / "Readme.txt") == "1");
}

TEST_CASE("Archives: a 7z made by the system's bsdtar unpacks too", "[assets][archive][adr3088]") {
    Scratch s;
    if (!fs::exists("/usr/bin/tar")) {
        SKIP("no /usr/bin/tar to make a 7z with");
    }
    test::writeBytes(s.root / "src" / "inner" / "x.txt", "seven");
    const std::string cmd = "cd '" + (s.root / "src").string() + "' && /usr/bin/tar --format 7zip -cf '" +
                            (s.root / "in" / "s.7z").string() + "' inner 2>/dev/null";
    if (std::system(cmd.c_str()) != 0) {
        SKIP("this tar cannot write 7z");
    }
    auto r = assets::unpackArchive(s.root / "in" / "s.7z", s.root / "out" / "s");
    REQUIRE(r.has_value());
    CHECK(slurp(s.root / "out/s/inner/x.txt") == "seven");
}

TEST_CASE("Create's attach: an archive is copied into references/ and unpacked beside it; again, numbered",
          "[ui][create][archive][adr3088]") {
    Scratch s;
    const fs::path project = s.root / "project";
    fs::create_directories(project);
    const fs::path zip = s.archive("Mood Board.zip", test::makeZip({{"a.png", "png"}, {"b/c.txt", "c"}}));
    auto first = ui::workspace::unpackReference(zip, project);
    REQUIRE(first.has_value());
    CHECK(first->archiveCopy == project / "references" / "Mood Board.zip");
    CHECK(first->folder == project / "references" / "Mood Board");
    CHECK(first->files == std::vector<std::string>{"references/Mood Board/a.png", "references/Mood Board/b/c.txt"});
    auto second = ui::workspace::unpackReference(zip, project);
    REQUIRE(second.has_value());
    CHECK(second->archiveCopy == project / "references" / "Mood Board-2.zip");
    CHECK(second->folder == project / "references" / "Mood Board-2");
    CHECK(slurp(project / "references/Mood Board/b/c.txt") == "c");
    CHECK(ui::workspace::archiveAttachmentText(*first, project) ==
          "references/Mood Board.zip, unpacked into references/Mood Board/: references/Mood Board/a.png, "
          "references/Mood Board/b/c.txt");

    // A refused archive leaves neither its copy nor a folder behind.
    const fs::path slip = s.archive("slip.zip", test::makeZip({{"../x", "x"}}));
    auto refused = ui::workspace::unpackReference(slip, project);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message.find("climbs out") != std::string::npos);
    CHECK_FALSE(fs::exists(project / "references" / "slip.zip"));
    CHECK_FALSE(fs::exists(project / "references" / "slip"));

    // A long list is cut, saying how many more there are.
    std::vector<ArchiveEntry> lots;
    for (int i = 0; i < 60; ++i) {
        lots.push_back({"f" + std::to_string(i) + ".txt", "x"});
    }
    auto big = ui::workspace::unpackReference(s.archive("lots.zip", test::makeZip(lots)), project);
    REQUIRE(big.has_value());
    const std::string text = ui::workspace::archiveAttachmentText(*big, project);
    CHECK(text.find("references/lots/f39.txt") != std::string::npos);
    CHECK(text.find("references/lots/f40.txt") == std::string::npos);
    CHECK(text.find("and 20 more in references/lots/") != std::string::npos);
}
