// ADR-3400: what Studio gives Claude Code, byte for byte.
//
// The recordings in tests/fixtures/claude-launch/ were made on the tree as it was before AV Gen had a second assistant, by
// this file and nothing else changed. Each holds a launch as `claude` sees it: the argument list, what the environment
// gains and loses against Studio's own, the working directory, the files the options name with their modes, the open file
// descriptors, every line written to its input, and how it is ended.
//
// Only what is random or a path of this machine is replaced (`Mask`), numbered in the order it first appears, so a value
// that stops being the same value shows. Studio's own long texts (the role texts) are given by length and hash: they belong
// to other features and change with them.
//
// A change to what Claude Code is given, when it is meant: run the test with AVGEN_UPDATE_CLAUDE_LAUNCH=1 and read the diff.
//
// Each case works in a new folder of its own under the temporary folder and leaves it there: this file deletes nothing.

#include "ai/art_lane.hpp"
#include "ai/claude_env.hpp"
#include "ai/control_plane.hpp"
#include "api/engine_host.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

class Mask {
public:
    void path(const std::string& value, const std::string& name) {
        if (!value.empty()) {
            paths_.emplace_back(value, name);
        }
    }
    std::string operator()(std::string s) {
        std::vector<std::pair<std::string, std::string>> longest = paths_;
        std::stable_sort(longest.begin(), longest.end(),
                         [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
        for (const auto& [value, name] : longest) {
            for (std::size_t at = 0; (at = s.find(value, at)) != std::string::npos; at += name.size()) {
                s.replace(at, value.size(), name);
            }
        }
        static const std::regex kRandom(
            "[0-9a-f]{64}|[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}|p-[0-9a-f]{16}");
        std::string out;
        std::string::const_iterator rest = s.cbegin();
        for (std::sregex_iterator m(s.cbegin(), s.cend(), kRandom), end; m != end; ++m) {
            out.append(rest, m->prefix().second);
            const std::string v = m->str();
            const char* kind = v.size() == 64 ? "TICKET" : v.size() == 36 ? "UUID" : "PROJECT";
            auto [it, fresh] = seen_.try_emplace(v);
            if (fresh) {
                it->second = fmt::format("<{}{}>", kind, ++counts_[kind]);
            }
            out += it->second;
            rest = m->suffix().first;
        }
        out.append(rest, s.cend());
        return out;
    }

private:
    std::vector<std::pair<std::string, std::string>> paths_;
    std::map<std::string, std::string> seen_;
    std::map<std::string, int> counts_;
};

std::string brief(const std::string& masked) {
    std::uint64_t h = 1469598103934665603ULL;
    for (const unsigned char c : masked) {
        h = (h ^ c) * 1099511628211ULL;
    }
    return fmt::format("<{} bytes {:016x}>", masked.size(), h);
}

struct Launches {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    std::unique_ptr<ai::ControlPlane> plane;
    fs::path project;
    ai::ClaudeSetup setup;
    std::vector<std::string> planted{"ANTHROPIC_API_KEY",      "ANTHROPIC_AUTH_TOKEN",      "CLAUDE_CODE_OAUTH_TOKEN",
                                     "CLAUDE_CODE_ENTRYPOINT", "CLAUDE_CODE_FUTURE_MARKER", "CLAUDECODE",
                                     "AVGEN_ATTACH_TICKET",    "CLAUDE_CODE_DISABLE_AUTO_MEMORY"};
    std::map<std::string, std::string> before;

    Launches() {
        std::string templ = (fs::weakly_canonical(fs::temp_directory_path()) / "avgen-launch-XXXXXX").string();
        REQUIRE(::mkdtemp(templ.data()) != nullptr);
        root = templ;
        project = root / "projects" / "Tide";
        for (const fs::path& d : {project, root / "home" / "Desktop", root / "home" / "Music", root / "account", root / "prefs",
                                  root / "tmp"}) {
            fs::create_directories(d);
        }
        for (const std::string& name : planted) {
            if (const char* v = std::getenv(name.c_str())) {
                before[name] = v;
            }
            ::setenv(name.c_str(), "planted", 1);
        }
        plane = std::make_unique<ai::ControlPlane>(engine, &jobs);
        setup.executable = AVGEN_CLAUDE_RECORDER;
        setup.configDir = root / "account";
        setup.account = "test";
        setup.model = "opus";
        setup.effort = "high";
        setup.extraEnvironment = {{"AVGEN_CLAUDE_RECORD", (root / "record").string()}};
        plane->setClaude(setup);
        plane->setRelay(AVGEN_ATTACH_HELPER, {"mcp", "--attach"});
        plane->setProject(project);
        plane->setReadableFolders({}, access());
    }
    ~Launches() {
        plane.reset();
        for (const std::string& name : planted) {
            if (const auto it = before.find(name); it != before.end()) {
                ::setenv(name.c_str(), it->second.c_str(), 1);
            } else {
                ::unsetenv(name.c_str());
            }
        }
    }
    [[nodiscard]] ai::FileAccessEnv access() const { return {root / "home", root / "home", root / "prefs", root / "tmp"}; }

    void waitFor(const std::shared_ptr<ai::AgentTask>& task, bool finish = true) {
        REQUIRE(task != nullptr);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{60};
        while (std::chrono::steady_clock::now() < until && (finish ? !task->finished() : !plane->takesMessages())) {
            plane->pump();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        REQUIRE((finish ? task->finished() : plane->takesMessages()));
    }
    [[nodiscard]] std::vector<json> entries() const {
        std::vector<json> out;
        std::ifstream in(root / "record");
        for (std::string line; std::getline(in, line);) {
            out.push_back(json::parse(line));
        }
        return out;
    }

    // The recording as text: what is compared, and what is kept.
    std::string text() {
        std::string out;
        Mask mask;
        for (const json& e : entries()) {
            if (e.contains("launch")) {
                const json& l = e.at("launch");
                const auto argv = l.at("argv").get<std::vector<std::string>>();
                for (std::size_t i = 0; i + 1 < argv.size(); ++i) {
                    if (argv[i] == "--mcp-config") {
                        mask.path(fs::path(argv[i + 1]).parent_path().string(), "<RUN>");
                    }
                }
                mask.path(AVGEN_CLAUDE_RECORDER, "<CLAUDE>");
                mask.path(AVGEN_ATTACH_HELPER, "<RELAY>");
                mask.path(AVGEN_SOURCE_DIR, "<SOURCE>");
                mask.path(root.string(), "<ROOT>");
                mask.path(root.string().substr(1), "<ROOT>"); // in a rule, after its "//"
                out += "== launch\n";
                for (std::size_t i = 0; i < argv.size(); ++i) {
                    const std::string v = mask(argv[i]);
                    out += "arg " + (i > 0 && argv[i - 1] == "--append-system-prompt" ? brief(v) : v) + "\n";
                }
                out += environment(l.at("env").get<std::vector<std::string>>(), mask);
                out += "cwd " + mask(l.at("cwd").get<std::string>()) + "\n";
                out += fmt::format("own process group {}, open descriptors {}\n", l.at("ownGroup").get<bool>(),
                                   l.at("fds").dump());
                out += fmt::format("run folder mode {:o}\n", l.at("runMode").get<int>());
                for (const auto& [name, f] : l.at("files").items()) {
                    out += fmt::format("-- {} mode {:o}\n", name, f.at("mode").get<int>());
                    std::string body = mask(f.at("text").get<std::string>());
                    if (name == "agents.json") {
                        auto agents = nlohmann::ordered_json::parse(body);
                        REQUIRE(agents.dump(2) + "\n" == body); // its layout, before the long texts are shortened
                        for (auto& [role, a] : agents.items()) {
                            a["prompt"] = brief(a["prompt"].get<std::string>());
                            a["description"] = brief(a["description"].get<std::string>());
                        }
                        body = agents.dump(2) + "\n";
                    }
                    out += body;
                }
            } else if (e.contains("stdin")) {
                // The project's state is the engine's and changes with it; everything around it is what Claude Code reads.
                std::string line = mask(e.at("stdin").get<std::string>());
                const std::string open = "<current-project>\\n";
                const auto a = line.find(open);
                const auto b = line.rfind("\\n</current-project>");
                REQUIRE(a != std::string::npos);
                REQUIRE(b != std::string::npos);
                line.replace(a + open.size(), b - a - open.size(), "<STATE>");
                out += "stdin " + line + "\n";
            } else {
                out += e.dump() + "\n";
            }
        }
        return out;
    }

    // Against this process's own: what is gone, what is new (in order), and that the rest is untouched and in its order.
    static std::string environment(const std::vector<std::string>& given, Mask& mask) {
        const std::vector<std::string> own = ai::claude_env::processEnvironment();
        const auto in = [](const std::vector<std::string>& list, const std::string& e) {
            return std::find(list.begin(), list.end(), e) != list.end();
        };
        std::vector<std::string> gone;
        std::vector<std::string> kept;
        for (const std::string& e : own) {
            if (in(given, e)) {
                kept.push_back(e);
            } else if (e.ends_with("=planted")) { // others (this test run from inside Claude Code) are not the test's
                gone.push_back(e.substr(0, e.find('=')));
            }
        }
        std::vector<std::string> passed;
        std::string added;
        for (const std::string& e : given) {
            if (in(own, e)) {
                passed.push_back(e);
            } else {
                CHECK(passed.size() == kept.size()); // new ones come after everything inherited
                added += "env + " + mask(e) + "\n";
            }
        }
        CHECK(passed == kept);
        std::sort(gone.begin(), gone.end());
        std::string out;
        for (const std::string& g : gone) {
            out += "env - " + g + "\n";
        }
        return out + added;
    }
};

void compare(const std::string& name, const std::string& now) {
    const fs::path file = fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "claude-launch" / (name + ".txt");
    if (const char* update = std::getenv("AVGEN_UPDATE_CLAUDE_LAUNCH"); update != nullptr && std::string(update) == "1") {
        fs::create_directories(file.parent_path());
        std::ofstream(file) << now;
    }
    std::ifstream in(file);
    REQUIRE(in.good());
    const std::string recorded{std::istreambuf_iterator<char>(in), {}};
    CHECK(now == recorded);
}

} // namespace

TEST_CASE("What Claude Code is given has not changed by a byte", "[integration][ai][claude][claude-launch]") {
    Launches s;

    SECTION("a new conversation without agents") {
        ai::AgentPlan none;
        none.engine.enabled = none.art.enabled = none.reviewer.enabled = false;
        s.plane->setAgents(none);
        s.waitFor(s.plane->submit("Make the lanterns \"warmer\", as in assets/été.png"));
        s.plane->shutdown();
        compare("alone", s.text());
    }
    SECTION("agents, their skills, readable folders, a briefing, then the next request in the same process") {
        s.plane->setStudioPluginDir(fs::path(AVGEN_SOURCE_DIR) / "resources" / "studio-plugin");
        s.plane->setReadableFolders({"~/Desktop", (s.root / "home" / "Music").string()}, s.access());
        s.plane->setAgentMayChangeProject(true);
        s.waitFor(s.plane->submit("Add a tree", "Notes: 1. closer"));
        s.waitFor(s.plane->submit("And another"));
        s.plane->shutdown();
        compare("agents", s.text());
    }
    SECTION("a message while it works, then another model: the same conversation is resumed") {
        s.setup.extraEnvironment.emplace_back("AVGEN_CLAUDE_RECORD_TURNS", "2");
        s.plane->setClaude(s.setup);
        const auto task = s.plane->submit("Add a tree");
        s.waitFor(task, false);
        REQUIRE_FALSE(s.plane->deliver("Make it blue").empty());
        s.waitFor(task);
        s.setup.extraEnvironment.pop_back();
        s.setup.model = "sonnet";
        s.setup.effort.clear();
        s.plane->setClaude(s.setup);
        s.waitFor(s.plane->submit("Thank you"));
        s.plane->shutdown();
        compare("resumed", s.text());
    }
    SECTION("Stop") {
        s.setup.extraEnvironment.emplace_back("AVGEN_CLAUDE_RECORD_TURNS", "9");
        s.plane->setClaude(s.setup);
        const auto task = s.plane->submit("Add a tree");
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{60};
        while (s.entries().size() < 2 && std::chrono::steady_clock::now() < until) {
            s.plane->pump();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        s.plane->cancelCurrentTask();
        s.waitFor(task);
        s.plane->shutdown();
        compare("stopped", s.text());
    }
}

// What Claude can ask about the tools: the answers of the assistant's session against those of one made as before AV Gen had
// a second assistant (the catalogue and the art lane's tools, nothing more). Not a recording: the catalogue grows.
TEST_CASE("What Claude Code is told about the tools has not changed by a byte", "[integration][ai][claude][claude-launch]") {
    app::Engine engine{app::EngineMode::Offline};
    api::EngineHost host(engine, api::EngineHostOptions{});
    ai::ControlPlane plane(host, nullptr);
    api::SessionOptions options = ai::studioSessionOptions();
    for (ai::Tool& t : ai::artToolDefinitions()) {
        options.extraTools.push_back(std::move(t));
    }
    auto before = api::Session::create(std::move(options), host);
    REQUIRE(before.has_value());
    plane.session().pump(); // this thread is the host thread
    (*before)->pump();

    CHECK(plane.tools().size() == (*before)->tools().size());
    CHECK(plane.tools().names() == (*before)->tools().names());
    CHECK(plane.tools().domains() == (*before)->tools().domains());
    const auto same = [&](const std::string& tool, const json& args) {
        INFO(tool << " " << args.dump());
        const std::string now = plane.session().call(tool, args).toWire().dump();
        CHECK(now == (*before)->call(tool, args).toWire().dump());
        return now;
    };
    CHECK(same("capability.list", json::object()).find("\"domains\"") != std::string::npos);
    CHECK(same("capability.list_tools", json::object()).find("\"tools\"") != std::string::npos);
    for (const char* domain : {"asset", "files", "agent"}) { // the last two are not there for Claude
        same("capability.list", json{{"domain", domain}});
        same("capability.list_tools", json{{"domain", domain}});
    }
    const json told = plane.session().call("session.info").result.at("tools");
    CHECK(told == (*before)->call("session.info").result.at("tools"));
    CHECK(told.at("supported") == (*before)->tools().size());
}
