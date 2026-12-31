#pragma once

// The controls a project puts on the Perform page (ADR-3421): parameters it already has, each with a name and a way to
// draw it. A project without the list shows none.
//
// JSON (a project's top-level "performControls"):
//   [ {"parameter": "macros/next", "label": "Next look", "as": "button"},
//     {"parameter": "macros/set", "label": "Colours", "as": "choices",
//      "choices": [{"name": "Dusk", "value": 0}, {"name": "Neon", "value": 0.5}]} ]
// `as`: slider (the default), switch (0 or 1), button (1 while it is held down, else 0) or choices.

#include "core/error.hpp"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::params {

enum class PerformControlKind : std::uint8_t { Slider, Switch, Button, Choices };

struct PerformChoice {
    std::string name;
    float value = 0.0f;
};

struct PerformControl {
    std::string parameter;
    std::string label;
    PerformControlKind kind = PerformControlKind::Slider;
    std::vector<PerformChoice> choices;

    // The choice nearest to a value (-1 without any).
    [[nodiscard]] int choiceAt(float value) const;
    // A value as the control says it: "Dusk", "on", "0.40".
    [[nodiscard]] std::string text(float value) const;
};

inline constexpr std::size_t kMaxPerformControls = 32;
inline constexpr std::size_t kMaxPerformChoices = 64;

[[nodiscard]] Result<std::vector<PerformControl>> performControlsFromJson(const nlohmann::json& j); // null: none
[[nodiscard]] nlohmann::json performControlsToJson(const std::vector<PerformControl>& controls);    // null when there are none

} // namespace avgen::params
