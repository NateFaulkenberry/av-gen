#include "params/perform_controls.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <set>

namespace avgen::params {

namespace {

constexpr std::array<std::string_view, 4> kKinds{"slider", "switch", "button", "choices"};

Result<std::string> name(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_string() || it->get<std::string>().empty() || it->get<std::string>().size() > 200) {
        return fail("needs a '{}'", key);
    }
    return it->get<std::string>();
}

Result<void> onlyKeys(const nlohmann::json& j, std::initializer_list<std::string_view> known) {
    for (const auto& [key, value] : j.items()) {
        if (std::find(known.begin(), known.end(), key) == known.end()) {
            return fail("'{}' is not a key it takes ({})", key, fmt::join(known, ", "));
        }
    }
    return {};
}

Result<PerformControl> readOne(const nlohmann::json& j) {
    if (!j.is_object()) {
        return fail("must be an object");
    }
    if (auto r = onlyKeys(j, {"parameter", "label", "as", "choices"}); !r) {
        return std::unexpected(r.error());
    }
    PerformControl c;
    auto parameter = name(j, "parameter");
    auto label = name(j, "label");
    if (!parameter || !label) {
        return std::unexpected(!parameter ? parameter.error() : label.error());
    }
    c.parameter = std::move(*parameter);
    c.label = std::move(*label);
    if (const auto as = j.find("as"); as != j.end()) {
        const auto kind = std::find(kKinds.begin(), kKinds.end(), as->is_string() ? as->get<std::string>() : std::string());
        if (kind == kKinds.end()) {
            return fail("'as' must be one of {}", fmt::join(kKinds, ", "));
        }
        c.kind = static_cast<PerformControlKind>(kind - kKinds.begin());
    }
    const auto choices = j.find("choices");
    if ((choices != j.end()) != (c.kind == PerformControlKind::Choices)) {
        return fail("'choices' goes with as: choices, and only with it");
    }
    if (choices == j.end()) {
        return c;
    }
    if (!choices->is_array() || choices->size() < 2 || choices->size() > kMaxPerformChoices) {
        return fail("'choices' must be a list of 2 to {}", kMaxPerformChoices);
    }
    for (const auto& item : *choices) {
        if (!item.is_object() || !item.contains("value") || !item["value"].is_number()) {
            return fail("every choice is {{name, value}}");
        }
        if (auto r = onlyKeys(item, {"name", "value"}); !r) {
            return std::unexpected(r.error());
        }
        auto called = name(item, "name");
        if (!called) {
            return fail("every choice is {{name, value}}");
        }
        c.choices.push_back({std::move(*called), item["value"].get<float>()});
    }
    return c;
}

} // namespace

int PerformControl::choiceAt(float value) const {
    int best = -1;
    for (std::size_t i = 0; i < choices.size(); ++i) {
        if (best < 0 || std::abs(choices[i].value - value) < std::abs(choices[static_cast<std::size_t>(best)].value - value)) {
            best = static_cast<int>(i);
        }
    }
    return best;
}

std::string PerformControl::text(float value) const {
    if (kind == PerformControlKind::Choices && !choices.empty()) {
        return choices[static_cast<std::size_t>(choiceAt(value))].name;
    }
    if (kind == PerformControlKind::Switch || kind == PerformControlKind::Button) {
        return value >= 0.5f ? "on" : "off";
    }
    return fmt::format("{:.2f}", value);
}

Result<std::vector<PerformControl>> performControlsFromJson(const nlohmann::json& j) {
    std::vector<PerformControl> out;
    if (j.is_null()) {
        return out;
    }
    if (!j.is_array() || j.size() > kMaxPerformControls) {
        return fail("performControls must be a list of at most {}", kMaxPerformControls);
    }
    std::set<std::string> seen;
    for (std::size_t i = 0; i < j.size(); ++i) {
        auto one = readOne(j[i]);
        if (!one) {
            return fail("performControls[{}]: {}", i, one.error().message);
        }
        if (!seen.insert(one->parameter).second) {
            return fail("performControls[{}]: '{}' is in the list already", i, one->parameter);
        }
        out.push_back(std::move(*one));
    }
    return out;
}

nlohmann::json performControlsToJson(const std::vector<PerformControl>& controls) {
    if (controls.empty()) {
        return nullptr;
    }
    nlohmann::json out = nlohmann::json::array();
    for (const PerformControl& c : controls) {
        nlohmann::json j{{"parameter", c.parameter}, {"label", c.label}, {"as", kKinds[static_cast<std::size_t>(c.kind)]}};
        if (c.kind == PerformControlKind::Choices) {
            nlohmann::json choices = nlohmann::json::array();
            for (const PerformChoice& choice : c.choices) {
                choices.push_back({{"name", choice.name}, {"value", choice.value}});
            }
            j["choices"] = std::move(choices);
        }
        out.push_back(std::move(j));
    }
    return out;
}

} // namespace avgen::params
