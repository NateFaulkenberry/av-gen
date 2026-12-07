#include "ui/inspect/selection_logic.hpp"

#include <array>
#include <utility>

namespace avgen::ui {

namespace {

constexpr std::array<std::pair<WorldSelection::Kind, std::string_view>, 8> kElements{{
    {WorldSelection::Kind::Procedural, "procedural"},
    {WorldSelection::Kind::Field, "field"},
    {WorldSelection::Kind::Spline, "spline"},
    {WorldSelection::Kind::Sdf, "sdf"},
    {WorldSelection::Kind::Particles, "particles"},
    {WorldSelection::Kind::Material, "material"},
    {WorldSelection::Kind::Environment, "environment"},
    {WorldSelection::Kind::Camera, "camera"},
}};

} // namespace

std::string WorldSelection::parameterPrefix() const {
    switch (kind) {
    case Kind::Node: return "nodes/" + name + "/";
    case Kind::Procedural: return "procedural/" + name + "/";
    case Kind::Field: return "field/" + name + "/";
    case Kind::Spline: return "spline/" + name + "/";
    case Kind::Sdf: return "sdf/" + name + "/";
    case Kind::Particles: return "particles/" + name + "/";
    case Kind::Material: return "material/" + name + "/";
    case Kind::Environment: return "scene/";
    case Kind::Camera: return "camera/";
    case Kind::None: break;
    }
    return {};
}

std::string_view worldElementName(WorldSelection::Kind kind) {
    for (const auto& [k, name] : kElements) {
        if (k == kind) {
            return name;
        }
    }
    return {};
}

WorldSelection::Kind worldElementKind(std::string_view element) {
    for (const auto& [k, name] : kElements) {
        if (name == element) {
            return k;
        }
    }
    return WorldSelection::Kind::None;
}

WorldSelection worldSelectionOf(const studio::ProjectWorkspaceState& state) {
    using Subject = studio::InspectedSubject;
    if (state.subject.kind == Subject::Kind::Element) {
        const WorldSelection::Kind kind = worldElementKind(state.subject.element);
        if (kind != WorldSelection::Kind::None) {
            return {kind, state.subject.id};
        }
    }
    // The subject follows the selection's primary ref (StudioStore::syncSelection), and an asset, stem or result
    // subject leaves the selection as it was: the World panel shows the selection's node in every one of those cases.
    const SelectionRef& primary = state.selection.primaryRef();
    if (primary.kind == SelectionRef::Kind::Node && !primary.name.empty()) {
        return {WorldSelection::Kind::Node, primary.name};
    }
    return {};
}

void selectWorld(studio::StudioStore& store, const WorldSelection& choice) {
    switch (choice.kind) {
    case WorldSelection::Kind::None:
        store.inspect({});
        return;
    case WorldSelection::Kind::Node:
        store.select({SelectionRef{SelectionRef::Kind::Node, choice.name}});
        return;
    default:
        break;
    }
    studio::InspectedSubject subject;
    subject.kind = studio::InspectedSubject::Kind::Element;
    subject.id = choice.name;
    subject.element = std::string(worldElementName(choice.kind));
    store.inspect(std::move(subject));
}

void selectFromOutline(studio::StudioStore& store, const SelectionRef& ref, PickModifier modifier) {
    switch (modifier) {
    case PickModifier::Replace: store.select({ref}); return;
    case PickModifier::Add: store.addToSelection(ref); return;
    case PickModifier::Toggle: store.toggleSelected(ref); return;
    }
}

bool openNodeInInspect(studio::StudioStore& store, const std::string& node) {
    if (node.empty() || !store.session.projectOpen()) {
        return false;
    }
    store.select({SelectionRef{SelectionRef::Kind::Node, node}});
    return store.setWorkspace(shell::WorkspaceId::Inspect);
}

} // namespace avgen::ui
