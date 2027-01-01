// ADR-2160: the package's install rules, read from what CMake generated (cmake_install.cmake and every one it
// includes), so the check sees exactly what `cmake --install` would copy -- including a rule some later
// add_subdirectory brings in. The repository's assets/ holds commercial and third-party files and the repo is
// public: no rule may install anything from assets/ or examples/, and every rule must land inside the
// documented layout (cmake/Install.cmake). tools/package_poc.sh checks the staged files themselves as well.

#include "app/project_package.hpp"
#include "core/hash.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct InstallRule {
    std::string destination; // relative to the install prefix ("" is the prefix itself)
    std::string type;        // EXECUTABLE, FILE, DIRECTORY, ...
    std::vector<std::string> sources;
    std::string script;      // which cmake_install.cmake it came from
};

std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

std::vector<std::string> quoted(const std::string& text) {
    std::vector<std::string> out;
    static const std::regex q("\"([^\"]*)\"");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), q); it != std::sregex_iterator(); ++it) {
        out.push_back((*it)[1].str());
    }
    return out;
}

void collect(const fs::path& script, std::vector<InstallRule>& rules, std::set<std::string>& seen) {
    if (!seen.insert(script.string()).second) {
        return;
    }
    const std::string text = readFile(script);
    static const std::regex install(R"re(file\(INSTALL DESTINATION "([^"]*)" TYPE (\w+)([^\n]*)\))re");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), install); it != std::sregex_iterator(); ++it) {
        InstallRule rule;
        std::string destination = (*it)[1].str();
        const std::string prefix = "${CMAKE_INSTALL_PREFIX}";
        if (destination.starts_with(prefix)) {
            destination.erase(0, prefix.size());
        }
        while (destination.starts_with("/")) {
            destination.erase(0, 1);
        }
        while (destination.ends_with("/.") || destination == ".") {
            destination.erase(destination.size() - (destination == "." ? 1 : 2));
        }
        rule.destination = destination;
        rule.type = (*it)[2].str();
        const std::string rest = (*it)[3].str();
        const std::size_t files = rest.find("FILES ");
        if (files != std::string::npos) {
            const std::size_t end = rest.find(" FILES_MATCHING", files);
            rule.sources = quoted(rest.substr(files, end == std::string::npos ? std::string::npos : end - files));
        }
        rule.script = script.string();
        rules.push_back(std::move(rule));
    }
    static const std::regex include(R"re(include\("([^"]*cmake_install\.cmake)"\))re");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), include); it != std::sregex_iterator(); ++it) {
        collect(fs::path((*it)[1].str()), rules, seen);
    }
}

std::vector<InstallRule> installRules() {
    std::vector<InstallRule> rules;
    std::set<std::string> seen;
    collect(fs::path(AVGEN_BINARY_DIR) / "cmake_install.cmake", rules, seen);
    return rules;
}

bool under(const std::string& path, const fs::path& dir) {
    const std::string d = dir.lexically_normal().string();
    const std::string p = fs::path(path).lexically_normal().string();
    return p == d || p.starts_with(d.ends_with("/") ? d : d + "/");
}

} // namespace

TEST_CASE("the install rules stay inside the package layout and install no assets", "[api][package]") {
    const fs::path source = fs::path(AVGEN_SOURCE_DIR).lexically_normal();
    const std::vector<InstallRule> rules = installRules();

    // Parsing found the rules at all: the executable, the three folders and the generated files.
    bool executable = false;
    std::set<std::string> directories;
    for (const InstallRule& rule : rules) {
        if (rule.type == "EXECUTABLE" && rule.destination == "bin") {
            executable = true;
        }
        if (rule.type == "DIRECTORY") {
            for (const std::string& s : rule.sources) {
                directories.insert(fs::path(s).lexically_normal().string());
            }
        }
    }
    CHECK(executable);
    std::set<std::string> allowedDirectories = {
        (source / "shaders" / "").string(), (source / "schemas" / "").string(), (source / "docs" / "api" / "").string()};
    // ADR-3204: the Beat This! model, when it has been fetched. The case below runs the rule both ways.
    const fs::path model = source / "models" / "beat_this";
    if (AVGEN_PACKAGE_HAS_BEAT_THIS) {
        allowedDirectories.insert((model / "BeatThis.mlmodelc" / "").string());
    }
    CHECK(directories == allowedDirectories);

    std::set<std::string> allowedDestinations = {"",
                                                       "bin",
                                                       "bin/shaders",
                                                       "share/avgen/schemas",
                                                       "share/avgen/docs",
                                                       "share/avgen/docs/api"};
    if (AVGEN_PACKAGE_HAS_BEAT_THIS) {
        allowedDestinations.insert({"share/avgen/models/beat_this", "share/avgen/models/beat_this/BeatThis.mlmodelc"});
        bool licence = false;
        for (const InstallRule& rule : rules) {
            for (const std::string& s : rule.sources) {
                licence = licence || (rule.destination == "share/avgen/models/beat_this" &&
                                      fs::path(s).lexically_normal() == model / "LICENSE-beat_this.txt");
            }
        }
        CHECK(licence);
    }
    for (const InstallRule& rule : rules) {
        INFO(rule.script << ": file(INSTALL DESTINATION \"" << rule.destination << "\" TYPE " << rule.type << ")");
        CHECK(allowedDestinations.contains(rule.destination));
        CHECK_FALSE(rule.sources.empty());
        for (const std::string& s : rule.sources) {
            INFO("source " << s);
            CHECK_FALSE(under(s, source / "assets"));
            CHECK_FALSE(under(s, source / "tests/fixtures"));
            CHECK_FALSE(under(s, source / "docs" / "help"));
            CHECK_FALSE(under(s, source / "prototypes"));
            // Nothing installs the whole tree, or a folder above one of the allowed ones.
            CHECK(fs::path(s).lexically_normal() != source);
            CHECK(fs::path(s).lexically_normal() != source / "");
            CHECK(fs::path(s).lexically_normal() != source / "docs" / "");
            if (rule.type == "DIRECTORY") {
                CHECK(allowedDirectories.contains(fs::path(s).lexically_normal().string()));
            }
        }
    }
}

TEST_CASE("the folders the package installs from hold no asset files", "[api][package]") {
    // A DIRECTORY rule copies by pattern, so the folders themselves must not hold an asset that a pattern could
    // match one day: the shader folder holds shaders, the schema folder JSON, the API docs Markdown.
    const fs::path source(AVGEN_SOURCE_DIR);
    const std::vector<std::pair<fs::path, std::set<std::string>>> folders = {
        {source / "shaders", {".wgsl"}}, {source / "schemas", {".json"}}, {source / "docs" / "api", {".md"}}};
    for (const auto& [folder, extensions] : folders) {
        REQUIRE(fs::is_directory(folder));
        for (const auto& entry : fs::recursive_directory_iterator(folder)) {
            if (!entry.is_regular_file() || entry.path().filename() == ".DS_Store") {
                continue;
            }
            INFO(entry.path().string());
            CHECK(extensions.contains(entry.path().extension().string()));
        }
    }
}

TEST_CASE("the package carries the Beat This! model with its licence, or nothing of it", "[api][package][models]") {
    // The real rule (cmake/BeatThisModel.cmake) in a project of its own, over a stand-in folder, installed for real:
    // both ways are checked whether or not this checkout has fetched the model.
    const fs::path root = avgen::testsupport::processTempDir() / "beat-this-install";
    fs::remove_all(root);
    const fs::path model = root / "model";
    const auto write = [](const fs::path& file, const std::string& text) {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << text;
    };
    const fs::path weights = fs::path("BeatThis.mlmodelc") / "weights" / "weight.bin";
    write(model / "beat_this_model.json", "{}");
    write(model / "LICENSE-beat_this.txt", "MIT");
    write(model / weights, "stand-in weights");
    write(model / "notes.txt", "not part of the model");
    const auto pinned = avgen::sha256File(model / weights);
    REQUIRE(pinned.has_value());

    bool expected = false;
    std::string pin = *pinned;
    std::string destination = "share/avgen/models/beat_this";
    std::string setDestination; // Install.cmake names it for "AV Gen.app"; left out, it is the folder above
    SECTION("complete, with the pinned weights") { expected = true; }
    SECTION("inside the app") {
        expected = true;
        destination = "AV Gen.app/Contents/Resources/models/beat_this";
        setDestination = "set(AVGEN_BEAT_THIS_DESTINATION \"" + destination + "\")\n";
    }
    SECTION("no model folder") { fs::remove_all(model); }
    SECTION("no licence file") { fs::remove(model / "LICENSE-beat_this.txt"); }
    SECTION("other weights") { pin = std::string(64, 'a'); }
    SECTION("no weights") { fs::remove(model / weights); }

    write(root / "src" / "CMakeLists.txt",
          "cmake_minimum_required(VERSION 3.25)\nproject(rule NONE)\nset(AVGEN_BEAT_THIS_DIR \"" + model.string() +
              "\")\nset(AVGEN_BEAT_THIS_WEIGHTS_SHA256 " + pin + ")\n" + setDestination + "include(\"" +
              (fs::path(AVGEN_SOURCE_DIR) / "cmake" / "BeatThisModel.cmake").string() + "\")\n");
    const auto run = [&](const std::string& args) {
        const std::string cmd = std::string("'") + AVGEN_CMAKE_COMMAND + "' " + args + " > '" + (root / "log.txt").string() + "' 2>&1";
        const int status = std::system(cmd.c_str()); // NOLINT
        INFO(readFile(root / "log.txt"));
        REQUIRE(status == 0);
    };
    run("-S '" + (root / "src").string() + "' -B '" + (root / "build").string() + "'");
    run("--install '" + (root / "build").string() + "' --prefix '" + (root / "out").string() + "'");

    std::set<std::string> installed;
    if (fs::exists(root / "out")) {
        for (const auto& entry : fs::recursive_directory_iterator(root / "out")) {
            if (entry.is_regular_file()) {
                installed.insert(fs::relative(entry.path(), root / "out").generic_string());
            }
        }
    }
    const std::string at = destination + "/";
    const std::set<std::string> whole = {at + "beat_this_model.json", at + "LICENSE-beat_this.txt",
                                         at + "BeatThis.mlmodelc/weights/weight.bin"};
    CHECK(installed == (expected ? whole : std::set<std::string>{}));
    fs::remove_all(root);
}

// CI's test jobs run avgen_tests on another machine with only the programs tools/ci/test-support.sh packed, and it packs
// the list avgen_test_helper writes. A program path baked in any other way would be missing there and nowhere else.
TEST_CASE("every program avgen_tests spawns is declared through avgen_test_helper, so CI packs it", "[api][package]") {
    std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / "tests" / "CMakeLists.txt");
    REQUIRE(in.good());
    std::stringstream buffer;
    buffer << in.rdbuf();
    const std::string text = buffer.str();
    static const std::regex definitions(R"re(target_compile_definitions\(\s*avgen_tests\b[^)]*\))re");
    std::vector<std::string> baked;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), definitions); it != std::sregex_iterator(); ++it) {
        if (it->str().find("TARGET_FILE") != std::string::npos) {
            baked.push_back(it->str());
        }
    }
    // The one inside avgen_test_helper itself.
    REQUIRE(baked.size() == 1);
    CHECK(baked.front().find("${definition}") != std::string::npos);
}

#ifdef __APPLE__
TEST_CASE("the app says that a project package is its own document, and macOS can read it", "[package][adr3411]") {
    const fs::path source = fs::path(AVGEN_SOURCE_DIR) / "cmake" / "avgen-Info.plist";
    const fs::path out = avgen::testsupport::processTempDir() / "avgen-info.json";
    const std::string command = "/usr/bin/plutil -convert json -o '" + out.string() + "' '" + source.string() + "'";
    REQUIRE(std::system(command.c_str()) == 0);
    const auto plist = nlohmann::json::parse(readFile(out));

    REQUIRE(plist.at("UTExportedTypeDeclarations").size() == 1);
    const auto& type = plist["UTExportedTypeDeclarations"][0];
    const std::string id = type.at("UTTypeIdentifier").get<std::string>();
    CHECK(id == "com.avgen.project");
    // The ending is the one the app makes and opens.
    const auto& endings = type.at("UTTypeTagSpecification").at("public.filename-extension");
    CHECK(endings == nlohmann::json{std::string(avgen::app::package::kExtension.substr(1))});
    // com.apple.package is what makes Finder show the folder as one file.
    CHECK(type.at("UTTypeConformsTo").dump().find("com.apple.package") != std::string::npos);

    REQUIRE(plist.at("CFBundleDocumentTypes").size() == 1);
    const auto& document = plist["CFBundleDocumentTypes"][0];
    CHECK(document.at("LSItemContentTypes") == nlohmann::json{id});
    CHECK(document.at("LSTypeIsPackage") == true);
    CHECK(document.at("CFBundleTypeRole") == "Editor");
    CHECK(document.at("LSHandlerRank") == "Owner");
}
#endif
