#pragma once

// Studio's own skills for its delegated agents (ADR-2452; the C2 plan, Piece 7).
//
// `resources/studio-plugin/` is a Claude Code plugin tracked in the repository: a scene-authoring reference and an
// art-handoff convention sheet. The control plane passes it to the child as `--plugin-dir <resolved>` and names the two
// skills in the engine and art agents' `skills` field, so Claude Code preloads them into those agents' context. The
// orchestrator preloads none: it may Read one, audio-analysis, when a request depends on the music (ADR-3200).
//
// The folder is found at run time from where the app is installed, never from a path written into a tracked file.

#include "ai/art_apps.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

// The plugin's name; Claude Code namespaces its skills with it.
inline constexpr const char* kStudioPluginName = "avgen-studio";

// Every skill the plugin carries, as the agent definition names them: "avgen-studio:scene-authoring",
// "avgen-studio:art-handoff", "avgen-studio:art-apps", "avgen-studio:houdini-authoring".
[[nodiscard]] const std::vector<std::string>& studioSkillNames();
// The ones `role` preloads: scene-authoring and art-handoff for the engine and art agents; shader-layers and
// audio-analysis for the engine agent; for the art agent also the
// application chooser (art-apps) when any application can run (ADR-3091); an application's own skill when it can
// (rigged-models is Blender's: editing a supplied rig as a copy, authoring and retargeting clips).
[[nodiscard]] std::vector<std::string> studioSkillsFor(std::string_view role, const ArtApps& apps);

// The skill folders the orchestrator may Read (audio-analysis, audio-visual-direction), and the sentences of its role text that say when. A Read rule on those
// folders rather than Claude Code's Skill tool: that tool would also offer the person's own skills to a session that has
// none today. Empty with no plugin, or when the path cannot be written as a rule: the text never names a file that the
// rules would refuse.
[[nodiscard]] std::vector<std::filesystem::path> orchestratorSkillFolders(const std::filesystem::path& pluginDir);
[[nodiscard]] std::string orchestratorSkillText(const std::filesystem::path& pluginDir);

// The places the plugin folder can be, in order, for an app whose executable is `executable`: beside it
// (`<exe dir>/studio-plugin`), in an app bundle (`<exe dir>/../Resources/studio-plugin`), in an install tree
// (`<exe dir>/../share/avgen/studio-plugin`), and, in a development build only, the source tree's copy.
[[nodiscard]] std::vector<std::filesystem::path> studioPluginCandidates(const std::filesystem::path& executable);

// The first candidate that is a plugin (it holds `.claude-plugin/plugin.json` and every skill's SKILL.md), absolute and
// normalised; empty when none is. Not finding it is not an error: the agents then run without the skills.
[[nodiscard]] std::filesystem::path studioPluginDir(const std::filesystem::path& executable);
// The same check for one folder.
[[nodiscard]] bool isStudioPlugin(const std::filesystem::path& dir);

} // namespace avgen::ai
