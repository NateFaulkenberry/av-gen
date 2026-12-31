// Guards against damage that lands in the tree and survives, because nothing looks for it.
//
// Both cases here happened. A merge-resolution script reported "conflicts resolved: N" for the two
// source files it was pointed at, and `docs/decisions/README.md` -- which also conflicted -- kept
// its markers and was committed. It then nested inside the next merge. A script's own report is not
// evidence that the tree is clean, and neither suite would have failed: conflict markers are legal
// text inside a Markdown table.

#include "support/generated_input.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace {

std::vector<std::filesystem::path> filesUnder(const std::filesystem::path& root,
                                              const std::set<std::string>& extensions) {
    std::vector<std::filesystem::path> out;
    if (!std::filesystem::exists(root)) {
        return out;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        if (extensions.count(entry.path().extension().string()) != 0) {
            out.push_back(entry.path());
        }
    }
    return out;
}

} // namespace

TEST_CASE("no source or document carries a merge conflict marker", "[hygiene]") {
    const std::filesystem::path root(AVGEN_SOURCE_DIR);
    std::vector<std::filesystem::path> files;
    for (const char* dir : {"src", "tests", "docs", "shaders", "tools"}) {
        auto found = filesUnder(root / dir, {".cpp", ".hpp", ".wgsl", ".md", ".sh", ".py", ".json"});
        files.insert(files.end(), found.begin(), found.end());
    }
    REQUIRE(files.size() > 100); // the walk found the tree, not an empty directory

    std::vector<std::string> offenders;
    for (const auto& file : files) {
        std::ifstream in(file);
        std::string line;
        int number = 0;
        while (std::getline(in, line)) {
            ++number;
            // Anchored at column 0 and length-exact, so prose about conflicts does not trip it.
            const bool marker = line.rfind("<<<<<<< ", 0) == 0 || line.rfind(">>>>>>> ", 0) == 0 ||
                                line == "=======";
            if (marker) {
                offenders.push_back(std::filesystem::relative(file, root).string() + ":" +
                                    std::to_string(number));
            }
        }
    }
    INFO("files carrying conflict markers: " << offenders.size());
    for (const auto& o : offenders) {
        INFO("  " << o);
    }
    CHECK(offenders.empty());
}

TEST_CASE("every ADR is indexed and every indexed ADR exists", "[hygiene]") {
    const std::filesystem::path decisions = std::filesystem::path(AVGEN_SOURCE_DIR) / "docs" / "decisions";
    REQUIRE(std::filesystem::exists(decisions / "README.md"));

    std::set<int> onDisk;
    const std::regex fileRe(R"(ADR-(\d+))");
    for (const auto& entry : std::filesystem::directory_iterator(decisions)) {
        std::smatch m;
        const std::string name = entry.path().filename().string();
        if (entry.is_regular_file() && std::regex_search(name, m, fileRe)) {
            onDisk.insert(std::stoi(m[1]));
        }
    }
    REQUIRE(onDisk.size() > 100); // the directory was actually read

    std::set<int> indexed;
    std::ifstream in(decisions / "README.md");
    std::string line;
    const std::regex rowRe(R"(^\|\s*\[(\d+)\])");
    while (std::getline(in, line)) {
        std::smatch m;
        if (std::regex_search(line, m, rowRe)) {
            indexed.insert(std::stoi(m[1]));
        }
    }

    std::vector<int> missingFromIndex;
    for (const int n : onDisk) {
        if (indexed.count(n) == 0) {
            missingFromIndex.push_back(n);
        }
    }
    std::vector<int> danglingRows;
    for (const int n : indexed) {
        if (onDisk.count(n) == 0) {
            danglingRows.push_back(n);
        }
    }
    INFO("ADR files not listed in README: " << missingFromIndex.size());
    INFO("README rows with no ADR file: " << danglingRows.size());
    CHECK(missingFromIndex.empty());
    CHECK(danglingRows.empty());
}

// ADR-211. The World panel's Inspector answers "why is this moving?", and its answer is only worth
// anything if it is complete. It was not: entity behaviours write a node's transform parameters
// directly, so the panel said "nothing modulates this object; its parameters are static" about a
// character walking across the valley.
//
// Completeness cannot be asserted by asking `influencesOf` what it covers -- that is the function
// under test answering a question about itself. What can be asserted is the *premise* the
// completeness argument rests on: the set of places that write a parameter's final value. Every one
// of them has to be a kind the Inspector knows about, so a new writer added later fails here and
// whoever adds it has to decide what the panel should say.
//
// A grep rather than a link-time check because `influencesOf` lives in `world_panel.cpp`, behind
// ImGui, which the unit-test binary does not link.
TEST_CASE("every writer of a parameter final is a kind the Inspector can name", "[hygiene][ui]") {
    const std::filesystem::path src = std::filesystem::path(AVGEN_SOURCE_DIR) / "src";
    std::set<std::string> writers;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(src)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".cpp") {
            continue;
        }
        std::ifstream in(entry.path());
        std::string line;
        while (std::getline(in, line)) {
            // The call, not the word in a comment explaining it.
            if (line.find("setFinalComponent(") == std::string::npos &&
                line.find("addToFinal(") == std::string::npos) {
                continue;
            }
            if (line.find("//") != std::string::npos &&
                line.find("//") < line.find("setFinalComponent(")) {
                continue;
            }
            writers.insert(std::filesystem::relative(entry.path(), src).string());
        }
    }

    // What each of these is, and the `Influence::Kind` that names it:
    //   params/modulation.cpp  -> Kind::Route
    //   params/timeline.cpp    -> Kind::Timeline  (and Cue and State, which reach a parameter
    //                             through a preset the timeline applies)
    //   entity/entity.cpp      -> Kind::Entity    (behaviours and the action system)
    //   params/parameter_set.cpp -> resets finals; it establishes the base rather than modulating
    //   ui/edit_history.cpp    -> an undo. A user action, not an influence on a running scene.
    //   params/palette.cpp     -> Kind::Palette (ADR-1043, the project palette's bindings)
    //   app/engine.cpp         -> the seek's control replay (ADR-1573) puts back the source knobs' finals as the
    //                             routes left them on the frame before the landing. The writer is still the
    //                             routes (Kind::Route); the replay only restores what they wrote.
    //   scene/composition_contact.cpp -> holds the finals back while the contact world is set up from the authored
    //                             values, and puts them back as they were (ADR-3231). It influences nothing.
    // World macros do not appear because a macro writes through routes.
    //   stage/staging.cpp      -> Kind::Entity *and* Kind::Staging. A scenario (ADR-210) drives a
    //                             body through `entity::DirectorMotion`, which the entity branch
    //                             names; it also writes parameters directly -- a tractor beam's
    //                             visibility, a spawn rate, any absolute path a `set` step gives --
    //                             and `Staging::writersOf` names those (ADR-241). The one final it
    //                             writes that is NOT an influence is a scenario's own knob in
    //                             `setParameter`: that is an author moving a slider, like an undo.
    //
    // This test found `stage/staging.cpp` the day it landed, which is what it is for.
    const std::set<std::string> known{
        "params/modulation.cpp", "params/timeline.cpp", "entity/entity.cpp",
        "params/parameter_set.cpp", "ui/edit_history.cpp", "stage/staging.cpp", "params/palette.cpp",
        "app/engine.cpp", "scene/composition_contact.cpp", "scene/composition.cpp", // ADR-2223: the navigated crowd's members (Influence::Kind::Crowd)
    };
    std::vector<std::string> unexpected;
    std::set_difference(writers.begin(), writers.end(), known.begin(), known.end(),
                        std::back_inserter(unexpected));
    for (const std::string& w : unexpected) {
        INFO("writes a parameter final and the Inspector has no Influence::Kind for it: " << w);
    }
    CHECK(unexpected.empty());
    // And the premise itself: if this ever empties, the grep has stopped matching and the check
    // above would pass by finding nothing at all.
    CHECK(writers.size() >= 4);
}

// A credit obligation that lives only in a document is one edit away from vanishing, and nothing
// about the resulting tree looks wrong. 100STYLE is CC0 AND asks to be credited for creative or
// commercial work -- two separate facts, the second not implied by the first, which is exactly the
// shape of obligation someone drops while tidying. The assertion is on the exact line, because a
// paraphrase satisfies a reader and not the request.
// ADR-3395. `ShaderFrameInputs::waveform` may be null, which is silence, so a picture that is not given the sound still
// compiles and draws a flat line. Taking the chord's colours out dropped it from all of Studio's own pictures while the
// renders kept it, and no test noticed.
TEST_CASE("every picture the app draws is given the sound", "[hygiene]") {
    const std::regex inputs(R"(ShaderFrameInputs\s+\w+\s*\{([^;]*)\};)");
    int seen = 0;
    for (const auto& file : filesUnder(std::filesystem::path(AVGEN_SOURCE_DIR) / "src" / "app", {".cpp"})) {
        std::ifstream in(file);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        for (std::sregex_iterator it(text.begin(), text.end(), inputs), end; it != end; ++it) {
            ++seen;
            INFO(file.filename().string() << ": " << (*it)[0].str());
            CHECK((*it)[1].str().find("waveform()") != std::string::npos);
        }
    }
    CHECK(seen >= 9);
}

TEST_CASE("the credits a published work must carry are still there", "[hygiene]") {
    const std::filesystem::path root(AVGEN_SOURCE_DIR);

    const std::filesystem::path credits = root / "CREDITS.md";
    REQUIRE(std::filesystem::exists(credits));

    std::ifstream in(credits);
    REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    // The line as the dataset asks for it, not as someone remembered it.
    REQUIRE(text.find("The 100STYLE Dataset - Ian Mason") != std::string::npos);

    // 100STYLE is CC BY 4.0: attribution is a licence CONDITION, not a courtesy, and the licence
    // terminates automatically on breach. This assertion previously required the string "CC0",
    // which was the wrong licence -- a guard can enforce an error as faithfully as a fact, and the
    // only thing that catches that is checking the claim rather than the guard.
    REQUIRE(text.find("CC BY 4.0") != std::string::npos);
    REQUIRE(text.find("https://creativecommons.org/licenses/by/4.0/") != std::string::npos);

    // The engineering record must keep pointing at the same obligation.
    const std::filesystem::path deps = root / "docs" / "dependencies.md";
    REQUIRE(std::filesystem::exists(deps));
    std::ifstream depsIn(deps);
    const std::string depsText((std::istreambuf_iterator<char>(depsIn)),
                               std::istreambuf_iterator<char>());
    REQUIRE(depsText.find("The 100STYLE Dataset - Ian Mason") != std::string::npos);
}

// ADR-1803: every `AVGEN_*` variable the source reads is in the command-line reference. On 2026-10-14 the page named 14
// of 36 and eight were in no document at all, several of them A/B arms that change what a frame shows; a variable
// nobody can find is one somebody leaves exported and then measures a different program with.
TEST_CASE("every AVGEN environment variable the source reads is documented", "[hygiene]") {
    const std::filesystem::path root(AVGEN_SOURCE_DIR);
    const std::regex read(R"re(getenv\("(AVGEN_[A-Z0-9_]+)"\))re");
    std::set<std::string> names;
    for (const auto& file : filesUnder(root / "src", {".cpp", ".hpp", ".mm"})) {
        std::ifstream in(file);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        for (auto it = std::sregex_iterator(text.begin(), text.end(), read); it != std::sregex_iterator(); ++it) {
            names.insert((*it)[1].str());
        }
    }
    // The premise: if the pattern stops matching, the check below passes by finding nothing.
    REQUIRE(names.size() >= 30);
    std::ifstream in(root / "docs" / "help" / "reference-command-line.md");
    const std::string doc((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    for (const std::string& name : names) {
        INFO(name << " is read in src/ and missing from docs/help/reference-command-line.md");
        CHECK(doc.find("`" + name) != std::string::npos);
    }
}

// 2026-11-30: tools/link-worktree-assets.sh linked the owner's GENERATED assets/audio/lab-groove-120.wav into every
// worktree, and a worktree's build that wrote that path wrote through into the owner's checkout (same bytes, new
// mtime). Both halves are checked against scratch folders, never a checkout: the link script must not link a
// generated input (and must remove an old link to one), and the build's generator must replace a link with a real
// file without touching what the link pointed at.
namespace {

std::filesystem::path hygieneScratch(const std::string& name) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() / ("avgen-hygiene-" + name + "-" + std::to_string(stamp));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

std::string quoted(const std::filesystem::path& p) { return "'" + p.string() + "'"; }

} // namespace

TEST_CASE("the worktree asset linker never links a generated input, and removes an old link to one", "[hygiene]") {
    const std::filesystem::path root(AVGEN_SOURCE_DIR);
    const auto scratch = hygieneScratch("linker");
    const auto wt = scratch / "wt";
    std::filesystem::create_directories(wt / "assets" / "audio");
    // The owner's file, as an older run of the script linked it: the link must go and the file must be untouched.
    const auto owners = scratch / "owners-groove.wav";
    { std::ofstream(owners) << "the owner's bytes"; }
    const auto before = std::filesystem::last_write_time(owners);
    const auto groove = wt / "assets" / "audio" / "lab-groove-120.wav";
    std::filesystem::create_symlink(owners, groove);
    const std::string cmd = "bash " + quoted(root / "tools" / "link-worktree-assets.sh") + " " + quoted(wt) + " > " +
                            quoted(scratch / "out.txt") + " 2>&1";
    REQUIRE(std::system(cmd.c_str()) == 0);
    CHECK_FALSE(std::filesystem::is_symlink(groove));
    CHECK_FALSE(std::filesystem::exists(groove));
    CHECK((std::filesystem::last_write_time(owners) == before)); // (parenthesised: the clock rep is __int128, which Catch cannot print)
    // The premise: the script did link something, so "nothing generated was linked" is not "nothing was linked".
    CHECK(std::filesystem::is_symlink(wt / "assets" / "audio" / "manifest.json"));
    // A score with only a "command" (tools/ci/generate-audio.sh's, not the build's) IS linked like any asset
    // (2026-12-01: skipping every "command" entry left nine scores out of every new worktree). Checked where this
    // checkout can see it, i.e. where the primary has it.
    if (std::filesystem::exists(root / "assets" / "audio" / "glowmere-valley.wav")) {
        CHECK(std::filesystem::is_symlink(wt / "assets" / "audio" / "glowmere-valley.wav"));
    }
    std::filesystem::remove_all(scratch);
}

TEST_CASE("the inputs the build generates are exactly the manifest entries marked build: true", "[hygiene]") {
    // tools/link-worktree-assets.sh skips the "build": true entries and links everything else; a build-generated input
    // without the mark would be linked and then written through into the owner's checkout, and a mark on something
    // the build does not make would leave it out of every worktree.
    const std::filesystem::path root(AVGEN_SOURCE_DIR);
    std::set<std::string> generated;
    {
        std::ifstream in(root / "tests" / "CMakeLists.txt");
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        REQUIRE(text.find("GenerateManifestInput.cmake") != std::string::npos);
        const std::regex name(R"re(-DNAME=([A-Za-z0-9_.-]+))re");
        for (auto it = std::sregex_iterator(text.begin(), text.end(), name); it != std::sregex_iterator(); ++it) {
            generated.insert((*it)[1].str());
        }
    }
    std::set<std::string> marked;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root / "assets")) {
        if (entry.path().filename() != "manifest.json" || !entry.is_regular_file()) {
            continue;
        }
        std::ifstream in(entry.path());
        const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
        if (!doc.is_object()) {
            continue;
        }
        for (const auto& [key, value] : doc.items()) {
            if (!value.is_array()) {
                continue;
            }
            for (const auto& e : value) {
                if (e.is_object() && e.value("build", false) && e.contains("name")) {
                    marked.insert(e["name"].get<std::string>());
                }
            }
        }
    }
    REQUIRE_FALSE(generated.empty()); // the premise: the groove's rule is found
    CHECK(generated == marked);
}

TEST_CASE("the build's generated-input rule replaces a link with a real file and never writes through it", "[hygiene]") {
    const std::filesystem::path root(AVGEN_SOURCE_DIR);
    const auto real = ::avgen::testsupport::generatedInput("assets/audio/lab-groove-120.wav");
    AVGEN_REQUIRE_GENERATED(real, "cmake --build (the avgen_lab_groove target makes it)");
    REQUIRE_FALSE(std::filesystem::is_symlink(real)); // this checkout's own copy is a real file
    const auto scratch = hygieneScratch("generate");
    // The stand-in generator copies the checkout's groove (the real one takes ~30 s and the build already runs it);
    // what is under test is the rule around it: the link, the sha check, the real file left behind.
    const auto stub = scratch / "copy_groove.py";
    { std::ofstream(stub) << "import shutil, sys\nshutil.copyfile(" << quoted(real) << ", sys.argv[1])\n"; }
    const auto target = scratch / "elsewhere.wav"; // what a link into the owner's checkout would point at
    { std::ofstream(target) << "the owner's bytes"; }
    const auto before = std::filesystem::last_write_time(target);
    const auto out = scratch / "lab-groove-120.wav";
    std::filesystem::create_symlink(target, out);
    const std::string cmd = std::string("'") + AVGEN_CMAKE_COMMAND + "' -DFILE=" + quoted(out) +
                            " -DMANIFEST=" + quoted(root / "assets" / "audio" / "manifest.json") +
                            " -DNAME=lab-groove-120 -DPYTHON=python3 -DGENERATOR=" + quoted(stub) + " -DSECONDS=60 -P " +
                            quoted(root / "cmake" / "GenerateManifestInput.cmake") + " > " + quoted(scratch / "out.txt") +
                            " 2>&1";
    REQUIRE(std::system(cmd.c_str()) == 0);
    CHECK_FALSE(std::filesystem::is_symlink(out));
    CHECK(std::filesystem::file_size(out) == std::filesystem::file_size(real));
    CHECK((std::filesystem::last_write_time(target) == before));
    std::ifstream t(target);
    const std::string kept((std::istreambuf_iterator<char>(t)), std::istreambuf_iterator<char>());
    CHECK(kept == "the owner's bytes");
    std::filesystem::remove_all(scratch);
}
