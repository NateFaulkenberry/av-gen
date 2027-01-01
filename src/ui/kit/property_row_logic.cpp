#include "ui/kit/property_row_logic.hpp"

#include "ui/kit/tokens.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cmath>

namespace avgen::ui::kit {

namespace {

std::vector<float> floatsOf(const nlohmann::json& v) {
    std::vector<float> out;
    if (v.is_number()) {
        out.push_back(v.get<float>());
    } else if (v.is_boolean()) {
        out.push_back(v.get<bool>() ? 1.0f : 0.0f);
    } else if (v.is_array()) {
        for (const auto& e : v) {
            if (e.is_number()) {
                out.push_back(e.get<float>());
            } else if (e.is_boolean()) {
                out.push_back(e.get<bool>() ? 1.0f : 0.0f);
            }
        }
    }
    return out;
}

float numberOr(const nlohmann::json& j, const char* key, float fallback) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<float>() : fallback;
}

bool sameValues(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        // Below the precision the row shows: a modulated value that prints the same is not a difference.
        const float scale = std::max({1.0f, std::abs(a[i]), std::abs(b[i])});
        if (std::abs(a[i] - b[i]) > 5e-4f * scale) {
            return false;
        }
    }
    return true;
}

} // namespace

bool isColourValue(std::string_view kind, std::string_view path, std::size_t components) {
    if (components != 3 && components != 4) {
        return false;
    }
    if (kind.find("colo") != std::string_view::npos) {
        return true;
    }
    std::string name(path.substr(path.rfind('/') + 1)); // npos + 1 is 0
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* word : {"color", "colour", "tint", "albedo", "emissive", "ambient"}) {
        if (name.find(word) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool RowFacts::isColour() const { return isColourValue(kind, path, base.size()); }

std::optional<RowFacts> parseRowFacts(const nlohmann::json& p) {
    if (!p.is_object() || !p.contains("path") || !p.at("path").is_string()) {
        return std::nullopt;
    }
    RowFacts f;
    f.path = p.at("path").get<std::string>();
    f.base = floatsOf(p.value("value", nlohmann::json()));
    if (f.base.empty()) {
        return std::nullopt;
    }
    f.label = p.value("label", std::string{});
    f.group = p.value("group", std::string{});
    f.kind = p.value("kind", std::string{});
    if (const auto it = p.find("modulatedValue"); it != p.end()) {
        std::vector<float> m = floatsOf(*it);
        if (m.size() == f.base.size() && !sameValues(m, f.base)) {
            f.modulated = std::move(m);
        }
    }
    f.defaults = floatsOf(p.value("default", nlohmann::json()));
    f.softMin = numberOr(p, "softMin", 0.0f);
    f.softMax = numberOr(p, "softMax", 1.0f);
    f.hardMin = numberOr(p, "hardMin", f.softMin);
    f.hardMax = numberOr(p, "hardMax", f.softMax);
    f.modulatable = p.value("modulatable", false);
    f.exposed = p.value("exposed", true);
    f.automated = p.value("automated", false);
    f.keyHere = p.value("keyAtPlayhead", false);
    if (const auto it = p.find("choices"); it != p.end() && it->is_array()) {
        for (const auto& c : *it) {
            if (c.is_object() && c.contains("value") && c.at("value").is_number_integer()) {
                f.choices.emplace_back(c.at("value").get<int>(), c.value("name", std::string{}));
            }
        }
    }
    if (const auto it = p.find("overridden"); it != p.end() && it->is_array()) {
        for (const auto& n : *it) {
            if (n.is_string()) {
                f.overridden.push_back(n.get<std::string>());
            }
        }
    }
    return f;
}

std::string formatRowValue(float v) {
    if (!std::isfinite(v)) {
        return "-";
    }
    std::string s = fmt::format("{:.3g}", v);
    if (s.find('e') != std::string::npos) { // 1.2e+03: write it out, the row is not a calculator
        s = fmt::format("{:.0f}", v);
    }
    return s;
}

std::string formatRowValues(const std::vector<float>& v) {
    if (v.size() == 1) {
        return formatRowValue(v[0]);
    }
    std::string s = "(";
    for (std::size_t i = 0; i < v.size(); ++i) {
        s += (i == 0 ? "" : ", ") + formatRowValue(v[i]);
    }
    return s + ")";
}

namespace {

std::string lastSegment(const std::string& path) {
    const std::size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// Names a split of the camelCase leaf cannot get right: acronyms and words with a conventional spelling.
struct NameOverride {
    const char* leaf;
    const char* name;
};
constexpr NameOverride kNameOverrides[] = {
    {"fov", "Field of view"}, {"ior", "IOR"},       {"hdr", "HDR"},     {"uv", "UV"},   {"lod", "LOD"},
    {"rgb", "RGB"},           {"ssao", "SSAO"},     {"ssr", "SSR"},     {"dof", "Depth of field"},
    {"ao", "Ambient occlusion"}, {"gtao", "Ambient occlusion"}, {"antialias", "Antialiasing"}, {"lfo", "LFO"},
    {"taa", "TAA"},           {"fxaa", "FXAA"},     {"midi", "MIDI"},   {"osc", "OSC"}, {"lut", "LUT"},
    {"dayNight", "Day and night"},
};

} // namespace

std::string humaniseName(const std::string& name) {
    for (const NameOverride& o : kNameOverrides) {
        if (name == o.leaf) {
            return o.name;
        }
    }
    std::string out;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (c == '_' || c == '-') {
            out += ' ';
        } else if (std::isupper(static_cast<unsigned char>(c)) != 0 && i > 0 &&
                   std::islower(static_cast<unsigned char>(name[i - 1])) != 0) {
            out += ' ';
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else {
            out += c;
        }
    }
    // One spelling in the panel, whatever the file's key says.
    for (std::size_t at = out.find("olor"); at != std::string::npos; at = out.find("olor", at + 5)) {
        const char after = at + 4 < out.size() ? out[at + 4] : ' ';
        if (at > 0 && (out[at - 1] == 'c' || out[at - 1] == 'C') && (at == 1 || out[at - 2] == ' ') && (after == ' ' || after == 's')) {
            out.insert(at + 3, "u");
        }
    }
    if (!out.empty()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

std::string readableLabel(const std::string& label, const std::string& path) {
    std::string head = label;
    // A long parenthetical is a description, not part of the name: it goes to the tooltip ("samples (taps along ...)").
    if (const std::size_t paren = head.find(" ("); paren != std::string::npos) {
        const std::string tail = head.substr(paren + 2);
        if (tail.size() > 14 || tail.find(',') != std::string::npos) {
            head.resize(paren);
        }
    }
    if (head.empty()) {
        head = lastSegment(path);
    }
    // The engine's label defaults to the path ("camera/mode", "falloff/noiseAmount"): an internal name, not a label.
    if (const std::size_t slash = head.find_last_of('/'); slash != std::string::npos && head.find(' ') == std::string::npos) {
        head = head.substr(slash + 1);
    }
    if (head.find(' ') == std::string::npos && head.find('(') == std::string::npos) {
        return humaniseName(head); // one token: split its camelCase
    }
    head[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(head[0])));
    return head;
}

namespace {

// A name that ends in its unit: where the name ends, and the unit as it stands after a number.
std::pair<std::size_t, const char*> unitIn(const std::string& label) {
    static constexpr std::pair<std::string_view, const char*> kUnits[] = {
        {" (deg)", " deg"}, {" (m)", " m"}, {" (m/s)", " m/s"}, {" (s)", " s"}, {" (Hz)", " Hz"}, {" (radians)", " rad"}};
    for (const auto& [end, unit] : kUnits) {
        if (label.size() > end.size() && label.ends_with(end)) {
            return {label.size() - end.size(), unit};
        }
    }
    return {label.size(), ""};
}

} // namespace

std::string rowUnit(const RowFacts& f) {
    const std::string last = lastSegment(f.path);
    if (last == "temperature" || last == "colorTemperature" || last == "colourTemperature") {
        return " K";
    }
    return f.base.size() == 1 ? unitIn(f.label).second : "";
}

std::vector<std::string> rowChoices(const std::string& path) {
    if (path == "camera/mode") {
        return {"Orbit", "Free", "Spline"};
    }
    return {};
}

std::vector<std::pair<int, std::string>> rowChoices(const RowFacts& facts) {
    std::vector<std::pair<int, std::string>> out = facts.choices;
    if (out.empty()) {
        for (std::string& name : rowChoices(facts.path)) {
            out.emplace_back(static_cast<int>(out.size()), std::move(name));
        }
    }
    return facts.base.size() == 1 ? out : std::vector<std::pair<int, std::string>>{};
}

std::string rowValueFormat(const RowFacts& facts, const std::vector<float>& values) {
    float mag = 0.0f;
    for (const float v : values) {
        if (std::isfinite(v)) {
            mag = std::max(mag, std::fabs(v));
        }
    }
    std::string f = "%.3g";
    if (mag >= 1000.0f) {
        f = "%.0f"; // %.3g would print 6.5e+03
    } else if (mag > 0.0f && mag < 1.0e-3f) {
        f = "%.6f";
    }
    return f + rowUnit(facts);
}

std::string overrideWarning(const std::vector<std::string>& notes) {
    if (notes.empty()) {
        return {};
    }
    std::string s = notes.front();
    if (s.starts_with("the timeline sets ")) {
        s = "The timeline sets this on every frame.";
    } else if (s.starts_with("modulation route ")) {
        s = s.ends_with(" multiplies this value") ? "A modulation route multiplies this on every frame." : "A modulation route sets this on every frame.";
    } else if (!s.empty()) {
        s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    }
    if (notes.size() > 1) {
        s += fmt::format(" {} more {} it too.", notes.size() - 1, notes.size() == 2 ? "changes" : "change");
    }
    return s;
}

namespace {

// Values as the row says them: the name of a choice, On or Off, a number with its unit.
std::string shownValues(const RowFacts& f, const std::vector<float>& values) {
    if (values.size() == 1) {
        for (const auto& [value, name] : rowChoices(f)) {
            if (std::lround(values[0]) == value) {
                return name;
            }
        }
        if (f.kind == "bool") {
            return values[0] >= 0.5f ? "On" : "Off";
        }
    }
    return formatRowValues(values) + rowUnit(f);
}

} // namespace

RowColumns rowColumns(float width) {
    const Metrics& m = metrics();
    RowColumns c;
    c.actionsX = std::max(0.0f, width - 2.0f * m.valueAction);
    c.controlEnd = c.actionsX - m.grid;
    // At a usual panel's width the names get what a 116 pt control leaves, up to the longest of them: names that start
    // alike are told apart. A wide panel shares the room instead.
    c.controlX = std::round(std::max(width * 0.42f, std::min(232.0f, c.controlEnd - 116.0f)));
    c.labelEnd = c.controlX - m.itemSpacingX;
    if (c.controlEnd - c.controlX < 96.0f) {
        c.stacked = true;
        c.controlX = 0.0f; // the row's own indent
        c.controlEnd = width;
        c.labelEnd = std::max(1.0f, c.actionsX - m.grid);
    }
    return c;
}

RowView rowView(const RowFacts& f) {
    RowView v;
    v.label = readableLabel(f.label, f.path);
    v.label.resize(unitIn(v.label).first);
    v.base = formatRowValues(f.base);
    if (const auto choices = rowChoices(f); !choices.empty()) {
        for (const auto& [value, name] : choices) {
            if (std::lround(f.base[0]) == value) {
                v.base = name;
            }
        }
    } else {
        v.base += rowUnit(f);
    }
    if (!f.modulated.empty()) {
        v.modulated = formatRowValues(f.modulated) + rowUnit(f);
    }
    v.keyed = f.automated;
    v.keyHere = f.automated && f.keyHere;
    v.keyTip = v.keyHere ? "There is a key at the playhead. Click to set it to this value."
               : v.keyed ? "Add a key at the playhead. This value has keys at other times."
                         : "Add a key at the playhead";
    if (f.routes > 0) {
        v.routeTip = f.routes == 1 ? "1 modulation route moves this value"
                                   : fmt::format("{} modulation routes move this value", f.routes);
    }
    v.warning = overrideWarning(f.overridden);
    v.canReset = !f.defaults.empty() && f.defaults.size() == f.base.size() && !sameValues(f.defaults, f.base);
    v.resetTip = v.canReset ? "Back to the default, " + shownValues(f, f.defaults) : std::string("At its default");
    return v;
}

bool PollGate::due(Clock::time_point now) {
    if (last_ && now - *last_ < kModulatedPoll) {
        return false;
    }
    last_ = now;
    return true;
}

const char* rowActionLabel(RowAction a) {
    switch (a) {
    case RowAction::Reset: return "Reset to default";
    case RowAction::AddKey: return "Add key at the playhead";
    case RowAction::CopyPath: return "Copy path";
    case RowAction::MidiLearn: return "MIDI Learn...";
    case RowAction::ShowInModulation: return "Show in Modulation";
    case RowAction::ShowInMidi: return "Show in MIDI";
    }
    return "";
}

std::vector<RowMenuEntry> rowMenu(const RowFacts& facts, const RowGates& gates) {
    using session::Gate;
    using session::GateState;
    const RowView view = rowView(facts);
    std::vector<RowMenuEntry> menu;

    Gate reset = gates.edit;
    if (reset.enabled() && !view.canReset) {
        reset = Gate{GateState::Disabled, "Already at its default", {}};
    }
    menu.push_back({RowAction::Reset, std::move(reset)});

    menu.push_back({RowAction::AddKey, gates.addKey});

    menu.push_back({RowAction::CopyPath, Gate::ok()});

    Gate midi = Gate::ok();
    if (!gates.midiAvailable) {
        midi = Gate{GateState::Disabled, "MIDI is not available", {}};
    } else if (!facts.modulatable) {
        midi = Gate{GateState::Disabled, "Nothing can drive this value", {}};
    }
    menu.push_back({RowAction::MidiLearn, std::move(midi)});

    Gate show = Gate::ok();
    if (facts.routes == 0) {
        show = Gate{GateState::Disabled, "No route targets this value", {}};
    }
    menu.push_back({RowAction::ShowInModulation, std::move(show)});
    return menu;
}

std::string refusalNotice(const std::string& label, const std::string& reason, const std::string& retry) {
    std::string s = fmt::format("{} was not changed: {}", label, reason.empty() ? std::string("refused") : reason);
    if (!retry.empty()) {
        s += " (" + retry + ")";
    }
    return s;
}

} // namespace avgen::ui::kit
