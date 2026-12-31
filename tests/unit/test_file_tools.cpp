// ADR-3400: files.list and files.search. The real session and its path policy, on the made-up person of gemini_rig.hpp.

#include "integration/gemini_rig.hpp"

#include "ai/control_plane.hpp"
#include "ai/agent_roles.hpp"
#include "ai/agent_tools.hpp"
#include "ai/file_tools.hpp"
#include "ai/web_tools.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"

#include <algorithm>
#include <set>

using namespace avgen;
using gemini::json;
using gemini::kSecret;
using gemini::Rig;
namespace fs = std::filesystem;

namespace {

struct Files {
    Rig r{"files_tools"};
    app::Engine engine{app::EngineMode::Offline};
    std::unique_ptr<ai::ControlPlane> plane;
    Files() {
        plane = std::make_unique<ai::ControlPlane>(engine, nullptr);
        plane->setReadableFolders({r.shelf.string()}, r.access());
        plane->session().pump();
        engine.newComposition();
        REQUIRE(engine.saveComposition(r.project / "Mine.scene.json").has_value());
        REQUIRE(engine.saveProject(r.project / "Mine.json").has_value());
        plane->setProject(r.project);
    }
    ~Files() { plane->shutdown(); }
    api::CallResult call(const std::string& tool, const json& args) { return plane->session().call(tool, args); }
    json ok(const std::string& tool, const json& args) {
        const auto a = call(tool, args);
        INFO(tool << " " << args.dump() << ": " << (a.error ? a.error->message : ""));
        REQUIRE(a.success);
        return a.result;
    }
};

std::set<std::string> names(const json& list, const char* key) {
    std::set<std::string> out;
    for (const json& e : list.at(key)) {
        out.insert(fs::path(e.at("path").get<std::string>()).filename().string());
    }
    return out;
}

} // namespace

TEST_CASE("files.list and files.search look in the project and the listed folders, and at nothing closed", "[ai][gemini][files][adr3400]") {
    Files f;
    Rig& r = f.r;
    gemini::put(r.project / "sub" / "deep.md", "one\nthe Lantern hangs\nlantern lantern\n");
    gemini::put(r.project / "sub" / "picture.bin", std::string("lantern\0lantern", 15));

    auto here = names(f.ok("files.list", json::object()), "entries");
    CHECK(here.contains("notes.txt"));
    CHECK(here.contains("sub"));
    CHECK_FALSE(here.contains("deep.md"));
    CHECK_FALSE(here.contains("link.txt"));
    CHECK_FALSE(here.contains("folder link"));
    here = names(f.ok("files.list", json{{"recursive", true}}), "entries");
    CHECK(here.contains("deep.md"));
    CHECK(here.contains("take.json"));
    CHECK_FALSE(here.contains("audio.wav"));
    CHECK_FALSE(here.contains("secret.txt"));
    CHECK(names(f.ok("files.list", json{{"extension", ".MD"}, {"recursive", true}}), "entries") == std::set<std::string>{"deep.md"});
    CHECK(names(f.ok("files.list", json{{"contains", "NOTE"}}), "entries") == std::set<std::string>{"notes.txt"});
    CHECK(names(f.ok("files.list", json{{"folder", "sub"}}), "entries") == std::set<std::string>{"deep.md", "picture.bin"});
    CHECK(names(f.ok("files.list", json{{"folder", r.shelf.string()}}), "entries") == std::set<std::string>{"Other", "ref.txt"});

    const json found = f.ok("files.search", json{{"text", "LANTERN"}});
    CHECK(names(found, "matches") == std::set<std::string>{"notes.txt", "deep.md"});
    CHECK(found.at("matches").size() == 3);
    CHECK_FALSE(found.contains("next"));
    // The words are in five places a search passes over: two links, two second names and the recording.
    CHECK(f.ok("files.search", json{{"text", kSecret}}).at("matches").empty());
    CHECK(f.ok("files.search", json{{"text", kSecret}, {"folder", r.shelf.string()}}).at("matches").empty());

    for (const fs::path& closed : {r.home, r.outside, r.home / ".ssh", r.home / ".gemini", r.home / "Library" / "Keychains", r.home / "prefs",
                                   r.project / "folder link", r.project / ".." / ".." / "outside"}) {
        INFO(closed);
        CHECK_FALSE(f.call("files.list", json{{"folder", closed.string()}}).success);
        CHECK_FALSE(f.call("files.search", json{{"folder", closed.string()}, {"text", "x"}}).success);
    }
    CHECK_FALSE(f.call("files.list", json{{"folder", (r.project / "notes.txt").string()}}).success);
    CHECK_FALSE(f.call("files.search", json{{"text", ""}}).success);
}

TEST_CASE("A long files.list or files.search goes on where it stopped, with nothing twice and nothing missed", "[ai][gemini][files][adr3400]") {
    Files f;
    std::set<std::string> wanted;
    for (int i = 0; i < 40; ++i) {
        const std::string name = "n" + std::to_string(i) + ".txt";
        gemini::put(f.r.project / "many" / (i % 3 == 0 ? "a" : i % 3 == 1 ? "a b" : "b") / name, "word");
        wanted.insert(name);
    }
    for (const char* tool : {"files.list", "files.search"}) {
        CAPTURE(tool);
        std::multiset<std::string> got;
        json args{{"folder", "many"}, {"limit", 7}, {"extension", "txt"}};
        args[std::string(tool) == "files.list" ? "recursive" : "text"] = std::string(tool) == "files.list" ? json(true) : json("word");
        int calls = 0;
        for (; calls < 100; ++calls) {
            const json a = f.ok(tool, args);
            for (const json& e : a.at(std::string(tool) == "files.list" ? "entries" : "matches")) {
                got.insert(fs::path(e.at("path").get<std::string>()).filename().string());
            }
            if (!a.contains("next")) {
                break;
            }
            args["after"] = a.at("next");
        }
        CHECK(calls >= 5);
        CHECK(got == std::multiset<std::string>(wanted.begin(), wanted.end()));
    }
}

TEST_CASE("Claude's roles are never offered the file, agent and web page tools", "[ai][gemini][files][adr3400]") {
    app::Engine engine{app::EngineMode::Offline};
    ai::ControlPlane plane(engine, nullptr);
    std::vector<ai::Tool> theirs = ai::fileTools();
    for (ai::Tool t : ai::agentTools()) {
        theirs.push_back(std::move(t));
    }
    for (ai::Tool t : ai::webTools()) {
        theirs.push_back(std::move(t));
    }
    for (const ai::Tool& t : theirs) {
        INFO(t.definition.name);
        CHECK((ai::isFileTool(t.definition.name) || ai::isAgentTool(t.definition.name) || ai::isWebTool(t.definition.name)));
        REQUIRE(plane.tools().find(t.definition.name) != nullptr);
        for (const char* role : {"avgen", "engine", "art", "reviewer"}) {
            CHECK_FALSE(ai::roleMayCall(role, t.definition.name, plane.tools()));
        }
    }
    // And nothing they can ask names them.
    plane.session().pump();
    const std::vector<std::string> names = plane.tools().names();
    const std::vector<std::string> domains = plane.tools().domains();
    const std::string capabilities = plane.session().call("capability.list").result.dump();
    const std::string tools = plane.session().call("capability.list_tools").result.dump();
    CHECK(plane.session().call("session.info").result.at("tools").at("supported") == names.size());
    REQUIRE(tools.find("scene.get_summary") != std::string::npos);
    for (const ai::Tool& t : theirs) {
        INFO(t.definition.name);
        CHECK(std::ranges::find(names, t.definition.name) == names.end());
        CHECK(std::ranges::find(domains, t.definition.domain()) == domains.end());
        CHECK(tools.find(t.definition.name) == std::string::npos);
        CHECK(capabilities.find("\"" + t.definition.domain() + "\"") == std::string::npos);
    }
    CHECK_FALSE(ai::isFileTool("asset.list_importable"));
}

// ADR-3400: Downloads is a root of Studio's session so that a file there can be brought into the project. Gemini's own
// list and search tools send what they find to Google, so they have no more of it than Claude's file tools do.
TEST_CASE("files.list and files.search stay out of Downloads unless the person listed it", "[ai][gemini][files][adr3400]") {
    Rig r{"files_downloads"};
    const fs::path downloads = r.home / "Downloads";
    gemini::put(downloads / "bank.csv", kSecret);
    gemini::put(downloads / "Refs" / "ref.txt", "a reference");
    gemini::put(downloads / "Song" / "lyrics.txt", "lantern");
    fs::create_symlink(downloads, r.project / "to downloads");
    app::Engine engine{app::EngineMode::Offline};
    api::SessionOptions options = ai::studioSessionOptions();
    options.permissions.readRoots = {downloads}; // as the application sets it
    ai::ControlPlane plane(engine, nullptr, options);
    const auto open = [&](const fs::path& folder) {
        plane.setProject({});
        engine.newComposition();
        REQUIRE(engine.saveComposition(folder / "Mine.scene.json").has_value());
        REQUIRE(engine.saveProject(folder / "Mine.json").has_value());
        plane.setProject(folder);
    };
    const auto listed = [&](const std::vector<fs::path>& folders) {
        std::vector<std::string> entries;
        for (const fs::path& f : folders) {
            entries.push_back(f.string());
        }
        plane.setReadableFolders(entries, r.access());
        plane.session().pump();
    };
    const auto call = [&](const std::string& tool, json args) { return plane.session().call(tool, args); };
    const auto refused = [&](const fs::path& folder) {
        INFO(folder);
        CHECK_FALSE(call("files.list", json{{"folder", folder.string()}, {"recursive", true}}).success);
        CHECK_FALSE(call("files.search", json{{"folder", folder.string()}, {"text", kSecret}}).success);
    };

    listed({r.shelf});
    open(r.project);
    refused(downloads);
    refused(downloads / "Refs");
    refused(r.project / ".." / ".." / "home" / "Downloads");
    refused(r.project / "to downloads");
    CHECK(call("files.list", json::object()).success);
    CHECK(call("files.list", json{{"folder", r.shelf.string()}}).success);
    CHECK(call("asset.list_importable", json{{"folder", downloads.string()}}).success); // to bring a file in
    // agy's own read_file is allowed the project and the listed folders, and Downloads is neither.
    for (const fs::path& f : plane.readAccessNow().folders) {
        CHECK(f != downloads);
    }

    listed({r.shelf, downloads / "Refs"}); // a folder inside it: that one and nothing else of it
    CHECK(call("files.list", json{{"folder", (downloads / "Refs").string()}}).success);
    refused(downloads);

    listed({r.shelf, downloads});
    CHECK(call("files.search", json{{"folder", downloads.string()}, {"text", "reference"}}).success);

    listed({r.shelf});
    open(downloads / "Song"); // a project kept in Downloads is still the open project
    const auto here = call("files.search", json{{"text", "lantern"}});
    REQUIRE(here.success);
    CHECK_FALSE(here.result.at("matches").empty());
    refused(downloads);
}
