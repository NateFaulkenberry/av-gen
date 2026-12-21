#pragma once

// ADR-2200: the Draft view -- a third axis beside the quality tier and the live ladder.
//
// A quality tier may only scale sampling (render_quality.hpp). The editor's Draft view deliberately changes the
// picture -- clouds drawn as a flat layer, the crowd casting no shadow -- so it cannot be a tier. It is a separate
// `ViewMode`, `Full` everywhere by default, and every heavy feature says, in code next to itself, what it does in
// Draft (`DraftDeclaration`). The renderer reports the treatments in force (`DraftFeatureState`), which is what a
// badge reads: a feature never silently disappears.
//
// Invariants (the tests enforce them):
//   * In `Full`, every treatment is `Full` and the frame is bit-identical to a renderer that never heard of Draft.
//   * A treatment never changes simulation state (particles, crowds, Astral grids, ecosystems step as in Full).
//   * A stand-in is a pure function of the scene, the time and the camera, and its pipeline is compiled at load.
//   * Every Environment must declare (a pure virtual on EnvironmentRenderer), and every other heavy feature is
//     listed by SceneRenderer::draftDeclarations(); a test fails on a missing or malformed declaration.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::rendering {

enum class ViewMode : std::uint8_t { Full, Draft };
enum class DraftTreatment : std::uint8_t { Full, Reduced, StandIn, Hidden };

[[nodiscard]] constexpr const char* viewModeName(ViewMode m) { return m == ViewMode::Draft ? "draft" : "full"; }
[[nodiscard]] constexpr std::optional<ViewMode> viewModeFromName(std::string_view name) {
    if (name == "full") return ViewMode::Full;
    if (name == "draft") return ViewMode::Draft;
    return std::nullopt;
}
[[nodiscard]] constexpr const char* draftTreatmentName(DraftTreatment t) {
    switch (t) {
    case DraftTreatment::Full: return "full";
    case DraftTreatment::Reduced: return "reduced";
    case DraftTreatment::StandIn: return "standin";
    case DraftTreatment::Hidden: return "hidden";
    }
    return "full";
}
[[nodiscard]] constexpr std::optional<DraftTreatment> draftTreatmentFromName(std::string_view name) {
    for (const auto t : {DraftTreatment::Full, DraftTreatment::Reduced, DraftTreatment::StandIn, DraftTreatment::Hidden}) {
        if (name == draftTreatmentName(t)) return t;
    }
    return std::nullopt;
}
[[nodiscard]] constexpr std::uint8_t draftBit(DraftTreatment t) { return static_cast<std::uint8_t>(1u << static_cast<unsigned>(t)); }

// What a heavy feature does in Draft. Small on purpose: Agent 2's volumetric lighting and Agent 3's crowd implement it.
struct DraftDeclaration {
    std::string_view feature;          // stable id: "clouds", "volume", "shadows", "motionBlurDof", "crowd", ...
    std::string_view label;            // badge text: "Clouds"
    DraftTreatment defaultTreatment = DraftTreatment::Full; // what Draft does unless asked otherwise
    std::string_view standIn;          // what StandIn draws ("flat cloud layer"); empty when StandIn is unsupported
    std::uint8_t supported = draftBit(DraftTreatment::Full); // draftBit() of every treatment it implements

    [[nodiscard]] constexpr bool supports(DraftTreatment t) const { return (supported & draftBit(t)) != 0; }
    // Well formed: an id and a label, Full always supported, the default supported, a StandIn named when offered.
    [[nodiscard]] constexpr bool valid() const {
        return !feature.empty() && !label.empty() && supports(DraftTreatment::Full) && supports(defaultTreatment) &&
               (!supports(DraftTreatment::StandIn) || !standIn.empty());
    }
};

// Which view, and any per-feature overrides of the declared defaults (an unknown or unsupported one is ignored by the
// renderer and reported by `SceneRenderer::setDraft`).
//
// `hidden` is the Layers panel's switch: features the person has turned off for looking at the scene. It applies in Full
// as well as Draft (a Full frame with nothing hidden is bit-identical to one that never heard of it), is session state
// only, and an id whose declaration does not implement Hidden is ignored.
struct DraftRequest {
    ViewMode mode = ViewMode::Full;
    std::vector<std::pair<std::string, DraftTreatment>> overrides;
    std::vector<std::string> hidden;
    friend bool operator==(const DraftRequest&, const DraftRequest&) = default;
};

// The treatment a declaration gets under a request: Hidden when its layer is turned off; Full in Full; else the override when supported, else the default.
[[nodiscard]] inline DraftTreatment resolveDraftTreatment(const DraftDeclaration& d, const DraftRequest& r) {
    if (d.supports(DraftTreatment::Hidden)) {
        for (const std::string& id : r.hidden) {
            if (id == d.feature) {
                return DraftTreatment::Hidden; // a layer turned off for viewing, in either view
            }
        }
    }
    if (r.mode == ViewMode::Full) {
        return DraftTreatment::Full;
    }
    for (const auto& [feature, t] : r.overrides) {
        if (feature == d.feature && d.supports(t)) {
            return t;
        }
    }
    return d.defaultTreatment;
}

// One row of the state report (only features the scene uses whose treatment is not Full).
// ADR-2203: every feature id a declaration may carry, for checking a project's `editor.draft` block where the
// renderer is not at hand (the engine's load). A GPU test checks it against SceneRenderer::draftDeclarations().
inline constexpr std::string_view kDraftFeatureIds[] = {"clouds", "astral",       "ecosystem",     "volume",
                                                        "volumetricLight", "shadows", "motionBlurDof", "crowd", "city",
                                                        "particles", "water", "heightMaps", "atmospherics"};

// ADR-2203: a project's `editor.draft` block -- how this project wants the editor's Draft view. Never applied to a
// render unless the render asks for Draft; never part of the final picture.
struct EditorDraft {
    std::vector<std::pair<std::string, DraftTreatment>> features; // per-feature treatments over the defaults
    std::optional<bool> frozenClock;                              // the parked clock in Draft; unset: frozen
    [[nodiscard]] bool empty() const { return features.empty() && !frozenClock; }
    friend bool operator==(const EditorDraft&, const EditorDraft&) = default;
};

struct DraftFeatureState {
    std::string feature;
    std::string label;
    DraftTreatment treatment = DraftTreatment::Full;
    std::string standIn;
    std::string detail; // "1 cascade, 1024", "crowd casts no shadow"
};

} // namespace avgen::rendering
