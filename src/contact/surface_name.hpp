#pragma once

// What a surface is made of, in a word a person would use (ADR-3232). Models arrive from other programs with names
// such as "M_Moss.001" and "Plane.003": a word for a material anywhere in the material's name wins, then one in the
// node's name, then the material's own name tidied, then the node's.

#include <string>
#include <string_view>

namespace avgen::contact {

// The material word in `name` ("moss", "rock", ...), or empty.
[[nodiscard]] std::string_view materialWord(std::string_view name);
// "M_Forest Floor.001" -> "forest floor". Empty for a name that says nothing ("Material.002", "Plane").
[[nodiscard]] std::string tidyName(std::string_view name);
[[nodiscard]] std::string surfaceName(std::string_view material, std::string_view node, std::string_view fallback);

// Whether a name is a plant's. `Solid` for one that says it is something else.
enum class Growth : std::uint8_t { Unknown, Plant, Solid };
[[nodiscard]] Growth growthFromName(std::string_view name);

} // namespace avgen::contact
