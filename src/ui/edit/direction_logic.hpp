#pragma once

// The camera's direction and its shot spans, the logic half, ImGui-free (ADR-2462; plan Phase E, E-14).
//
// Two blocks of the project document:
//   `autoDirector`      how the Auto-director cuts: its mode and the shot timing, speed and subject-hold limits.
//   `cameraShotSpans`   the director's cut as spans of film time (what world effects follow): start, end, whether the
//                       span travels, whether it spotlights, and the subject it is about.
// Both are written with `document.patch {document: "project"}` (ADR-2397), one patch, one history entry named for what
// changed, each opening with a `test` of the value being replaced so a stale read is refused whole.
//
// The rows are one table (`directionRows`): the drawing takes its rows from it and the pointer table's landing check
// (landing_logic.hpp) asks it, so the Camera section cannot name a pointer it has no row for.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::edit {

enum class DirectionKind : std::uint8_t { Choice, Seconds, MetersPerSecond, DegreesPerSecond, Count, Seed };

struct DirectionRow {
    std::string key;     // the `autoDirector` key: "mode", "minShot", ...
    std::string label;   // what a person reads
    std::string tip;
    DirectionKind kind = DirectionKind::Seconds;
    double lo = 0.0;
    double hi = 0.0;
    std::vector<std::string> choices; // Choice only: the document's spelling
    std::vector<std::string> shown;   // Choice only: what a person reads, same order
    [[nodiscard]] std::string pointer() const { return "/autoDirector/" + key; }
};

// Every row, in drawing order.
[[nodiscard]] const std::vector<DirectionRow>& directionRows();

// The block as `document.get {project}` has it, with the engine's defaults for what it does not say.
[[nodiscard]] nlohmann::json directionDefaults();
// `content["autoDirector"]` over the defaults.
[[nodiscard]] nlohmann::json parseDirection(const nlohmann::json& projectContent);

// The one-line reason the engine would refuse `key = value` on top of `current` ("" when it would take it).
[[nodiscard]] std::string directionRefusal(const nlohmann::json& current, const std::string& key, const nlohmann::json& value);
// `test` then `replace /autoDirector/<key>`.
[[nodiscard]] nlohmann::json directionPatch(const nlohmann::json& current, const std::string& key, const nlohmann::json& value);
[[nodiscard]] std::string directionLabel(const DirectionRow& row, const nlohmann::json& value);

// ---- the shot spans ------------------------------------------------------------------------------------------------

struct SpanRow {
    std::size_t index = 0; // its place in `cameraShotSpans`
    double start = 0.0;
    double end = 0.0;
    bool travel = false;
    bool spotlight = false;
    std::string subject;
};
[[nodiscard]] std::vector<SpanRow> parseSpans(const nlohmann::json& projectContent);

inline constexpr double kMinSpanSeconds = 0.1;
// A span's end kept after its start.
[[nodiscard]] double clampSpanEnd(double start, double end);
[[nodiscard]] double clampSpanStart(double start, double end);

// `key` is "start", "end", "travel", "spotlight" or "subject".
[[nodiscard]] nlohmann::json spanFieldPatch(const SpanRow& row, const std::string& key, const nlohmann::json& value);
[[nodiscard]] nlohmann::json spanAddPatch(double start, double lengthSeconds);
[[nodiscard]] nlohmann::json spanRemovePatch(const SpanRow& row);
[[nodiscard]] std::string spanLabel(const SpanRow& row, const std::string& what);
[[nodiscard]] std::string spanName(const SpanRow& row); // "0:12.0 - 0:18.5"

// The pointers the Camera section's direction and span rows edit, for the landing table.
[[nodiscard]] std::vector<std::string> directionPointers();

} // namespace avgen::ui::edit
