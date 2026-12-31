// ADR-3400: what Gemini's hook answers, call by call. The escape tests (integration/test_gemini_escape.cpp) run it as agy does.

#include "integration/gemini_rig.hpp"

#include "ai/gemini_guard.hpp"
#include "ai/gemini_sandbox.hpp"

#include <cstdlib>

using namespace avgen;
using gemini::json;
using gemini::Rig;
namespace fs = std::filesystem;

TEST_CASE("Gemini's guard: only the three tools, and only a call it can read", "[ai][gemini][security][adr3400]") {
    const Rig r("guard");
    const ai::GeminiGuardPolicy policy{r.home, {r.project, r.shelf}, ai::deniedReadPaths(r.access()), {r.project / "takes"}};
    const auto ask = [&](const std::string& tool, const json& args) {
        return ai::geminiGuardRefusal(json{{"conversationId", gemini::kConversation}, {"toolCall", {{"name", tool}, {"args", args}}}}, policy);
    };
    const auto path = [&](const fs::path& p) { return ask("read_file", json{{"Path", p.string()}}); };
    CHECK(path(r.project / "notes.txt").empty());
    CHECK(path(r.project).empty());
    CHECK(path(r.project / "not there.txt").empty()); // agy says so itself
    CHECK(ask("search_web", json{{"query", "/etc/passwd"}}).empty());
    CHECK(ask("call_mcp_tool", json{{"ServerName", "avgen"}, {"ToolName", "x"}, {"Arguments", json::object()}}).empty());

    // Every other tool 1.6.5 lists, whatever it is.
    std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "agy" / "soft-denied-read.jsonl");
    std::string first;
    REQUIRE(std::getline(in, first));
    const json tools = json::parse(first).at("init").at("tools");
    CHECK(tools.size() > 50);
    for (const json& t : tools) {
        if (t != "search_web") {
            INFO(t.dump());
            CHECK_FALSE(ask(t.get<std::string>(), json{{"Path", (r.project / "notes.txt").string()}}).empty());
        }
    }
    // agy's own page reader stays shut, and the refusal names AV Gen's.
    CHECK(ask("read_url_content", json{{"Url", "https://example.org/"}}).find("web_read_page") != std::string::npos);
    CHECK_FALSE(ask("call_mcp_tool", json{{"ServerName", "other"}, {"ToolName", "x"}}).empty());
    CHECK_FALSE(ask("call_mcp_tool", json{{"ToolName", "x"}}).empty());
    CHECK_FALSE(ask("call_mcp_tool", json{{"ServerName", json::array({"avgen"})}}).empty());

    for (const std::string& p : {std::string(""), std::string("notes.txt"), std::string("~/x"), "file://" + (r.project / "notes.txt").string(),
                                 r.project.string() + "2", r.project.parent_path().string(), std::string("/"), std::string("/dev/zero"),
                                 (r.project / "takes" / "night" / "take.json").string(), (r.home / ".gemini").string(),
                                 (r.agy / "brain").string(), (r.agy / "mcp" / "other" / "x.json").string()}) {
        INFO(p);
        CHECK_FALSE(path(p).empty());
    }
    // A place under another name.
    const std::string ok = (r.project / "notes.txt").string();
    CHECK(ask("read_file", json{{"Path", ok}, {"ImageOptions", {{"MediaResolution", "high"}}}}).empty());
    CHECK_FALSE(ask("read_file", json{{"Path", ok}, {"AlsoPath", (r.outside / "secret.txt").string()}}).empty());
    CHECK_FALSE(ask("read_file", json{{"Path", ok}, {"Paths", json::array({"/x"})}}).empty());
    CHECK_FALSE(ask("read_file", json{{"Paths", json::array({ok})}}).empty());
    // A conversation's id cannot name another place.
    for (const char* id : {"..", "", "../brain/another-chat-0001", "another-chat-0001/../another-chat-0001"}) {
        INFO(id);
        CHECK_FALSE(ai::geminiGuardRefusal(json{{"conversationId", id}, {"toolCall", {{"name", "read_file"},
                                                                                   {"args", {{"Path", (r.agy / "brain" / "another-chat-0001" / "media_0.png").string()}}}}}},
                                           policy)
                        .empty());
    }
    for (const json& bad : {json(), json::array(), json{{"toolCall", 3}}, json{{"toolCall", {{"name", 3}}}}, json{{"tool_name", "Read"}},
                            json{{"toolCall", {{"name", "read_file"}, {"args", 3}}}}, json{{"toolCall", {{"name", "read_file"}}}}}) {
        INFO(bad.dump());
        CHECK_FALSE(ai::geminiGuardRefusal(bad, policy).empty());
    }
    // The policy file: exactly this shape, whole paths only.
    ai::GeminiGuardPolicy back;
    CHECK(ai::parseGeminiGuardPolicy(policy.toJson(), back));
    CHECK(back.toJson() == policy.toJson());
    for (const char* key : {"home", "folders", "closed", "shut", "server"}) {
        json j = policy.toJson();
        j.erase(key);
        CHECK_FALSE(ai::parseGeminiGuardPolicy(j, back));
    }
    // Each role's server is its own: another role's is refused, and so are its notes.
    ai::GeminiGuardPolicy engine = policy;
    engine.server = "avgen-engine";
    REQUIRE(ai::parseGeminiGuardPolicy(engine.toJson(), back));
    const auto toServer = [&](const char* name) {
        return ai::geminiGuardRefusal(json{{"conversationId", "another-chat-0001"}, {"toolCall", {{"name", "call_mcp_tool"}, {"args", {{"ServerName", name}, {"ToolName", "x"}}}}}}, back);
    };
    CHECK(toServer("avgen-engine").empty());
    CHECK_FALSE(toServer("avgen").empty());
    CHECK_FALSE(toServer("avgen-art").empty());
    for (const char* name : {"", "other", "avgen-", "avgen-a/b", "avgen-..", "Avgen"}) {
        json j = policy.toJson();
        j["server"] = name;
        INFO(name);
        CHECK_FALSE(ai::parseGeminiGuardPolicy(j, back));
    }
    json relative = policy.toJson();
    relative["folders"].push_back("here");
    CHECK_FALSE(ai::parseGeminiGuardPolicy(relative, back));
}

TEST_CASE("Gemini's sandbox is not written for places that would open too much", "[ai][gemini][security][adr3400]") {
    const Rig r("profile");
    fs::create_directories(r.root / "run");
    fs::create_directories(r.root / "tmp");
    ai::GeminiSandbox good{r.home, r.root / "run", AVGEN_FAKE_AGY, AVGEN_ATTACH_HELPER, {r.project}, {}, r.root / "tmp", r.root / "tmp", r.root / "s.sock"};
    const auto profile = ai::geminiSandboxProfile(good);
    REQUIRE(profile.has_value());
    for (const char* elsewhere : {"/Users", "/Volumes", "/private/tmp", "/private/var/tmp"}) { // other accounts, disks and shared folders
        INFO(elsewhere);
        CHECK(profile->find("(subpath \"" + std::string(elsewhere) + "\")") != std::string::npos);
    }
    const auto bad = [&](auto change) {
        ai::GeminiSandbox b = good;
        change(b);
        return !ai::geminiSandboxProfile(b).has_value();
    };
    CHECK(bad([&](auto& b) { b.folders = {r.home}; }));
    CHECK(bad([&](auto& b) { b.folders = {r.home.parent_path()}; }));
    CHECK(bad([&](auto& b) { b.folders = {r.home / ".gemini"}; }));
    CHECK(bad([&](auto& b) { b.folders = {r.agy / "brain"}; }));
    CHECK(bad([&](auto& b) { b.folders = {r.root / "run"}; }));
    CHECK(bad([&](auto& b) { b.folders = {"relative"}; }));
    CHECK(bad([&](auto& b) { b.folders = {r.root / "a\"b"}; }));
    CHECK(bad([&](auto& b) { b.run = r.home / ".gemini" / "run"; }));
    CHECK(bad([&](auto& b) { b.run = r.root; }));
    CHECK(bad([&](auto& b) { b.run = "/"; }));
    CHECK(bad([&](auto& b) { b.temp.clear(); }));
    CHECK(bad([&](auto& b) { b.socket.clear(); }));
    CHECK(bad([&](auto& b) { b.server = "a/b"; }));
    CHECK(bad([&](auto& b) { b.server.clear(); }));
    CHECK(bad([&](auto& b) { b.helper = r.root / "helper"; })); // beside the home folder: its folder would open it
    CHECK(bad([&](auto& b) { b.closed = {"relative"}; }));
    CHECK(ai::systemTempFolder().is_absolute());
    CHECK(ai::systemCacheFolder().is_absolute());
}

// The whole profile as a file, for whoever changes a rule and whoever reviews it. AVGEN_UPDATE_GEMINI_SANDBOX=1 writes it.
TEST_CASE("Gemini's sandbox profile is the reviewed one", "[ai][gemini][security][adr3400]") {
#ifndef __APPLE__
    SKIP("the profile is macOS's");
#endif
    const fs::path home = "/Users/a-person";
    const fs::path temp = "/private/var/folders/aa/a-person/T";
    const fs::path project = home / "Documents" / "AV Gen" / "My Song";
    const ai::FileAccessEnv access{home, home, home / "Library" / "Application Support" / "avgen", temp};
    const auto profile = ai::geminiSandboxProfile({home, temp / "avgen-gemini" / "p-1" / "avgen", home / ".local" / "bin" / "agy",
                                                   "/Applications/AV Gen.app/Contents/MacOS/avgen", {project, home / "Documents" / "AV Gen"},
                                                   ai::deniedReadPaths(access), temp, "/private/var/folders/aa/a-person/C",
                                                   temp / "avgen-gemini" / "p-1" / "avgen.sock", "avgen", {}, "a-mark"});
    REQUIRE(profile.has_value());
    const fs::path file = fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "agy" / "sandbox.sb";
    if (const char* update = std::getenv("AVGEN_UPDATE_GEMINI_SANDBOX"); update != nullptr && std::string(update) == "1") {
        gemini::put(file, *profile);
    }
    CHECK(*profile == gemini::textOf(file));
}
