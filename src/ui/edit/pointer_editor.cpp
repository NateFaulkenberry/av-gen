#include "ui/edit/pointer_editor.hpp"

#include <array>
#include <charconv>
#include <vector>

namespace avgen::ui::edit {

const char* workspaceName(Workspace w) {
    switch (w) {
    case Workspace::Render: return "Render";
    case Workspace::Inspect: return "Inspect";
    case Workspace::Advanced: return "Advanced";
    }
    return "Advanced";
}

const char* sectionName(Section s) {
    switch (s) {
    case Section::None: return "none";
    case Section::Node: return "Node";
    case Section::Light: return "Light";
    case Section::Environment: return "Environment";
    case Section::Camera: return "Camera";
    case Section::Material: return "Material";
    case Section::Parameters: return "Parameters";
    case Section::Modulation: return "Modulation";
    case Section::Timeline: return "Timeline";
    case Section::Audio: return "Audio";
    case Section::Assets: return "Assets";
    case Section::RenderSettings: return "Render settings";
    case Section::Effects: return "Effects";
    case Section::World: return "World";
    case Section::Project: return "Project";
    }
    return "none";
}

std::string unescapePointerToken(std::string_view token) {
    std::string out;
    for (std::size_t i = 0; i < token.size(); ++i) {
        if (token[i] == '~' && i + 1 < token.size() && token[i + 1] == '1') {
            out += '/';
            ++i;
        } else if (token[i] == '~' && i + 1 < token.size() && token[i + 1] == '0') {
            out += '~';
            ++i;
        } else {
            out += token[i];
        }
    }
    return out;
}

namespace {

struct Rule {
    std::string_view document;
    std::string_view pattern;
    Workspace workspace;
    Section section;
    SubjectKind subject;
    bool editsNow;
    std::string_view say;
};

// The table. Order matters only between rules of equal specificity. `editsNow` is false where the write needs the
// project-document patch (engine item E1): the section shows the value read-only with "Edit in Advanced".
inline constexpr std::array kRules = std::to_array<Rule>({
    // ---- the project document ----
    {"project", "/parameters/*", Workspace::Inspect, Section::Parameters, SubjectKind::Parameter, true,
     "Open the parameter in Inspect"},
    {"project", "/routes/#", Workspace::Advanced, Section::Modulation, SubjectKind::Route, true,
     "Open the route in Advanced's Modulation panel"},
    {"project", "/routes", Workspace::Advanced, Section::Modulation, SubjectKind::None, true,
     "Open Advanced's Modulation panel"},
    {"project", "/timeline/tracks/#", Workspace::Inspect, Section::Timeline, SubjectKind::Track, false,
     "Open the track in Inspect's Timeline tab"},
    {"project", "/timeline", Workspace::Inspect, Section::Timeline, SubjectKind::None, false, "Open Inspect's Timeline tab"},
    {"project", "/sequence", Workspace::Inspect, Section::Timeline, SubjectKind::None, false, "Open Inspect's Timeline tab"},
    {"project", "/assets/stems/#", Workspace::Inspect, Section::Audio, SubjectKind::Stem, false,
     "Open the stem in Inspect's Stems tab"},
    {"project", "/assets/audioClips/#", Workspace::Inspect, Section::Audio, SubjectKind::Clip, false,
     "Open the clip in Inspect's Stems tab"},
    {"project", "/assets/audio", Workspace::Inspect, Section::Audio, SubjectKind::None, true, "Open Inspect's Stems tab"},
    {"project", "/assets/environment", Workspace::Inspect, Section::Environment, SubjectKind::None, true,
     "Open the environment in Inspect"},
    {"project", "/assets/scene", Workspace::Inspect, Section::Assets, SubjectKind::None, false,
     "Open the scene file in Inspect's Assets"},
    {"project", "/assets", Workspace::Inspect, Section::Assets, SubjectKind::None, false, "Open Inspect's Assets"},
    {"project", "/cameras", Workspace::Inspect, Section::Camera, SubjectKind::Camera, false, "Open the camera in Inspect"},
    {"project", "/autoDirector", Workspace::Inspect, Section::Camera, SubjectKind::None, true, "Open the camera direction"},
    {"project", "/cameraShotSpans", Workspace::Inspect, Section::Camera, SubjectKind::None, true, "Open the camera's shot spans"},
    {"project", "/effects", Workspace::Inspect, Section::Effects, SubjectKind::None, true, "Open the effects in Inspect"},
    {"project", "/render", Workspace::Render, Section::RenderSettings, SubjectKind::None, true,
     "Open the render settings"},
    {"project", "/output", Workspace::Render, Section::RenderSettings, SubjectKind::None, true,
     "Open the render settings"},
    // ---- the scene document ----
    {"scene", "/nodes/#/asset", Workspace::Inspect, Section::Assets, SubjectKind::Node, false,
     "Open the node's asset in Inspect"},
    {"scene", "/nodes/#", Workspace::Inspect, Section::Node, SubjectKind::Node, true, "Open the node in Inspect"},
    {"scene", "/lights/#", Workspace::Inspect, Section::Light, SubjectKind::Light, true, "Open the light in Inspect"},
    {"scene", "/lights", Workspace::Inspect, Section::Light, SubjectKind::None, true, "Open Inspect's lights"},
    {"scene", "/environment", Workspace::Inspect, Section::Environment, SubjectKind::None, true,
     "Open the environment in Inspect"},
    {"scene", "/atmosphere", Workspace::Inspect, Section::Environment, SubjectKind::None, true,
     "Open the environment in Inspect"},
    {"scene", "/materials", Workspace::Inspect, Section::Material, SubjectKind::None, true, "Open the materials in Inspect"},
    {"scene", "/camera", Workspace::Inspect, Section::Camera, SubjectKind::Camera, true, "Open the camera in Inspect"},
    {"scene", "/cameras", Workspace::Inspect, Section::Camera, SubjectKind::Camera, true, "Open the camera in Inspect"},
    {"scene", "/effects", Workspace::Inspect, Section::Effects, SubjectKind::None, true, "Open the effects in Inspect"},
    {"scene", "/world", Workspace::Advanced, Section::World, SubjectKind::None, false, "Open the world in Advanced"},
});

std::vector<std::string_view> tokens(std::string_view pointer) {
    std::vector<std::string_view> out;
    if (pointer.empty() || pointer.front() != '/') {
        return out;
    }
    pointer.remove_prefix(1);
    while (true) {
        const std::size_t slash = pointer.find('/');
        out.push_back(pointer.substr(0, slash));
        if (slash == std::string_view::npos) {
            break;
        }
        pointer.remove_prefix(slash + 1);
    }
    return out;
}

bool isIndex(std::string_view t, std::size_t& out) {
    if (t.empty()) {
        return false;
    }
    const auto r = std::from_chars(t.data(), t.data() + t.size(), out);
    return r.ec == std::errc{} && r.ptr == t.data() + t.size();
}

// Matches `pattern` against the pointer's tokens as a PREFIX; returns the number of literal tokens matched (the
// specificity), or -1. `consumed` is how many pointer tokens the pattern used.
int match(const Rule& rule, const std::vector<std::string_view>& toks, std::optional<std::size_t>& index, std::string& key,
          std::size_t& consumed) {
    const std::vector<std::string_view> pat = tokens(rule.pattern);
    if (pat.empty() || toks.size() < pat.size()) {
        return -1;
    }
    int literal = 0;
    index.reset();
    key.clear();
    for (std::size_t i = 0; i < pat.size(); ++i) {
        if (pat[i] == "#") {
            std::size_t n = 0;
            if (!isIndex(toks[i], n)) {
                return -1;
            }
            index = n;
        } else if (pat[i] == "*") {
            key = unescapePointerToken(toks[i]);
        } else if (pat[i] == toks[i]) {
            ++literal;
        } else {
            return -1;
        }
    }
    consumed = pat.size();
    return literal;
}

} // namespace

std::vector<PointerExample> pointerExamples() {
    std::vector<PointerExample> out;
    for (const Rule& r : kRules) {
        std::string pointer;
        for (const std::string_view token : tokens(r.pattern)) {
            pointer += '/';
            pointer += token == "#" ? std::string_view("0") : token == "*" ? std::string_view("x") : token;
        }
        out.push_back({std::string(r.document), std::move(pointer)});
    }
    return out;
}

EditorTarget editorFor(std::string_view document, std::string_view pointer, const PointerContext& context) {
    const std::vector<std::string_view> toks = tokens(pointer);
    const Rule* best = nullptr;
    int bestScore = -1;
    std::optional<std::size_t> bestIndex;
    std::string bestKey;
    std::size_t bestConsumed = 0;
    for (const Rule& r : kRules) {
        if (r.document != document) {
            continue;
        }
        std::optional<std::size_t> index;
        std::string key;
        std::size_t consumed = 0;
        const int score = match(r, toks, index, key, consumed);
        if (score > bestScore) {
            best = &r;
            bestScore = score;
            bestIndex = index;
            bestKey = std::move(key);
            bestConsumed = consumed;
        }
    }
    EditorTarget t;
    if (best == nullptr) {
        t.say = "Open Advanced to read it";
        return t;
    }
    t.known = true;
    t.workspace = best->workspace;
    t.section = best->section;
    t.subjectKind = best->subject;
    t.editsNow = best->editsNow;
    t.say = best->say;
    t.index = bestIndex;
    if (best->subject == SubjectKind::Parameter) {
        t.subject = bestKey;
    } else if (best->subject == SubjectKind::Node && bestIndex && context.nodeName) {
        t.subject = context.nodeName(*bestIndex).value_or(std::string{});
    } else if (best->subject == SubjectKind::Light && bestIndex && context.lightName) {
        t.subject = context.lightName(*bestIndex).value_or(std::string{});
    }
    for (std::size_t i = bestConsumed; i < toks.size(); ++i) {
        t.detail += (t.detail.empty() ? "" : "/") + unescapePointerToken(toks[i]);
    }
    return t;
}

} // namespace avgen::ui::edit
