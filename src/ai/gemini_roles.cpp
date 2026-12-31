#include "ai/gemini_roles.hpp"

#include "ai/context.hpp"
#include "ai/file_access.hpp"
#include "ai/studio_plugin.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <utility>

namespace avgen::ai {
namespace fs = std::filesystem;

namespace {

constexpr std::array<GeminiModel, 2> kModels{{{"gemini-helium", "Gemini Helium"}, {"gemini-4-hydrogen", "Gemini Hydrogen"}}};
constexpr std::array<const char*, 4> kEfforts{"low", "medium", "high", "xhigh"};

// In this order: a longer phrase before one that is part of it. A line break counts as a space, on both sides.
constexpr std::pair<const char*, const char*> kWords[] = {
    {"AV Gen's tools reach you as MCP tools of the \"avgen\" server: a tool this text calls parameter.set is mcp__avgen__parameter_set "
     "(the dot becomes an underscore).",
     "AV Gen's tools reach you as MCP tools of the \"avgen\" server: a tool this text calls parameter.set is parameter_set there (the dot "
     "becomes an underscore)."},
    {"You may search and read the web (WebSearch, WebFetch) for research.", "You may search the web (search_web) and read its pages (web.read_page) for research."},
    {"You may also search and read the web (WebSearch, WebFetch) for research.",
     "You may also search the web (search_web) and read its pages (web.read_page) for research."},
    {"save it with reference.fetch_image and the image file's own https URL: it lands in references/web/",
     "save it with reference.fetch_image and the image file's own https URL, which web.read_page gives for each picture on a page: it "
     "lands in references/web/"},
    {"list (Glob), search (Grep) and Read files", "list (files.list), search (files.search) and read (read_file) files"},
    {"list (Glob), search (Grep) and Read everything", "list (files.list), search (files.search) and read (read_file) everything"},
    {"You may Read files", "You may read (read_file) files"},
    {"which you may not Read", "which you may not read"},
    {"Look with Read.", "Look with read_file."},
    {"The art agent Reads the", "The art agent reads the"},
    {", Read /", ", read /"},
    {"music, Read ", "music, read "},
    {"Settings > Claude", "Settings > Gemini"},
    // Delegation.
    {"to a subagent with the Agent tool (subagent_type below)", "to an agent with agent.start (its role below)"},
    {"The Agent call answers as soon as the agent has started, and its report reaches you by itself when it ends:",
     "agent.start answers as soon as the agent has started, and its report reaches you by itself, as a message that begins with \"Report "
     "from\", when it ends:"},
    {"TaskStop stops one agent", "agent.stop stops one agent"},
};

// `from` found in `text` with any run of blanks for each space. Replaced everywhere.
void replaceAll(std::string& text, std::string_view from, std::string_view to) {
    for (std::size_t at = 0; at < text.size();) {
        std::size_t i = at;
        std::size_t k = 0;
        while (k < from.size() && i < text.size()) {
            if (from[k] == ' ') {
                const std::size_t start = i;
                while (i < text.size() && (text[i] == ' ' || text[i] == '\n')) {
                    ++i;
                }
                if (i == start) {
                    break;
                }
                ++k;
            } else if (from[k] == text[i]) {
                ++k;
                ++i;
            } else {
                break;
            }
        }
        if (k == from.size()) {
            text.replace(at, i - at, to);
            at += to.size();
        } else {
            ++at;
        }
    }
}

// Claude Code loads an agent's skills itself. agy has no such thing for a role file, so the agent is told where they are.
std::string skillsText(const std::vector<std::string>& skills, const fs::path& pluginDir) {
    if (pluginDir.empty() || skills.empty()) {
        return {};
    }
    std::string out = "\n\nSKILLS. These files hold the methods this text calls skills. Read the first two before you start, and each other one when "
                      "your work needs it. Where one says Glob, Grep or Read, use files.list, files.search or read_file; where one says "
                      "Settings > Claude, it is Settings > Gemini.";
    for (const std::string& s : skills) {
        const std::string name = s.substr(s.find(':') + 1);
        out += fmt::format("\n- {}: {}", name, (pluginDir / "skills" / name / "SKILL.md").string());
    }
    return out;
}

} // namespace

std::span<const GeminiModel> geminiModels() { return kModels; }
std::span<const char* const> geminiEfforts() { return kEfforts; }

bool knownGeminiModel(std::string_view id) {
    return std::ranges::any_of(kModels, [&](const GeminiModel& m) { return id == m.id; });
}

bool knownGeminiEffort(std::string_view effort) { return std::ranges::find(kEfforts, effort) != kEfforts.end(); }

std::string geminiModelId(std::string_view model, std::string_view effort) {
    return fmt::format("{}-{}", knownGeminiModel(model) ? model : std::string_view(kModels[0].id), knownGeminiEffort(effort) ? effort : "high");
}

std::string geminiModelName(std::string_view id) {
    for (const GeminiModel& m : kModels) {
        if (id == m.id || id.starts_with(std::string(m.id) + "-")) {
            return m.name;
        }
    }
    return std::string(id);
}

std::string geminiWords(std::string text) {
    for (const auto& [from, to] : kWords) {
        replaceAll(text, from, to);
    }
    return text;
}

std::string geminiRoleText(const std::vector<fs::path>& readableFolders, const std::vector<AgentRole>& agents, int maxConcurrent,
                           const fs::path& pluginDir) {
    return geminiWords(claudeRoleText() + readableFoldersRoleText(readableFolders) + delegationRoleText(agents, maxConcurrent) +
                       orchestratorSkillText(pluginDir));
}

std::vector<AgentRole> geminiAgentRoles(const ArtApps& apps, const AgentPlan& plan, std::string_view defaultModel, const fs::path& pluginDir) {
    std::vector<AgentRole> roles = agentRoles(apps, plan, !pluginDir.empty());
    for (AgentRole& r : roles) {
        const AgentChoice& choice = r.name == "engine" ? plan.engine : r.name == "art" ? plan.art : plan.reviewer;
        r.effort = knownGeminiEffort(choice.effort) ? choice.effort : r.name == "engine" ? "medium" : "high";
        r.model = geminiModelId(choice.model.empty() ? defaultModel : std::string_view(choice.model), r.effort);
        r.prompt = geminiWords(r.prompt) + skillsText(r.skills, pluginDir);
        // The names agy knows them by: a skill of a plugin is Claude Code's.
        r.skills.clear();
    }
    return roles;
}

} // namespace avgen::ai
