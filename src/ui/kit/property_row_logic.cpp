#include "ui/kit/property_row_logic.hpp"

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

bool RowFacts::isColour() const {
    return (kind.find("colo") != std::string::npos) && (base.size() == 3 || base.size() == 4);
}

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
};

} // namespace

namespace {

// "roughnessScale" -> "Roughness scale"; "fov" -> "Field of view"; one word is capitalised.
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
    if (!out.empty()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

} // namespace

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

const char* rowUnitSuffix(const std::string& path) {
    const std::string last = lastSegment(path);
    if (last == "temperature" || last == "colorTemperature" || last == "colourTemperature") {
        return " K";
    }
    return "";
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

std::string rowValueFormat(const std::string& path, const std::vector<float>& values) {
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
    return f + rowUnitSuffix(path);
}

std::string overrideWarning(const std::vector<std::string>& notes) {
    if (notes.empty()) {
        return {};
    }
    std::string s = notes.front();
    if (!s.empty()) {
        s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    }
    if (notes.size() > 1) {
        s += fmt::format(" (and {} more)", notes.size() - 1);
    }
    return s;
}

RowView rowView(const RowFacts& f) {
    RowView v;
    v.label = readableLabel(f.label, f.path);
    v.base = formatRowValues(f.base);
    if (const auto choices = rowChoices(f); !choices.empty()) {
        for (const auto& [value, name] : choices) {
            if (std::lround(f.base[0]) == value) {
                v.base = name;
            }
        }
    } else if (*rowUnitSuffix(f.path) != '\0') {
        v.base += rowUnitSuffix(f.path);
    }
    if (!f.modulated.empty()) {
        v.modulated = formatRowValues(f.modulated);
        if (*rowUnitSuffix(f.path) != '\0') {
            v.modulated += rowUnitSuffix(f.path);
        }
    }
    v.keyed = f.automated;
    if (f.routes > 0) {
        v.routeBadge = f.routes == 1 ? "1 route" : fmt::format("{} routes", f.routes);
        v.routeTip = f.routes == 1 ? "1 modulation route targets this value"
                                   : fmt::format("{} modulation routes target this value", f.routes);
    }
    v.warning = overrideWarning(f.overridden);
    v.canReset = !f.defaults.empty() && f.defaults.size() == f.base.size() && !sameValues(f.defaults, f.base);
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
    case RowAction::Reset: return "Reset";
    case RowAction::AddKey: return "Add key";
    case RowAction::CopyPath: return "Copy path";
    case RowAction::MidiLearn: return "MIDI Learn...";
    case RowAction::ShowInModulation: return "Show in Modulation";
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
