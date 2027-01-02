#pragma once

// The Edit inspector's sections, the logic half (ADR-2422; plan Phase E, E-3). ImGui-free.
//
// The inspector is a column of SECTIONS for what is selected: a node has Placement and Material (the
// rest of its values are the tree's, ui/edit/param_tree.*); a light has Light; the environment has Environment; the camera has Camera. A section is groups of
// ROWS, and a row is one parameter path drawn by the kit's property row (base, modulated, key dot, route badge, reset),
// so every value edit is one `GestureTransaction` and one undo entry. This file decides WHICH rows, in WHAT order,
// under WHICH heading and with WHAT note, from three kinds of input:
//
//   - curated tables, taken from the legacy Environment, Lights and Parameters panels so that nothing they offered is
//     lost (the parity checklists in docs/studio/parity-*.md list each control and where it lives now);
//   - what the engine reported: the owner's paths (ui/edit/param_index.*), `material.list` for a node, the paths
//     `parameter.get` said this scene does not register;
//   - the camera's mode, which decides which of its rows the picture ignores.
//
// A row whose path the scene does not register is dropped, never drawn empty. There is no "aim at selection" for the
// camera: the journey camera looks where it travels (the owner's camera-direction rule).

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::edit {

enum class SectionId : std::uint8_t { Node, Material, Light, Environment, Camera };
[[nodiscard]] const char* sectionName(SectionId id);

// What switching would fix, for a row the current state ignores (the camera's orbit rows in free mode).
struct RowFix {
    std::string path;
    float value = 0.0f;
    std::string label; // "Switch the camera to orbit mode"
};

struct RowSpec {
    std::string path;
    std::string label;      // "" = the engine's own
    std::string note;       // a line of the label's tooltip; "" = none
    bool logarithmic = false;
    bool ignored = false;   // the current state does not use it (a marker, not a lock: the value is real and saved)
    std::string ignoredWhy; // set on the FIRST row of a cause only; later rows are just marked. "the camera is in free mode, and this belongs to the orbit camera"
    std::optional<RowFix> fix;
};

struct Group {
    std::string title;     // "" = rows at the section's own level
    std::string gate;      // a bool parameter that switches the rest of the group on (rows grey out while it is off)
    bool open = true;
    std::vector<RowSpec> rows;
};

struct InspectorSection {
    SectionId id = SectionId::Node;
    std::string title;
    std::string empty;     // what to say when there are no rows
    std::vector<Group> groups;

    [[nodiscard]] std::size_t rowCount() const;
    // Every row's path, in drawing order (what the reader is told to poll).
    [[nodiscard]] std::vector<std::string> paths() const;
};

// ---- who owns a path ----------------------------------------------------------------------------------------------

enum class OwnerKind : std::uint8_t { None, Node, Light, Camera, Environment };
struct Owner {
    OwnerKind kind = OwnerKind::None;
    std::string name; // the node's name, the light's id
};
// "nodes/Fern/scale" -> Node "Fern"; "lights/key/intensity" -> Light "key"; "camera/fov" -> Camera; "env/..." and
// "scene/..." -> Environment. A path with a different root has no owner.
[[nodiscard]] Owner ownerOf(std::string_view path);

// The one name of a value that the engine's own label says badly or not at all, whole enough to stand alone ("Fog height
// (m)", "Wind speed"): what a selection's sections call it, less what their headings say, and what the tree of every value
// calls it. "" = the engine's label is the name.
[[nodiscard]] std::string curatedName(std::string_view path);
// Words a section adds to that name for some of the values it stands for (a light's unit), for a search; "" = none.
[[nodiscard]] std::string_view curatedExtraWords(std::string_view path);

// ---- the node ------------------------------------------------------------------------------------------------------

[[nodiscard]] std::string nodePrefix(const std::string& node); // "nodes/<node>/"
// Placement: position, rotation, scale, visible (and a journey anchor, when it has one).
[[nodiscard]] InspectorSection nodeSection(const std::string& node);
// `material.list {node}`'s paths, grouped: Emission, Surface, Thin film, Anisotropy, Other.
[[nodiscard]] InspectorSection materialSection(const std::string& node, const std::vector<std::string>& materialPaths);

// ---- a light -------------------------------------------------------------------------------------------------------

// The id a light's parameters are registered under: its name with '/', ' ' and '.' made '_' (Composition::authoredLightId
// of a light that has never been renamed).
[[nodiscard]] std::string lightIdOf(const std::string& name);
[[nodiscard]] std::string lightPrefix(const std::string& id); // "lights/<id>/"
// `hits` are the paths `parameter.search` found under the light's prefix; `type` is its type name ("point", "spot" ...).
[[nodiscard]] InspectorSection lightSection(const std::string& id, const std::string& type, const std::vector<std::string>& hits);
// The intensity's unit is per kind: lux for a sun, candela for a point or spot, nits for an area.
[[nodiscard]] std::string intensityLabel(const std::string& type);

// `document.patch` operations that add a light of `type` named `name` at `position` aimed along `direction`. A scene
// with no lights has no `lights` list to append to (`firstLight`): the patch then makes the list with this light in it.
[[nodiscard]] nlohmann::json addLightPatch(const std::string& type, const std::string& name, const float position[3],
                                           const float direction[3], bool firstLight = false);
// Operations that remove the light named `name` from `/lights` of the scene document `lights` (the array), guarded by a
// `test` on its name so a stale index changes nothing. Empty when no such light is in the array.
[[nodiscard]] nlohmann::json removeLightPatch(const nlohmann::json& lights, const std::string& name);

// ---- the environment ------------------------------------------------------------------------------------------------

// The curated Environment section. `absent(path)` says the scene does not register that parameter; the row is dropped,
// and a group with nothing left says so ("This scene has no wind field.").
[[nodiscard]] InspectorSection environmentSection(const std::function<bool(const std::string&)>& absent);
// Every path the Environment section can show, for the reader.
[[nodiscard]] std::vector<std::string> environmentPaths();

// ---- the camera ----------------------------------------------------------------------------------------------------

// `mode` is camera/mode (0 orbit, 1 free, 2 spline), `explicitFov` camera/lens/useExplicitFov. `hits` are the camera
// group's parameters. Rows the current mode ignores are marked, with the one-click fix.
[[nodiscard]] InspectorSection cameraSection(int mode, bool explicitFov, const std::vector<std::string>& hits);
[[nodiscard]] const char* cameraModeName(int mode);

} // namespace avgen::ui::edit
