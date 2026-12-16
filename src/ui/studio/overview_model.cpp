#include "ui/studio/overview_model.hpp"

#include <algorithm>

#include "ui/studio/home_model.hpp"

#include <utility>

namespace avgen::ui::studio {

using nlohmann::json;

namespace {

std::string count(std::int64_t n, const char* one, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

} // namespace

OverviewModel buildOverview(const AppState& state, const json& ps, const std::filesystem::path& home,
                            bool manualOnly) {
    OverviewModel m;
    m.title = state.name;
    m.location = state.file.empty() ? std::string{} : displayLocation(state.file, home);
    m.saveState = state.saving     ? "Saving..."
                  : state.readOnly ? "Read-only"
                  : state.dirty    ? "Unsaved changes"
                                   : "Saved";

    if (ps.is_object()) {
        if (const auto n = ps.find("nodeCount"); n != ps.end() && n->is_number_integer()) {
            m.facts.push_back(count(n->get<std::int64_t>(), "node in the scene", "nodes in the scene"));
        } else if (!state.hasComposition) {
            m.facts.push_back("No scene yet");
        }
        m.facts.push_back(ps.value("hasAudio", false) ? std::string("Music: yes") : std::string("No music yet"));
        if (const auto r = ps.find("modulationRoutes"); r != ps.end() && r->is_number_integer()) {
            m.facts.push_back(count(r->get<std::int64_t>(), "audio route", "audio routes"));
        }
        if (const auto l = ps.find("lights"); l != ps.end() && l->is_number_integer()) {
            m.facts.push_back(count(l->get<std::int64_t>(), "light", "lights"));
        }
        if (const auto t = ps.find("timelineTracks"); t != ps.end() && t->is_number_integer() && t->get<int>() > 0) {
            m.facts.push_back(count(t->get<std::int64_t>(), "timeline track", "timeline tracks"));
        }
    }
    for (const AssetItem& item : state.external) {
        const bool importable = item.kind == "audio" || item.kind == "audioClip" || item.kind == "stem";
        m.elsewhere.push_back({item.path, item.path, importable});
    }
    if (state.externalCount && *state.externalCount > state.external.size()) {
        m.elsewhere.push_back({"and " + std::to_string(*state.externalCount - state.external.size()) + " more", {}, false});
    }

    m.attention = state.issues;
    if (ps.is_object()) {
        if (const auto w = ps.find("warnings"); w != ps.end() && w->is_array()) {
            for (const json& line : *w) {
                // The open's warnings (state.issues) and the project state's warnings are the engine's one list
                // seen twice; a line already shown is not shown again (owner report, 2026-11-30).
                // And a line the structured report already covers (same kind, same path) is not shown twice.
                if (line.is_string() && std::ranges::find(m.attention, line.get<std::string>()) == m.attention.end() &&
                    !coveredByUnresolved(line.get<std::string>(), state.unresolved)) {
                    m.attention.push_back(line.get<std::string>());
                }
            }
        }
    }
    m.attentionFix.assign(m.attention.size(), OverviewFix{});
    if (ps.is_object()) {
        if (const auto f = ps.find("fixes"); f != ps.end() && f->is_array()) {
            for (const json& fix : *f) {
                const std::string id = fix.value("id", std::string{});
                const std::string kind = fix.value("kind", std::string{});
                const std::string warning = fix.value("warning", std::string{});
                const std::string target = fix.value("target", std::string{});
                for (std::size_t i = 0; i < m.attention.size(); ++i) {
                    const std::string& line = m.attention[i];
                    const bool hit = !warning.empty()                  ? line.find(warning) != std::string::npos
                                     : kind == "assets_folder"         ? line.starts_with("This project's assets folder is missing")
                                     : kind == "relink"                ? line.find(": " + target) != std::string::npos
                                                                         : false;
                    if (hit && m.attentionFix[i].id.empty()) {
                        m.attentionFix[i] = {id, fix.value("label", std::string{"Fix"}), fix.value("detail", std::string{})};
                    }
                }
            }
        }
    }
    m.resultsNote = "Latest results are not in this build: they arrive with the engine's results list.";

    if (!manualOnly) {
        m.next.push_back({"describe", "Describe a Change...", true, {}});
    }
    m.next.push_back({"inspect", "Inspect", true, {}});
    m.next.push_back({"edit", "Edit", true, {}});
    m.next.push_back({"render", "Render...", true, {}});
    m.next.push_back({"perform", "Perform...", false, "Perform arrives in a later phase"});
    m.next.push_back({"save", "Save", state.save.enabled, state.save.reason});
    m.next.push_back({"check", "Check This Project", state.phase == AppPhase::Project && !state.scratch,
                      state.scratch ? std::string("Save it as a project first") : std::string{}});
    m.next.push_back({"import", "Import into Project...", state.import.enabled, state.import.reason});
    return m;
}

} // namespace avgen::ui::studio
