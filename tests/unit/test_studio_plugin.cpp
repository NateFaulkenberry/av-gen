// ADR-2452 (C2 Piece 7): Studio's skills plugin. The folder is tracked (resources/studio-plugin), found at run time from the
// app's location, passed to Claude Code as --plugin-dir only when delegation is on, and named in the engine and art agents'
// `skills`. The orchestrator preloads none; it may Read the audio-analysis one (ADR-3200).

#include "ai/agent_roles.hpp"
#include "ai/claude_session.hpp"
#include "ai/studio_plugin.hpp"
#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "music/timeline.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path sourcePlugin() { return fs::path(AVGEN_SOURCE_DIR) / "resources" / "studio-plugin"; }

std::string slurp(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

ai::ClaudeSessionConfig baseConfig() {
    ai::ClaudeSessionConfig c;
    c.executable = "/usr/local/bin/claude";
    c.configDir = "/acc";
    c.projectDir = "/p";
    c.projectKey = "p-1";
    c.relayExecutable = "/app/avgen";
    c.runParentDir = "/tmp";
    c.roleText = "role";
    return c;
}

} // namespace

TEST_CASE("The tracked plugin is a plugin, and its skills are the ones the agents name", "[ai][skills][adr2452]") {
    const fs::path dir = sourcePlugin();
    REQUIRE(ai::isStudioPlugin(dir));
    const json manifest = json::parse(slurp(dir / ".claude-plugin" / "plugin.json"));
    CHECK(manifest.at("name") == ai::kStudioPluginName);
    // Every skill the agents preload exists, under `<plugin>:<front-matter name>`.
    std::vector<std::string> found;
    for (const auto& entry : fs::directory_iterator(dir / "skills")) {
        const std::string text = slurp(entry.path() / "SKILL.md");
        std::smatch m;
        REQUIRE(std::regex_search(text, m, std::regex("\nname: ([a-z-]+)\n")));
        CHECK(m[1].str() == entry.path().filename().string());
        CHECK(text.rfind("---\n", 0) == 0);
        CHECK(text.find("\ndescription: ") != std::string::npos);
        found.push_back(std::string(ai::kStudioPluginName) + ":" + m[1].str());
    }
    std::vector<std::string> named = ai::studioSkillNames();
    std::sort(found.begin(), found.end());
    std::sort(named.begin(), named.end());
    CHECK(found == named);
}

TEST_CASE("The Blender hand-off skill warns that a second UV map read in Cycles can crash Blender", "[ai][skills][crash]") {
    std::ifstream in(sourcePlugin() / "skills" / "art-handoff" / "SKILL.md");
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    CHECK(text.find("can crash") != std::string::npos);
    CHECK(text.find("UV Map node") != std::string::npos);
    CHECK(text.find("CORNER") != std::string::npos);
}

TEST_CASE("The skills never have an agent bring in a song to test with", "[ai][skills][music]") {
    const auto text = [](const char* name) {
        // Joined into one line, so that a wording check does not depend on where a sentence wraps.
        return std::regex_replace(slurp(sourcePlugin() / "skills" / name / "SKILL.md"), std::regex("\\s+"), " ");
    };
    CHECK(text("audio-analysis").find("never import one to try the tools or a link on") != std::string::npos);
    CHECK(text("audio-visual-direction").find("never import any to check with") != std::string::npos);
    CHECK(text("scene-authoring").find("never import a song or sound to stand in for the input") != std::string::npos);
    CHECK(text("scene-authoring").find("only when the person asked for that sound in this project") != std::string::npos);
}

TEST_CASE("The plugin's tracked files name no user, machine or ADR", "[ai][skills][adr2452][security]") {
    for (const auto& entry : fs::recursive_directory_iterator(sourcePlugin())) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string text = slurp(entry.path());
        INFO(entry.path().string());
        CHECK(text.find("/Users/") == std::string::npos);
        CHECK(text.find("/home/") == std::string::npos);
        CHECK(text.find("@") == std::string::npos);
        CHECK(text.find("~/.claude") == std::string::npos);
        CHECK_FALSE(std::regex_search(text, std::regex("ADR-[0-9]")));
    }
}

TEST_CASE("The plugin folder is found from the app's location, and a folder that is not a plugin is not taken",
          "[ai][skills][adr2452]") {
    const fs::path root = fs::temp_directory_path() / "avgen_studio_plugin_find";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "Contents" / "MacOS", ec);
    const fs::path exe = root / "Contents" / "MacOS" / "avgen";
    // A bundle with a half-made plugin is not a plugin.
    fs::create_directories(root / "Contents" / "Resources" / "studio-plugin" / ".claude-plugin", ec);
    std::ofstream(root / "Contents" / "Resources" / "studio-plugin" / ".claude-plugin" / "plugin.json") << "{}";
    CHECK_FALSE(ai::isStudioPlugin(root / "Contents" / "Resources" / "studio-plugin"));
    const auto candidates = ai::studioPluginCandidates(exe);
    REQUIRE(candidates.size() >= 3);
    CHECK(candidates[0] == exe.parent_path() / "studio-plugin");
    CHECK(candidates[1] == exe.parent_path() / ".." / "Resources" / "studio-plugin");
    // A whole plugin copied beside the executable is found, absolute.
    fs::copy(sourcePlugin(), exe.parent_path() / "studio-plugin", fs::copy_options::recursive, ec);
    const fs::path found = ai::studioPluginDir(exe);
    CHECK(found.is_absolute());
    CHECK(found.filename() == "studio-plugin");
    CHECK(fs::equivalent(found, exe.parent_path() / "studio-plugin"));
    fs::remove_all(root, ec);
    // An app with none of them beside it finds none, or (a development build only) the source tree's copy.
    const fs::path elsewhere = ai::studioPluginDir(fs::path("/nonexistent/app/avgen"));
    CHECK((elsewhere.empty() || fs::equivalent(elsewhere, sourcePlugin())));
}

TEST_CASE("agents.json lists the skills for the engine and art agents only", "[ai][skills][adr2452]") {
    const std::map<std::string, std::string> tickets{{"engine", "a"}, {"art", "b"}};
    const auto withSkills = ai::agentRoles(ai::ArtApps{}, {}, true);
    REQUIRE(withSkills.size() == 3);
    const json file = json::parse(ai::agentsFileText(withSkills, "/app/avgen", {"mcp", "--attach"}, "/run/s", tickets));
    const json base{"avgen-studio:scene-authoring", "avgen-studio:art-handoff"};
    CHECK(file.at("art").at("skills") == base);
    // ADR-3186, ADR-3200: the engine agent also preloads the shader-layers and audio-analysis skills.
    CHECK(file.at("engine").at("skills") ==
          json{"avgen-studio:scene-authoring", "avgen-studio:art-handoff", "avgen-studio:shader-layers",
               "avgen-studio:audio-analysis",
               "avgen-studio:audio-visual-direction"});
    CHECK(file.size() == 2); // no orchestrator entry: it is the main thread, and preloads nothing
    // Without the plugin the definitions carry no `skills` key at all.
    const json bare = json::parse(ai::agentsFileText(ai::agentRoles(ai::ArtApps{}), "/app/avgen", {"mcp", "--attach"}, "/run/s", tickets));
    for (const char* role : {"engine", "art"}) {
        CHECK_FALSE(bare.at(role).contains("skills"));
    }
    // The art lane's text carries them too, and the application chooser once any application can run; the engine agent
    // never preloads the art skills.
    const auto blender = ai::agentRoles(ai::ArtApps::blenderOnly(true), {}, true);
    CHECK(blender[1].skills ==
          std::vector<std::string>{"avgen-studio:scene-authoring", "avgen-studio:art-handoff", "avgen-studio:art-apps",
                                   "avgen-studio:rigged-models", "avgen-studio:tiling-materials",
                                   "avgen-studio:character-performance", "avgen-studio:filmed-takes"});
    CHECK(blender.front().skills == std::vector<std::string>{"avgen-studio:scene-authoring", "avgen-studio:art-handoff",
                                                             "avgen-studio:shader-layers", "avgen-studio:audio-analysis",
                                                             "avgen-studio:audio-visual-direction"});
    // Switching a role off (Settings) leaves the other with its skills.
    ai::AgentPlan plan;
    plan.engine.enabled = false;
    const auto onlyArt = ai::agentRoles(ai::ArtApps{}, plan, true);
    REQUIRE(onlyArt.size() == 2); // and the reviewer (ADR-3371), which preloads none
    CHECK(onlyArt[0].skills == std::vector<std::string>{"avgen-studio:scene-authoring", "avgen-studio:art-handoff"});
}

TEST_CASE("The launch carries --plugin-dir only with delegation, and with agents off it is unchanged", "[ai][skills][adr2452]") {
    const std::string session = "11111111-1111-4111-8111-111111111111";
    ai::ClaudeSessionConfig c = baseConfig();
    const auto before = ai::claudeArguments(c, "/run/mcp.json", session, std::nullopt);
    // A plugin folder but no agents (the person switched both off): the launch is exactly today's.
    c.pluginDir = "/app/studio-plugin";
    CHECK(ai::claudeArguments(c, "/run/mcp.json", session, std::nullopt) == before);
    CHECK(std::find(before.begin(), before.end(), "--plugin-dir") == before.end());
    // Agents on, the plugin folder resolved: --plugin-dir <that folder>, once.
    c.agents = ai::agentRoles(ai::ArtApps{}, {}, true);
    const auto on = ai::claudeArguments(c, "/run/mcp.json", session, std::nullopt, fs::path("/run/agents.json"));
    REQUIRE(std::count(on.begin(), on.end(), "--plugin-dir") == 1);
    CHECK(*(std::find(on.begin(), on.end(), "--plugin-dir") + 1) == "/app/studio-plugin");
    // Agents on but no plugin found: nothing is passed.
    c.pluginDir.clear();
    c.agents = ai::agentRoles(ai::ArtApps{});
    const auto none = ai::claudeArguments(c, "/run/mcp.json", session, std::nullopt, fs::path("/run/agents.json"));
    CHECK(std::find(none.begin(), none.end(), "--plugin-dir") == none.end());
    // The isolation flags are untouched either way.
    for (const auto* args : {&on, &none}) {
        CHECK(std::find(args->begin(), args->end(), "--strict-mcp-config") != args->end());
        const auto src = std::find(args->begin(), args->end(), "--setting-sources");
        REQUIRE(src != args->end());
        CHECK(*(src + 1) == "user");
    }
}

// A skill that names a tool or an argument that does not exist sends an agent into refusals. In this skill every tool is
// written in backticks as `namespace.name`, with any arguments beside it in braces: names alone (`{stems, start}`) or an
// example call with bare keys (`{resolution: "section"}`), which must also hold values the schema takes.
TEST_CASE("Every setting of a touched thing that the skills name exists", "[ai][skills][contact]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.setCompositionJson(json::parse(R"({"format": "avgen-scene", "version": 1, "name": "one", "nodes": [{"name": "it", "kind": "procedural",
        "procedural": {"source": {"kind": "box", "size": [1, 1, 1]}, "distribution": {"kind": "single"}}}]})")).has_value());
    int named = 0;
    const std::regex setting(R"(nodes/\{other\}/([A-Za-z/]+))");
    for (const auto& entry : fs::directory_iterator(sourcePlugin() / "skills")) {
        const std::string text = slurp(entry.path() / "SKILL.md");
        for (auto it = std::sregex_iterator(text.begin(), text.end(), setting); it != std::sregex_iterator(); ++it) {
            INFO(entry.path().filename().string() << " names " << it->str());
            CHECK(engine.params().find("nodes/it/" + (*it)[1].str()) != nullptr);
            ++named;
        }
    }
    CHECK(named >= 2); // the pattern still finds them
}

TEST_CASE("Every tool and argument the music skills name exists", "[ai][skills][music]") {
    const std::string skill = GENERATE("audio-analysis", "audio-visual-direction");
    CAPTURE(skill);
    ai::ToolRegistry registry;
    api::registerAllTools(registry);
    const std::string text = slurp(sourcePlugin() / "skills" / skill / "SKILL.md");
    std::set<std::string> features;
    for (const auto& f : music::timelineFeatures()) {
        features.insert(std::string(f.name));
    }
    const std::regex span("`([^`]+)`");
    const std::regex toolLike(R"(^([a-z_]+\.[a-z_]+)(?: (\{.*\}))?$)");
    int tools = 0;
    int calls = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), span); it != std::sregex_iterator(); ++it) {
        const std::string code = (*it)[1].str();
        INFO("in the skill: `" << code << "`");
        std::smatch m;
        if (!std::regex_match(code, m, toolLike)) {
            // An argument with a value outside a call would go unchecked; a dotted name in another shape would too.
            CHECK(code.find(": ") == std::string::npos);
            CHECK(code.find('.') == std::string::npos);
            continue;
        }
        ++tools;
        const ai::Tool* tool = registry.find(m[1].str());
        CHECK(tool != nullptr);
        if (tool == nullptr || !m[2].matched) {
            continue;
        }
        ++calls;
        const json& schema = tool->definition.inputSchema;
        const json properties = schema.value("properties", json::object());
        const std::string braces = m[2].str();
        if (braces.find(':') == std::string::npos) {
            const std::regex word("[A-Za-z]+");
            for (auto w = std::sregex_iterator(braces.begin(), braces.end(), word); w != std::sregex_iterator(); ++w) {
                INFO("argument " << w->str());
                CHECK(properties.contains(w->str()));
            }
            continue;
        }
        const json args = json::parse(std::regex_replace(braces, std::regex(R"(([{,] ?)([A-Za-z]+):)"), "$1\"$2\":"), nullptr, false);
        REQUIRE(args.is_object());
        for (const auto& [key, value] : args.items()) {
            INFO("argument " << key);
            REQUIRE(properties.contains(key));
            CHECK_FALSE(ai::validateAgainstSchema(properties.at(key), value, key).has_value());
        }
        for (const json& f : args.value("features", json::array())) {
            INFO("feature " << f);
            CHECK(features.contains(f.get<std::string>()));
        }
    }
    CHECK(tools >= 10); // the pattern still finds them
    CHECK(calls >= (skill == "audio-analysis" ? 3 : 1));
}

TEST_CASE("The orchestrator may read the two music skills, only with the plugin and only those folders",
          "[ai][skills][music][security]") {
    const std::string session = "11111111-1111-4111-8111-111111111111";
    const auto allowed = [&](const ai::ClaudeSessionConfig& c, const std::optional<fs::path>& agentsFile) {
        const auto args = ai::claudeArguments(c, "/run/mcp.json", session, std::nullopt, agentsFile);
        return *(std::find(args.begin(), args.end(), "--allowedTools") + 1);
    };
    const std::string rule = "Read(//app/studio-plugin/skills/audio-analysis/**)";
    ai::ClaudeSessionConfig c = baseConfig();
    c.pluginDir = "/app/studio-plugin";
    CHECK(allowed(c, std::nullopt).find("studio-plugin") == std::string::npos); // agents off: no plugin, no rule
    c.agents = ai::agentRoles(ai::ArtApps{}, {}, true);
    const std::string on = allowed(c, fs::path("/run/agents.json"));
    CHECK(on.find(rule) != std::string::npos);
    CHECK(on.find("Read(//app/studio-plugin/skills/audio-visual-direction/**)") != std::string::npos);
    std::size_t rules = 0;
    for (std::size_t at = on.find("studio-plugin"); at != std::string::npos; at = on.find("studio-plugin", at + 1)) {
        ++rules;
    }
    CHECK(rules == 2); // those two folders, once each
    // The sentence names the file the rule opens, and it is a real one in the tracked plugin.
    const std::string text = ai::orchestratorSkillText(c.pluginDir);
    CHECK(text.find("/app/studio-plugin/skills/audio-analysis/SKILL.md") != std::string::npos);
    CHECK(text.find("/app/studio-plugin/skills/audio-visual-direction/SKILL.md") != std::string::npos);
    for (const fs::path& folder : ai::orchestratorSkillFolders(sourcePlugin())) {
        CHECK(fs::is_regular_file(folder / "SKILL.md"));
    }
    // No plugin, or a path a rule cannot carry: neither the rule nor the sentence.
    for (const char* dir : {"", "/app (copy)/studio-plugin"}) {
        c.pluginDir = dir;
        CHECK(ai::orchestratorSkillText(dir).empty());
        CHECK(allowed(c, fs::path("/run/agents.json")).find("audio-analysis") == std::string::npos);
    }
}
