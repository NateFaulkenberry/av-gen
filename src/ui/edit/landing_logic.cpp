#include "ui/edit/landing_logic.hpp"

#include "ui/edit/direction_logic.hpp"
#include "ui/edit/effects_logic.hpp"
#include "ui/edit/render_edit_logic.hpp"

namespace avgen::ui::edit {

namespace {

std::vector<std::string> in(const char* document, const std::vector<std::string>& pointers) {
    std::vector<std::string> out;
    for (const std::string& p : pointers) {
        out.push_back(std::string(document) + ":" + p);
    }
    return out;
}

} // namespace

std::vector<std::string> surfaceOf(Workspace workspace, Section section) {
    if (workspace == Workspace::Render) {
        if (section != Section::RenderSettings) {
            return {};
        }
        // The size, range, output and tier rows were always there; the project's codec, quality, supersample and AOVs
        // are the four this adds.
        std::vector<std::string> out = in("project", renderRowPointers());
        for (const char* p : {"/render", "/output"}) {
            out.push_back(std::string("project:") + p);
        }
        return out;
    }
    if (workspace != Workspace::Edit) {
        return {};
    }
    switch (section) {
    case Section::Node: return {"scene:/nodes"};
    case Section::Light: return {"scene:/lights"};
    case Section::Environment: return {"scene:/environment", "scene:/atmosphere", "project:/assets/environment"};
    case Section::Material: return {"scene:/materials"};
    case Section::Parameters: return {"project:/parameters"};
    case Section::Camera: {
        // The camera's own values, then the direction rows and the spans.
        std::vector<std::string> out = {"scene:/camera", "scene:/cameras", "project:/cameras"};
        for (const std::string& p : in("project", directionPointers())) {
            out.push_back(p);
        }
        return out;
    }
    case Section::Effects: return in("scene", effectsPointers()) ; // the project's block is the same list
    case Section::Modulation: return {"project:/routes"};
    case Section::Timeline: return {"project:/timeline", "project:/sequence"};
    case Section::Audio: return {"project:/assets/audio", "project:/assets/stems", "project:/assets/audioClips"};
    default: return {};
    }
}

namespace {

bool prefixOf(std::string_view prefix, std::string_view pointer) {
    return pointer.starts_with(prefix) && (pointer.size() == prefix.size() || pointer[prefix.size()] == '/');
}

} // namespace

Landing landingFor(const EditorTarget& target, std::string_view document, std::string_view pointer) {
    Landing out;
    if (!target.known || (target.workspace != Workspace::Edit && target.workspace != Workspace::Render)) {
        return out;
    }
    std::vector<std::string> surface = surfaceOf(target.workspace, target.section);
    if (target.section == Section::Effects) {
        surface.push_back("project:/effects"); // the same list, read from either document
    }
    for (const std::string& entry : surface) {
        const std::size_t colon = entry.find(':');
        if (entry.substr(0, colon) != document) {
            continue;
        }
        const std::string_view where = std::string_view(entry).substr(colon + 1);
        // The entry names the pointer, or a prefix of it, or (a render row) something under it.
        if (prefixOf(where, pointer) || prefixOf(pointer, where)) {
            out.drawn = true;
            out.row = entry;
            return out;
        }
    }
    return out;
}

} // namespace avgen::ui::edit
