#include "ui/studio/overview_model.hpp"

#include <algorithm>
#include <string_view>

#include "app/project_package.hpp"
#include "ui/studio/home_model.hpp"
#include "ui/warning_words.hpp"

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
        std::string why = u.reason == "missing" ? std::string() : fileTroubleInWords(u.message);
        if (why.starts_with("It needs")) {
            why[0] = 'i';
        }
        row.under = u.path + (why.empty() ? std::string() : ": " + why);
        row.text = std::move(line);
        return row;
    }
    if (auto said = warningWords(line)) {
        row.title = std::move(said->title);
        row.under = std::move(said->under);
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

// ADR-3500: what is off in a project that came from someone else, one row for each kind.
std::vector<AttentionRow> leftOutRows(const AppState& state, const std::filesystem::path& home) {
    std::vector<AttentionRow> rows;
    for (const char* kind : {"file", "shader", "sending", "waiting"}) {
        const std::string k = kind;
        std::vector<const LeftOut*> of;
        for (const LeftOut& l : state.leftOut) {
            if (l.kind == k) {
                of.push_back(&l);
            }
        }
        if (of.empty()) {
            continue;
        }
        const std::string n = std::to_string(of.size());
        const bool one = of.size() == 1;
        // In the project by its place there, elsewhere by its place on the Mac.
        const auto place = [&](const LeftOut& l) {
            const std::filesystem::path file = l.file;
            const auto inside = file.lexically_relative(state.file.parent_path());
            return k != "file" && !inside.empty() && *inside.begin() != ".." ? inside.generic_string()
                                                                             : displayLocation(file.parent_path(), home) + "/" + file.filename().string();
        };
        AttentionRow row;
        if (k == "sending") {
            const std::string& to = of.front()->name;
            const auto colon = to.rfind(':');
            row.title = "It wants to send to another device";
            row.under = colon == std::string::npos ? to : to.substr(0, colon) + ", port " + to.substr(colon + 1);
        } else {
            row.title = k == "file"     ? (one ? std::string("It wants another file on this Mac") : "It wants " + n + " other files on this Mac")
                        : k == "shader" ? (one ? std::string("An effect could freeze this Mac") : n + " effects could freeze this Mac")
                                        : (one ? std::string("A new effect is waiting for the show to end") : n + " new effects are waiting for the show to end");
            row.under = place(*of.front()) + (one ? std::string() : " and " + std::to_string(of.size() - 1) + " more");
            for (const LeftOut* l : of) {
                if (!one || k == "shader") {
                    row.text += (row.text.empty() ? "" : "\n") + place(*l) + (k == "shader" ? ": " + l->detail : std::string());
                }
            }
        }
        row.allow = k == "waiting" ? std::string() : k;
        rows.push_back(std::move(row));
    }
    return rows;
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
                    !coveredByUnresolved(line.get<std::string>(), state.unresolved) &&
                    !coveredByLeftOut(line.get<std::string>(), state.leftOut)) {
                    lines.push_back(line.get<std::string>());
                }
            }
        }
    }
    m.attention = leftOutRows(state, home);
    for (std::string& line : lines) {
        AttentionRow row = attentionRow(std::move(line), state.unresolved);
        const auto same = std::ranges::find_if(m.attention, [&](const AttentionRow& r) { return r.allow.empty() && r.title == row.title && r.under == row.under; });
        if (same == m.attention.end()) {
            m.attention.push_back(std::move(row));
        } else if (!same->text.contains(row.text)) {
            same->text += "\n" + row.text; // said once; a repair is still found by either line
        }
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
                    if (hit && row.fix.id.empty() && row.allow.empty()) {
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
