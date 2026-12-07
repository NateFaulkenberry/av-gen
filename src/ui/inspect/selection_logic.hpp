#pragma once

// The one selection, seen by its two readers (ADR-2364; plan section 7.2, decision O6, A3 section 4.3).
//
// Studio had three selection stores: the world editor's `Selection` (multi, node/light/camera refs), the legacy World
// panel's own `WorldSelection` (single, ten kinds), and the application's `viewportSelectedNode_` (written, never
// read). They were kept in step by hand at each pick site and once a frame in the control panel. Now there is one:
// `StudioStore::workspace.project.selection` plus `.subject`. The world editor holds a reference to that selection;
// the legacy World panel and Inspect both READ it through the functions here, and write it through the store.
//
//   publisher                         writes                                   read as
//   viewport pick, world editor       selection (in place)  -> syncSelection   World panel: Node; Inspect: Scene subject
//   World panel Overview: a node      store.select({Node})                     the same
//   World panel Overview: a field...  store.inspect({Element})                 World panel: Field; Inspect: Element
//   Inspect outline / Go to / used-by store.select / add / toggle              the same
//   undo / redo                       selection (EditContext::editSelectionRestored)
//
// ImGui-free; tests/unit/test_inspect_selection.cpp.

#include "ui/studio/store.hpp"

#include <string>
#include <string_view>

namespace avgen::ui {

// What the legacy World panel's Overview and Inspector show. `Node` is a composition node, whose parameters live under
// "nodes/<name>/"; the other kinds name things INSIDE the flattened scene (InspectedSubject::Kind::Element).
struct WorldSelection {
    enum class Kind { None, Node, Procedural, Field, Spline, Sdf, Particles, Material, Environment, Camera } kind = Kind::None;
    std::string name; // object name in the scene
    [[nodiscard]] std::string parameterPrefix() const; // "procedural/<name>/", "field/<name>/", ...
    friend bool operator==(const WorldSelection&, const WorldSelection&) = default;
};

// The element word for a kind ("procedural", ...), and back. Node and None have none.
[[nodiscard]] std::string_view worldElementName(WorldSelection::Kind kind);
[[nodiscard]] WorldSelection::Kind worldElementKind(std::string_view element);

// The legacy World panel's view of the one selection: the subject when it is an element, else the primary NODE of the
// scene selection (a light or a camera rig is not a World panel kind, so it reads as nothing there), else None.
[[nodiscard]] WorldSelection worldSelectionOf(const studio::ProjectWorkspaceState& state);

// The World panel choosing something: a node becomes THE selection, an element becomes the subject (the scene
// selection is left alone, as opening an asset leaves it), None clears the subject.
void selectWorld(studio::StudioStore& store, const WorldSelection& choice);

// Inspect's outline click (A3 section 4.3): plain replaces, Shift adds, Cmd toggles.
enum class PickModifier : std::uint8_t { Replace, Add, Toggle };
void selectFromOutline(studio::StudioStore& store, const SelectionRef& ref, PickModifier modifier);

// A note's (or a Go to row's) node opened in Inspect (ADR-2368, C1): the node becomes THE selection and Inspect shows.
// False when Inspect cannot be shown (no project is open) or the node is unnamed; the selection is then left alone.
bool openNodeInInspect(studio::StudioStore& store, const std::string& node);

} // namespace avgen::ui
