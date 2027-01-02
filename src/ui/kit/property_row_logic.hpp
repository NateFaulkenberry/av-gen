#pragma once

// The property row's decisions, ImGui-free (ADR-2406; plan Phase E, E-1). The row is one kit component: read-only in
// Inspect, editable in Edit. It shows a parameter's label, its BASE value (the one a drag writes), the value in effect
// this frame when it differs (the modulated value, polled at 10 Hz), a key dot when a timeline track drives it, a badge
// with the number of modulation routes aimed at it, a reset when the base is not the default, and a warning when
// something overwrites the base every frame. This file turns one `parameter.get` entry into what the row draws, and the
// row's menu into entries with their gates. The drawing half is ui/kit/property_row.cpp; the gesture half is
// ui/kit/row_session.hpp.

#include "ui/session/gates.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::ui::kit {

// One parameter as `parameter.get` reports it, plus what the caller knows about modulation.
struct RowFacts {
    std::string path;
    std::string label;
    std::string group;
    std::string kind; // the engine's parameter kind name
    std::vector<float> base;
    std::vector<float> modulated; // the value in effect this frame; empty when it equals the base
    std::vector<float> defaults;
    float softMin = 0.0f;
    float softMax = 1.0f;
    float hardMin = 0.0f;
    float hardMax = 1.0f;
    bool modulatable = false;
    bool exposed = true;    // false: an internal value the legacy Parameters list hid (`parameter.get`'s `exposed`)
    bool automated = false; // a timeline track targets it (parameter.get's `automated`)
    bool keyHere = false;   // and has a key at the playhead (parameter.get's `keyAtPlayhead`)
    int routes = 0;         // modulation routes aimed at it (the caller: `modulation.list`)
    std::vector<std::pair<int, std::string>> choices; // its values' names, when it is a choice (`parameter.get`'s `choices`)
    std::vector<std::string> overridden; // `parameter.get`'s and `parameter.set`'s `overridden` notes

    [[nodiscard]] std::size_t components() const { return base.size(); }
    // A colour: three or four components in 0..1 under a colour kind.
    [[nodiscard]] bool isColour() const;
};

// One entry of `parameter.get`'s `parameters`. Nullopt when it has no path or no value.
[[nodiscard]] std::optional<RowFacts> parseRowFacts(const nlohmann::json& parameter);

// What the row draws.
struct RowView {
    std::string label;      // the engine's label, or the last path segment made readable, without its unit
    std::string base;       // "0.42" or "(0.56, 0.66, 0.75)"
    std::string modulated;  // the value in effect, only when it differs from the base
    bool keyed = false;     // a track drives it
    bool keyHere = false;   // the key mark is filled: a key sits at the playhead
    std::string keyTip;     // what a click on the key mark does now
    std::string resetTip;   // "Back to the default, 0.3"
    std::string routeTip;   // "" or "2 modulation routes move this value"
    std::string warning;    // "" or why the base is overwritten every frame
    bool canReset = false;  // the base is not the default
};
[[nodiscard]] RowView rowView(const RowFacts& facts);

// "0.42", "-3", "1200"; at most three significant digits, no trailing zeros.
[[nodiscard]] std::string formatRowValue(float v);
[[nodiscard]] std::string formatRowValues(const std::vector<float>& v);
// "Fog density" from "scene/fogDensity": the engine's label when it is a readable one, else the last path segment split
// at its capitals and capitalised. The engine's own label defaults to that segment ("roughnessScale"), which is a name
// in the file, not a label, so it is humanised too.
[[nodiscard]] std::string readableLabel(const std::string& label, const std::string& path);
// "roughnessScale" -> "Roughness scale", "fov" -> "Field of view": a name in a path, as a person reads it.
[[nodiscard]] std::string humaniseName(const std::string& name);

// Where a row's parts go in a panel `width` wide (ADR-3443). The same for every row whatever its depth, so labels,
// controls and the buttons at the end line up down the panel. Too narrow for that, the control goes under its label at the
// full width and the buttons stay at the label's end.
struct RowColumns {
    bool stacked = false;
    float labelEnd = 0.0f; // from the panel's left edge, all of them
    float controlX = 0.0f;
    float controlEnd = 0.0f;
    float actionsX = 0.0f; // reset, then the key
};
[[nodiscard]] RowColumns rowColumns(float width);

// Whether a value is a colour: the engine says so, or it is three or four numbers under a colour's name ("lights/key/color",
// "post/halation/tint"), which many of the engine's are.
[[nodiscard]] bool isColourValue(std::string_view kind, std::string_view path, std::size_t components);

// The named options of a parameter that is a choice, not a quantity ("camera/mode": Orbit, Free, Spline); empty for
// every other parameter. The value is the option's index.
[[nodiscard]] std::vector<std::string> rowChoices(const std::string& path);
// The same for a row, each with its value: the names it came with, else those above.
[[nodiscard]] std::vector<std::pair<int, std::string>> rowChoices(const RowFacts& facts);
// What is written after the number: " K" for a colour temperature, " deg" for "Azimuth (deg)", "" when it has no unit or is
// several numbers (the name's tooltip says theirs).
[[nodiscard]] std::string rowUnit(const RowFacts& facts);
// The printf format a slider or drag shows `values` with: three significant digits, never scientific notation, plus the
// unit ("%.0f K" for 6500).
[[nodiscard]] std::string rowValueFormat(const RowFacts& facts, const std::vector<float>& values);
// What overwrites the value every frame, in words for a person: the notes name paths, for an agent.
[[nodiscard]] std::string overrideWarning(const std::vector<std::string>& notes);

// The modulated value is polled at 10 Hz, never per frame (ADR-2366's rule for values that move without a revision).
inline constexpr std::chrono::milliseconds kModulatedPoll{100};
class PollGate {
public:
    using Clock = std::chrono::steady_clock;
    // True at most once per kModulatedPoll; the first call is due.
    [[nodiscard]] bool due(Clock::time_point now);
    void reset() { last_.reset(); }

private:
    std::optional<Clock::time_point> last_;
};

// ---- the row menu ---------------------------------------------------------------------------------------------------

enum class RowAction { Reset, AddKey, CopyPath, MidiLearn, ShowInModulation, ShowInMidi };
[[nodiscard]] const char* rowActionLabel(RowAction a); // "Reset to default", "Add key at the playhead", "Copy path", "MIDI Learn...", "Show in Modulation"

// The gates the caller computed for this row: `edit` is `parameter.set`'s and `transaction.begin`'s combined (the show,
// the writer, a refused call), `addKey` the keyframe tool's.
struct RowGates {
    session::Gate edit;
    session::Gate addKey;
    bool midiAvailable = true; // the hub can learn (Studio-owned live I/O, safe in a show)
};

struct RowMenuEntry {
    RowAction action = RowAction::CopyPath;
    session::Gate gate;
};
// The menu in order: Reset, Add key, Copy path, MIDI Learn..., Show in Modulation. A gate is Disabled with its reason
// when the action cannot apply (nothing to reset, a parameter nothing can modulate); never Hidden: the menu is the same
// on every row.
[[nodiscard]] std::vector<RowMenuEntry> rowMenu(const RowFacts& facts, const RowGates& gates);

// ---- a refusal -----------------------------------------------------------------------------------------------------

// One line for a refused edit: "Fog density was not changed: Not during a show (Waits for the show to stop)".
[[nodiscard]] std::string refusalNotice(const std::string& label, const std::string& reason, const std::string& retry);
inline constexpr std::chrono::milliseconds kNoticeLife{4000};

} // namespace avgen::ui::kit
