// ADR-3422, ADR-3423: when the agents can't work in a project's folder, and what Cmd+V does with the clipboard. The
// decisions on their own; the message box with real input is tests/rendering/test_ui_chat_access_input.cpp. Nothing here
// reads or writes this computer's clipboard.

#include "ai/file_access.hpp"
#include "assets/image.hpp"
#include "platform/pasteboard.hpp"
#include "ui/workspace/create_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
namespace ws = avgen::ui::workspace;
namespace fs = std::filesystem;

namespace {

struct Folder {
    fs::path root;
    explicit Folder(const std::string& name)
        : root(fs::temp_directory_path() / ("avgen-chat-access-" + name + "-" + std::to_string(::getpid()))) {
        fs::remove_all(root);
        fs::create_directories(root);
        root = fs::canonical(root);
    }
    ~Folder() {
        std::error_code ec;
        fs::permissions(root, fs::perms::owner_all, fs::perm_options::add, ec);
        fs::remove_all(root, ec);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
};

std::vector<std::uint8_t> read(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<std::uint8_t> png(const Folder& f, std::uint32_t w = 4, std::uint32_t h = 3) {
    const fs::path file = f.root / "source.png";
    const std::vector<std::uint8_t> rgba(std::size_t(w) * h * 4, 200);
    REQUIRE(assets::writePng(file, w, h, rgba).has_value());
    return read(file);
}

} // namespace

TEST_CASE("The agents are said to be unable to work for a moved, closed or unwritable folder", "[unit][chat-access]") {
    ws::ProjectAccessFacts f;
    CHECK(ws::agentAccessFor(f).blocked.empty());
    CHECK_FALSE(ws::agentAccessFor(f).offerSaveCopy);

    f.readOnly = true;
    CHECK(ws::agentAccessFor(f).blocked == "The agents can't work here: this folder can't be changed.");
    CHECK(ws::agentAccessFor(f).offerSaveCopy);
    f.closed = true;
    CHECK(ws::agentAccessFor(f).blocked == "The agents can't work here: AV Gen keeps them out of this folder.");
    CHECK(ws::agentAccessFor(f).offerSaveCopy);
    f.gone = true;
    CHECK(ws::agentAccessFor(f).blocked == "The agents can't work here: this project was moved or deleted.");
    CHECK(ws::agentAccessFor(f).offerSaveCopy);
    // AV Gen is going to follow the move by itself: no copy is offered, and the line says what it waits for.
    f.followsWhen = "the render ends";
    CHECK(ws::agentAccessFor(f).blocked == "The agents can't work here until the render ends: this project was moved.");
    CHECK_FALSE(ws::agentAccessFor(f).offerSaveCopy);
}

TEST_CASE("Send is held, with the reason, while the agents can't work here", "[unit][chat-access]") {
    ws::ComposerFacts f;
    f.projectOpen = f.hasText = f.signedIn = true;
    REQUIRE(ws::sendGate(f).enabled());
    f.blocked = "The agents can't work here: this folder can't be changed.";
    CHECK_FALSE(ws::sendGate(f).enabled());
    CHECK(ws::sendGate(f).reason == f.blocked);
}

TEST_CASE("A folder is closed to the agents when it is in a closed place, by name or through a link", "[unit][chat-access][security]") {
    Folder f("closed");
    ai::FileAccessEnv env;
    env.home = env.accountHome = f.root / "home";
    env.prefsDir = f.root / "prefs";
    fs::create_directories(env.home / ".ssh" / "project");
    fs::create_directories(env.home / "Documents" / "project");
    CHECK(ws::folderClosedToAgents(env.home / ".ssh" / "project", env));
    CHECK(ws::folderClosedToAgents(env.home / ".ssh", env));
    CHECK_FALSE(ws::folderClosedToAgents(env.home / "Documents" / "project", env));
    fs::create_directory_symlink(env.home / ".ssh" / "project", env.home / "Documents" / "innocent");
    CHECK(ws::folderClosedToAgents(env.home / "Documents" / "innocent", env));
}

TEST_CASE("Outside files are counted only when the agents could not read them anyway", "[unit][chat-access]") {
    CHECK(ws::outsideFilesLine(0).empty());
    CHECK(ws::outsideFilesLine(1) == "1 file is outside this project, so the agents may not be able to open it.");
    CHECK(ws::outsideFilesLine(3) == "3 files are outside this project, so the agents may not be able to open them.");

    Folder f("outside");
    fs::create_directories(f.root / "shelf");
    fs::create_directories(f.root / "shelfless");
    const std::vector<ws::OutsideFile> listed{{f.root / "shelf" / "readable.wav", true},
                                              {f.root / "shelfless" / "sky.hdr", false},
                                              {f.root / "elsewhere.wav", true}};
    ws::AgentAccess a = ws::withOutsideFiles({}, listed, 3, {f.root / "shelf"});
    CHECK(a.outside == 2); // "shelfless" is not inside "shelf"
    CHECK(a.importable);
    a = ws::withOutsideFiles({}, {listed[0], listed[1]}, 2, {f.root / "shelf"});
    CHECK(a.outside == 1);
    CHECK_FALSE(a.importable); // only what Import into Project brings in gets the button
    // More than the list holds: what is not listed is counted.
    CHECK(ws::withOutsideFiles({}, listed, 60, {f.root / "shelf"}).outside == 59);
}

TEST_CASE("Cmd+V takes a picture or words, as macOS puts them on the clipboard", "[unit][chat-access][paste]") {
    using K = ws::PasteKind;
    const auto kind = [](std::vector<fs::path> files, std::string text, bool picture, std::string urlName = {}) {
        platform::PasteboardContents c;
        c.files = std::move(files);
        c.text = std::move(text);
        c.picture = picture;
        c.urlName = std::move(urlName);
        return ws::pasteKind(c);
    };
    CHECK(kind({}, "", false) == K::Text);
    CHECK(kind({}, "make it blue", false) == K::Text);
    CHECK(kind({}, "", true) == K::Picture);                                   // a screenshot; Safari's Copy Image
    CHECK(kind({}, "https://example.com/a.png", true) == K::Picture);          // a browser that adds the address
    CHECK(kind({}, "  data:image/png;base64,AAAA\n", true) == K::Picture);
    CHECK(kind({}, "a.png", true, "a.png") == K::Picture);                     // ... or the address's name
    CHECK(kind({}, "a heading and some words", true) == K::Text);              // words were selected
    CHECK(kind({}, "see https://example.com/a.png", true) == K::Text);
    CHECK(kind({}, "https://example.com/a", false) == K::Text);                // Copy Image Address
    CHECK(kind({"/x/one.png"}, "one.png", true) == K::Files);                  // Finder: its name and its icon too
    CHECK(kind({"/x/one.PNG", "/x/two.heic"}, "one.PNG\rtwo.heic", false) == K::Files);
    CHECK(kind({"/x/song.wav"}, "song.wav", true) == K::Text);                 // the icon is never attached
    CHECK(ws::pictureFiles({"/x/a.jpg", "/x/b.txt", "/x/c.TIFF"}) == std::vector<fs::path>{"/x/a.jpg", "/x/c.TIFF"});
}

TEST_CASE("A pasted picture is saved in references under a plain name, over nothing", "[unit][chat-access][paste]") {
    Folder f("write");
    const std::vector<std::uint8_t> bytes = png(f);
    const fs::path project = f.root / "project";
    fs::create_directories(project);
    std::string error;
    const fs::path first = ws::writePastedPicture({bytes, "png"}, project, error);
    CHECK(first == project / "references" / "Pasted picture 1.png");
    CHECK(read(first) == bytes);
    CHECK(ws::writePastedPicture({bytes, "png"}, project, error) == project / "references" / "Pasted picture 2.png");
    // A number in use by another kind, or by a link, is passed over, and nothing is written through the link.
    std::ofstream(project / "references" / "Pasted picture 3.jpg") << "mine";
    fs::create_symlink(f.root / "not-there.png", project / "references" / "Pasted picture 4.png");
    CHECK(ws::writePastedPicture({bytes, "png"}, project, error).filename() == "Pasted picture 5.png");
    CHECK(read(project / "references" / "Pasted picture 3.jpg") == std::vector<std::uint8_t>{'m', 'i', 'n', 'e'});
    CHECK_FALSE(fs::exists(f.root / "not-there.png"));
    CHECK(error.empty());
}

TEST_CASE("A picture that cannot be pasted says so and leaves nothing", "[unit][chat-access][paste]") {
    Folder f("refused");
    const fs::path project = f.root / "project";
    fs::create_directories(project);
    std::string error;
    CHECK(ws::writePastedPicture({{1, 2, 3, 4}, "png"}, project, error).empty());
    CHECK(error == "The picture on the clipboard could not be read.");

    // Over the size limit: a real header, then more bytes than are taken.
    std::vector<std::uint8_t> big = png(f);
    big.resize(ws::kPastedPictureBytes + 1);
    error.clear();
    CHECK(ws::writePastedPicture({big, "png"}, project, error).empty());
    CHECK(error == "That picture is too large to attach.");
    // Over the pixel limit: the header's own width and height say so (bytes 16..23 of a PNG).
    std::vector<std::uint8_t> wide = png(f);
    for (const std::size_t at : {16u, 20u}) {
        wide[at] = 0;
        wide[at + 1] = 0;
        wide[at + 2] = 0x27; // 10000
        wide[at + 3] = 0x10;
    }
    error.clear();
    CHECK(ws::writePastedPicture({wide, "png"}, project, error).empty());
    CHECK(error == "That picture is too large to attach.");
    CHECK_FALSE(fs::exists(project / "references"));

    fs::permissions(project, fs::perms::owner_write, fs::perm_options::remove);
    error.clear();
    CHECK(ws::writePastedPicture({png(f), "png"}, project, error).empty());
    CHECK_FALSE(error.empty());
    fs::permissions(project, fs::perms::owner_write, fs::perm_options::add);
    CHECK_FALSE(fs::exists(project / "references"));
}

#ifdef __APPLE__
TEST_CASE("Bytes that are no picture are not made into a PNG", "[unit][chat-access][paste]") {
    Folder f("convert");
    const auto ok = platform::pictureAsPng(png(f));
    REQUIRE(ok.has_value());
    CHECK(assets::imageSizeFromMemory(*ok)->width == 4);
    const std::vector<std::uint8_t> junk{'n', 'o', 't', ' ', 'a', ' ', 'p', 'i', 'c', 't', 'u', 'r', 'e'};
    CHECK_FALSE(platform::pictureAsPng(junk).has_value());
}
#endif
