#pragma once

// The engine's warnings and a parameter's path as a person reads them: the same words in the footer, on Overview, in
// Inspect's Problems and in the modulation panel. ImGui-free.

#include <optional>
#include <string>
#include <string_view>

namespace avgen::ui {

// "procedural/lamp/material/glow" is "lamp, material, glow".
[[nodiscard]] std::string pathInWords(std::string_view path);

// Why a file can't be used, from the engine's message: "It needs steel.material.json, and that file can't be read."
// With no such cause, what the message says without the names of the files it was reading when it stopped.
[[nodiscard]] std::string fileTroubleInWords(std::string_view message);

struct WarningWords {
    std::string title; // "A reaction does nothing"
    std::string under; // "From the beat to lamp's Emissive": which one, and why where that is known
    std::string sentence; // both as one, for a single line: "A reaction from the beat to lamp's Emissive does nothing."
};
// Empty when there are no plainer words for the line.
[[nodiscard]] std::optional<WarningWords> warningWords(const std::string& line);

} // namespace avgen::ui
