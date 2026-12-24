#pragma once

// The character tools of the art lane (ADR-3283): a supplied two-legged character is looked at once, motions are added to the
// project with where they came from, and a performance written as data (ai/performance_format) becomes a clip on that character,
// is looked at, measured and published as a GLB.
//
// Blender does the work, by Studio's own fixed scripts (src/ai/character_motion, compiled into the binary) through the lane's
// own `blender.run`: the same sandbox, folders, limits, cut-off by a show and process group. No agent-written code is in it; what the
// agent wrote goes along as checked data. Every path is resolved and stays in the project, every name is a plain name, and what is
// read back from art/ (which any run may write) is read through no link and checked again.
//
//   art/characters/<character>/character.json      the skeleton: which bone is which part, the size, the clips it came with
//   art/motions/<motion>/source.<ext>, motion.json the file, its licence, its source and credit, which bone is which part
//   art/performances/<character>/<performance>/take-NNN/{performance.json, take.glb, made.json}   never overwritten
//   art/performances/<character>/published.json    what the published GLB holds
//   art/out/<asset>.glb                            the character with its own clips and every published performance

#include "ai/tool_api.hpp"
#include "api/session.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

struct CharacterModule {
    const char* name;
    const char* source;
};
// The Python modules, in the order they load (generated at build time).
[[nodiscard]] const std::vector<CharacterModule>& characterModules();

struct CharacterToolSpec {
    std::string name;
    std::string title;
    std::string description;
    bool readOnly = false;
    bool launchesApp = false;
};
[[nodiscard]] const std::vector<CharacterToolSpec>& characterToolSpecs();
[[nodiscard]] bool isCharacterTool(std::string_view name);
[[nodiscard]] std::vector<Tool> characterToolDefinitions();

// The Blender script of one job: the modules and the job's data in one base64 text, so nothing in a name can become code.
[[nodiscard]] std::string characterScript(const std::string& job, const nlohmann::json& args);

// Runs one job in Blender. The job's answer is `answer.json` in `args.folder`; the result here only says how the run went.
using CharacterRun = std::function<api::CallResult(const std::string& job, const nlohmann::json& args, int timeoutSeconds)>;

// One character tool in `project`. One at a time (the lane's).
[[nodiscard]] api::CallResult callCharacterTool(const std::string& tool, const nlohmann::json& arguments,
                                                const std::filesystem::path& project, const CharacterRun& run);

} // namespace avgen::ai
