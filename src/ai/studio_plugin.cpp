#include "ai/studio_plugin.hpp"

#include "ai/file_access.hpp"

#include <fmt/format.h>

namespace avgen::ai {

namespace fs = std::filesystem;

namespace {
constexpr const char* kSkillFolders[] = {"scene-authoring",   "art-handoff",        "art-apps",
                                         "houdini-authoring", "designer-authoring", "rigged-models",
                                         "painter-authoring", "sampler-authoring", "shader-layers",
                                         "audio-analysis"};
constexpr const char* kOrchestratorSkill = "audio-analysis";
}

const std::vector<std::string>& studioSkillNames() {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> n;
        for (const char* folder : kSkillFolders) {
            n.push_back(fmt::format("{}:{}", kStudioPluginName, folder));
        }
        return n;
    }();
    return names;
}

std::vector<std::string> studioSkillsFor(std::string_view role, const ArtApps& apps) {
    const auto name = [](const char* folder) { return fmt::format("{}:{}", kStudioPluginName, folder); };
    std::vector<std::string> out{name("scene-authoring"), name("art-handoff")};
    if (role == "engine") {
        out.push_back(name("shader-layers")); // ADR-3186: the engine agent writes shader layers; the art agent does not
        out.push_back(name("audio-analysis")); // ADR-3200: it sets feeds and applies sections; the art agent hears no music
    }
    if (role == "art" && apps.any()) {
        out.push_back(name("art-apps"));
    }
    if (role == "art" && apps.available("blender")) {
        out.push_back(name("rigged-models"));
    }
    if (role == "art" && apps.available("houdini")) {
        out.push_back(name("houdini-authoring"));
    }
    if (role == "art" && apps.available("designer")) {
        out.push_back(name("designer-authoring"));
    }
    if (role == "art" && apps.available("painter")) {
        out.push_back(name("painter-authoring"));
    }
    if (role == "art" && apps.available("sampler")) {
        out.push_back(name("sampler-authoring"));
    }
    return out;
}

fs::path orchestratorSkillFolder(const fs::path& pluginDir) {
    if (pluginDir.empty()) {
        return {};
    }
    fs::path folder = pluginDir / "skills" / kOrchestratorSkill;
    return rulePathSafe(folder.string()) ? folder : fs::path{};
}

std::string orchestratorSkillText(const fs::path& pluginDir) {
    const fs::path folder = orchestratorSkillFolder(pluginDir);
    if (folder.empty()) {
        return {};
    }
    return fmt::format(
        "\n\nMUSIC. When a request depends on how the song behaves (what its sections, stems or key moments are, or a scene, "
        "cut or feed choice built on them), Read {} first and follow it. Making one thing follow one stem or signal does not "
        "need it.",
        (folder / "SKILL.md").string());
}

std::vector<fs::path> studioPluginCandidates(const fs::path& executable) {
    std::vector<fs::path> out;
    if (!executable.empty()) {
        const fs::path dir = executable.parent_path();
        out.push_back(dir / "studio-plugin");
        out.push_back(dir / ".." / "Resources" / "studio-plugin");
        out.push_back(dir / ".." / "share" / "avgen" / "studio-plugin");
    }
#ifdef AVGEN_SOURCE_DIR
    out.push_back(fs::path(AVGEN_SOURCE_DIR) / "resources" / "studio-plugin");
#endif
    return out;
}

bool isStudioPlugin(const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_regular_file(dir / ".claude-plugin" / "plugin.json", ec)) {
        return false;
    }
    for (const char* folder : kSkillFolders) {
        if (!fs::is_regular_file(dir / "skills" / folder / "SKILL.md", ec)) {
            return false;
        }
    }
    return true;
}

fs::path studioPluginDir(const fs::path& executable) {
    for (const fs::path& candidate : studioPluginCandidates(executable)) {
        if (isStudioPlugin(candidate)) {
            std::error_code ec;
            fs::path abs = fs::weakly_canonical(candidate, ec);
            return ec ? fs::absolute(candidate).lexically_normal() : abs;
        }
    }
    return {};
}

} // namespace avgen::ai
