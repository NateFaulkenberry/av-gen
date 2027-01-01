#include "ui/studio/overview_model.hpp"

#include <algorithm>
#include <span>
#include <string_view>

#include "app/project_package.hpp"
#include "ui/studio/home_model.hpp"

#include <utility>

namespace avgen::ui::studio {

using nlohmann::json;

namespace {

std::string count(std::int64_t n, const char* one, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

std::int64_t number(const json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_number_integer() ? it->get<std::int64_t>() : 0;
}

// What a reference of this kind is called on the page.
std::string kindName(const std::string& kind) {
    if (kind == "audio") {
        return "The music";
    }
    if (kind == "audioClip") {
        return "A sound";
    }
    if (kind == "stem") {
        return "A stem";
    }
    if (kind == "scene") {
        return "The scene file";
    }
    if (kind == "environment") {
        return "The sky's picture";
    }
    if (kind == "picture") {
        return "A picture";
    }
    if (kind == "shader") {
        return "An effect";
    }
    return "A file";
}

// What a person reads for the engine's own warnings. The engine's words stay in the row's text, the project's state (for
// agents) and the log. False when there are no plainer words for the line.
bool inPlainWords(const std::string& line, AttentionRow& row) {
    struct Said {
        std::string_view part;
        const char* plain;
    };
    static constexpr Said kStem[] = {
        {"does not match the mix", "This stem doesn't line up with the song. It may belong to another song, or start at another time."},
        {"lies wholly outside the mix", "This stem plays before the song starts or after it ends. Check when it starts."},
        {"outside its own span", "This stem doesn't play for the whole song. Where it has no sound, nothing follows it."},
        {"every sample is silent", "This stem has no sound in it, so nothing follows it."},
        {"not finite numbers", "This file is damaged."},
        {"cannot be decoded", "This file can't be read."},
        {"may not line up with the mix", "This stem may not line up with the song. Listen to both, and check when the stem starts."},
        {"it lines up with the mix", "This stem fits the song better when it starts at another time."},
        {"is not valid or is used twice", "Its short name was taken or can't be used, so it has a new one. Reactions that used the old name may follow another stem."}};
    static constexpr Said kStems[] = {
        {"may not line up with the mix", "They may not line up with the song. Listen to both, and check when the stems start."},
        {"do not fit the mix", "They don't line up with the song. They may belong to another song or version, or start at another time."},
        {"fit the mix", "They fit the song better when they start at another time."}};
    static constexpr Said kFeeds[] = {
        {"there is no stem or input source", "It was set to a stem or an input that isn't there."},
        {"no contact rule", "It was set to a touch in the scene that never happens."},
        {"no beat was found", "No beat was found in the stem it was set to."}};
    const auto find = [&](std::span<const Said> all) -> const char* {
        const auto it = std::ranges::find_if(all, [&](const Said& s) { return line.find(s.part) != std::string::npos; });
        return it != all.end() ? it->plain : nullptr;
    };
    const char* plain = nullptr;
    if (line.starts_with("stem '")) {
        plain = find(kStem);
        const std::size_t colon = line.find("): ") != std::string::npos ? line.find("): ") + 1 : line.find("': ") + 1;
        row.title = "Stem" + line.substr(4, colon - 4);
    } else if (line.starts_with("the stems ")) {
        plain = find(kStems);
        row.title = "The stems";
    } else if (line.starts_with("feeds.")) {
        plain = find(kFeeds);
        row.title = line.starts_with("feeds.beat") ? "The beat follows the whole song" : "A reaction follows the whole song";
    } else if (const auto nothing = line.find(") does nothing: "); nothing != std::string::npos) {
        const auto label = line.find(" (");
        const char* what = line.starts_with("route ") ? "A reaction" : line.starts_with("track ") ? "A timeline track" : line.starts_with("effect ") ? "An effect" : nullptr;
        if (what != nullptr && label < nothing) {
            row.title = std::string(what) + " does nothing";
            row.under = line.substr(label + 2, nothing - label - 2);
            return true;
        }
    }
    row.under = plain != nullptr ? plain : "";
    return plain != nullptr;
}

AttentionRow attentionRow(std::string line, const std::vector<AssetItem>& unresolved) {
    AttentionRow row;
    for (const AssetItem& u : unresolved) {
        if (line != unresolvedLine(u)) {
            continue;
        }
        row.title = kindName(u.kind) + (u.reason == "missing"       ? " is missing"
                                        : u.reason == "undecodable" ? " can't be read"
                                        : u.reason == "refused"     ? " can't be used"
                                                                    : " has a problem");
        row.under = u.path + (u.message.empty() || u.reason == "missing" ? std::string() : ": " + u.message);
        row.text = std::move(line);
        return row;
    }
    if (inPlainWords(line, row)) {
        row.text = std::move(line);
        return row;
    }
    if (line.starts_with("This project's assets folder is missing")) {
        row.title = "The assets folder is missing";
        row.under = "assets";
    } else if (const auto colon = line.find(": "); colon != std::string::npos && colon >= 3 && colon <= 48 && colon + 2 < line.size()) {
        row.title = line.substr(0, colon);
        row.under = line.substr(colon + 2);
    } else if (line.size() <= 40) {
        row.title = line;
    } else {
        row.title = "Warning";
        row.under = line;
    }
    if (row.title[0] >= 'a' && row.title[0] <= 'z') {
        row.title[0] = static_cast<char>(row.title[0] - 'a' + 'A');
    }
    row.text = std::move(line);
    return row;
}

std::string fixLabel(const std::string& kind, const std::string& given) {
    return kind == "assets_folder" ? "Make it" : kind == "relink" ? "Use the one found" : given;
}

} // namespace

std::vector<DirectionRow> directionRows(const json& projectState) {
    struct Named {
        const char* key;
        const char* label;
    };
    static constexpr Named kFields[] = {{"world", "World"},
                                        {"mood", "Mood and story"},
                                        {"look", "Look"},
                                        {"movement", "Movement"},
                                        {"avoid", "Avoid"}};
    const json* block = nullptr;
    if (projectState.is_object()) {
        if (const auto it = projectState.find("creativeDirection"); it != projectState.end() && it->is_object()) {
            block = &*it;
        }
    }
    std::vector<DirectionRow> rows;
    for (const Named& f : kFields) {
        DirectionRow row{f.key, f.label, {}, "Empty"};
        if (block != nullptr) {
            if (const auto it = block->find(f.key); it != block->end() && it->is_object()) {
                row.text = it->value("text", std::string{});
                const std::string status = it->value("status", std::string("empty"));
                row.status = row.text.empty() ? "Empty" : status == "draft" ? "Draft" : "Yours";
            }
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<ApprovedRow> approvedRows(const json& projectState) {
    std::vector<ApprovedRow> rows;
    const auto list = projectState.is_object() ? projectState.find("approved") : projectState.end();
    if (!projectState.is_object() || list == projectState.end() || !list->is_array()) {
        return rows;
    }
    for (const json& one : *list) {
        const auto text = [&](const char* key) {
            const auto it = one.is_object() ? one.find(key) : one.end();
            return one.is_object() && it != one.end() && it->is_string() ? it->get<std::string>() : std::string{};
        };
        if (ApprovedRow row{text("id"), text("thing"), text("words")}; !row.id.empty() && !row.thing.empty()) {
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

OverviewModel buildOverview(const AppState& state, const json& ps, const std::filesystem::path& home,
                            bool manualOnly) {
    OverviewModel m;
    m.title = state.name;
    m.location = state.file.empty() ? std::string{} : displayLocation(app::package::shownFolder(state.file), home);
    m.state = state.saving     ? "saving..."
              : state.gone     ? "moved"
              : state.readOnly ? "read-only"
              : state.dirty    ? "unsaved changes"
                               : "";

    if (ps.is_object()) {
        const auto add = [&m](const char* label, bool some, std::string value, const char* none) {
            m.facts.push_back({label, some ? std::move(value) : std::string(none), !some});
        };
        const bool counted = ps.contains("nodeCount");
        const std::int64_t objects = number(ps, "nodeCount");
        add("Scene", counted ? objects > 0 : state.hasComposition, counted ? count(objects, "object", "objects") : std::string("Yes"), "Empty");
        const bool music = ps.value("hasAudio", false);
        add("Music", music, "Yes", "None");
        const std::int64_t routes = number(ps, "modulationRoutes");
        add("Reactions", routes > 0, routes == 1 ? "1 follows the music" : std::to_string(routes) + " follow the music", "None");
        const std::int64_t lights = number(ps, "lights");
        add("Lights", lights > 0, std::to_string(lights), "None");
        const std::int64_t tracks = number(ps, "timelineTracks");
        add("Timeline", tracks > 0, count(tracks, "track", "tracks"), "None");
        // Not the reactions or the lights: the engine puts a few in every new project.
        m.fresh = (counted ? objects == 0 : !state.hasComposition) && !music && tracks == 0;
    }
    for (const AssetItem& item : state.external) {
        const bool importable = item.kind == "audio" || item.kind == "audioClip" || item.kind == "stem";
        const std::filesystem::path path = item.path;
        m.elsewhere.push_back({path.filename().string(), displayLocation(path.parent_path(), home), item.path, importable});
    }
    m.outside = std::max(state.external.size(), state.externalCount.value_or(0));
    if (state.externalCount && *state.externalCount > state.external.size()) {
        m.elsewhere.push_back({"and " + std::to_string(*state.externalCount - state.external.size()) + " more", {}, {}, false});
    }

    std::vector<std::string> lines = state.issues;
    if (ps.is_object()) {
        if (const auto w = ps.find("warnings"); w != ps.end() && w->is_array()) {
            for (const json& line : *w) {
                // The open's warnings (state.issues) and the project state's warnings are the engine's one list
                // seen twice; a line already shown is not shown again (owner report, 2026-11-30).
                // And a line the structured report already covers (same kind, same path) is not shown twice.
                if (line.is_string() && std::ranges::find(lines, line.get<std::string>()) == lines.end() &&
                    !coveredByUnresolved(line.get<std::string>(), state.unresolved)) {
                    lines.push_back(line.get<std::string>());
                }
            }
        }
    }
    for (std::string& line : lines) {
        m.attention.push_back(attentionRow(std::move(line), state.unresolved));
    }
    m.direction = directionRows(ps);
    m.approved = approvedRows(ps);
    if (ps.is_object()) {
        if (const auto f = ps.find("fixes"); f != ps.end() && f->is_array()) {
            for (const json& fix : *f) {
                const std::string id = fix.value("id", std::string{});
                const std::string kind = fix.value("kind", std::string{});
                const std::string warning = fix.value("warning", std::string{});
                const std::string target = fix.value("target", std::string{});
                for (AttentionRow& row : m.attention) {
                    const bool hit = !warning.empty()                  ? row.text.find(warning) != std::string::npos
                                     : kind == "assets_folder"         ? row.text.starts_with("This project's assets folder is missing")
                                     : kind == "relink"                ? row.text.find(": " + target) != std::string::npos
                                                                         : false;
                    if (hit && row.fix.id.empty()) {
                        row.fix = {id, fixLabel(kind, fix.value("label", std::string{"Fix"})), fix.value("detail", std::string{})};
                    }
                }
            }
        }
    }

    if (!manualOnly) {
        m.next.push_back({"describe", m.fresh ? "Describe your world..." : "Describe a change...", true, {}});
    }
    m.saved = state.save.enabled && !state.dirty;
    m.next.push_back({"save", "Save", state.save.enabled && !m.saved, m.saved ? std::string("Everything is saved") : state.save.reason});
    m.next.push_back({"check", "Check this project", state.phase == AppPhase::Project && !state.scratch,
                      state.scratch ? std::string("Save it as a project first") : std::string{}});
    m.next.push_back({"import", "Import into the project...", state.import.enabled, state.import.reason});
    return m;
}

} // namespace avgen::ui::studio
