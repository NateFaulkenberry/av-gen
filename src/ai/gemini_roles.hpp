#pragma once

// What Gemini is told, and as which model (ADR-3400). The knowledge is the one text Claude gets (ai/context.hpp,
// ai/agent_roles.hpp); only the names of the tools and settings differ, because the two programs' own tools differ. A Claude
// word left in would send the model after a tool it does not have, so a test holds the texts to that.

#include "ai/agent_roles.hpp"
#include "ai/art_apps.hpp"

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

struct GeminiModel {
    const char* id;   // without the effort: "gemini-helium"
    const char* name; // as agy names it
};
// Google's own models, the first the default. agy also lists models of other makers, which Studio does not offer.
[[nodiscard]] std::span<const GeminiModel> geminiModels();
[[nodiscard]] std::span<const char* const> geminiEfforts(); // "low" ... "xhigh"
[[nodiscard]] bool knownGeminiModel(std::string_view id);
[[nodiscard]] bool knownGeminiEffort(std::string_view effort);
// agy takes the effort as the end of the model's name. An unknown or empty choice is the default model, or `high`.
[[nodiscard]] std::string geminiModelId(std::string_view model, std::string_view effort);
// "Gemini Helium" for "gemini-helium" and for "gemini-helium-high".
[[nodiscard]] std::string geminiModelName(std::string_view id);

// Claude's text with Gemini's tools.
[[nodiscard]] std::string geminiWords(std::string text);
[[nodiscard]] std::string geminiRoleText(const std::vector<std::filesystem::path>& readableFolders, const std::vector<AgentRole>& agents,
                                         int maxConcurrent, const std::filesystem::path& pluginDir);
// The agents, `model` a whole model id. Medium effort for the engine agent and High for the others, unless `plan` says.
[[nodiscard]] std::vector<AgentRole> geminiAgentRoles(const ArtApps& apps, const AgentPlan& plan, std::string_view defaultModel,
                                                      const std::filesystem::path& pluginDir);

} // namespace avgen::ai
