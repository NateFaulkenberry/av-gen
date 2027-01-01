#pragma once

// The engine's warnings and a parameter's path as a person reads them: the same words in the footer, on Overview, in
// Inspect's Problems and in the modulation panel. ImGui-free.

#include <optional>
#include <string>
#include <string_view>

namespace avgen::ui {

// "procedural/lamp/material/glow" is "lamp, material, glow".
[[nodiscard]] std::string pathInWords(std::string_view path);

struct WarningWords {
    std::string title; // "A reaction does nothing"
    std::string under; // what about it
};
// Empty when there are no plainer words for the line.
[[nodiscard]] std::optional<WarningWords> warningWords(const std::string& line);

} // namespace avgen::ui
