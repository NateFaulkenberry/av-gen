#pragma once

// ADR-2204: the view domain. What the host's viewport draws (Full or Draft, ADR-2200) is session state, never
// project data: `view.get_state` reads it, `view.set_mode` changes it, and neither touches the project document, its
// revisions or its dirty flag. A host with a viewport (Studio's Application) implements `ViewHost`; one without
// (`avgen serve`, `avgen call`, `avgen mcp`) has none, and both tools are unavailable there with the reason.

#include "ai/tool_api.hpp"
#include "api/show_state.hpp"
#include "rendering/draft.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::api {

// Why the view is what it is. `Requested`: a client or the person asked; the others: the host forced Full because
// an audience is watching (ADR-2176's show reasons).
enum class ViewReason : std::uint8_t { None, Requested, OutputOpen, ShareOpen, PerformanceMode };
[[nodiscard]] const char* viewReasonName(ViewReason reason); // null-able on the wire: None is null

// The parked clock while in Draft (ADR-2203's default is frozen).
enum class ViewClock : std::uint8_t { Frozen, Ambient, Running };
[[nodiscard]] const char* viewClockName(ViewClock clock);

// The state report (the badge reads it verbatim).
struct ViewState {
    rendering::ViewMode mode = rendering::ViewMode::Full;
    ViewReason reason = ViewReason::None;
    std::vector<rendering::DraftFeatureState> features; // only rows not at Full, only features the scene uses
    std::vector<rendering::DraftDeclaration> declared;  // every declaration
    std::vector<std::string> present;                   // the declared features the open scene has (the Layers list)
    std::vector<std::string> hidden;                    // the layers turned off for looking (session only)
    ViewClock clock = ViewClock::Ambient;

    [[nodiscard]] nlohmann::json toJson() const;
};

// What `view.set_mode` asks for. `features` are session overrides on top of the defaults.
struct ViewRequest {
    rendering::ViewMode mode = rendering::ViewMode::Full;
    std::vector<std::pair<std::string, rendering::DraftTreatment>> features;
    std::optional<ViewClock> clock; // Frozen or Ambient; Running is never asked for
    // Layers turned off for looking at the scene, in either view (session state, never the project): feature ids whose
    // declaration implements Hidden. Refused while an audience is watching, like Draft.
    std::vector<std::string> hidden;
};

// A camera pose a render can look through (`render.capture camera: "viewport"`).
struct ViewportPose {
    float eye[3] = {0.0f, 0.0f, 0.0f};
    float aim[3] = {0.0f, 0.0f, 0.0f};
    float fovDegrees = 0.0f; // 0: the film's
};

class ViewHost {
public:
    virtual ~ViewHost() = default;
    // Host thread.
    [[nodiscard]] virtual ViewState viewState() const = 0;
    // Host thread. Applies on the next frame. A refusal is returned as is.
    [[nodiscard]] virtual std::optional<ai::ToolError> setViewMode(const ViewRequest& request) = 0;
    // Host thread. The pose the viewport is drawing now; nothing when there is none.
    [[nodiscard]] virtual std::optional<ViewportPose> viewportCamera() const = 0;
};

// The rule both a ViewHost and the tests use: Draft is refused while an audience is watching (an output, a share,
// performance mode); Full is always accepted. Returns the refusal, or nothing.
[[nodiscard]] std::optional<ai::ToolError> viewModeRefusal(const ShowState& show, rendering::ViewMode requested,
                                                           bool layersHidden = false);

// The reason to force Full with, while a show's reasons hold; None when nothing forces it.
[[nodiscard]] ViewReason forcedViewReason(const ShowState& show);

// Whether `request` needs the show checked: Draft, or any layer hidden (Full with nothing hidden is always accepted).
[[nodiscard]] inline bool viewRequestChangesPicture(const ViewRequest& request) {
    return request.mode == rendering::ViewMode::Draft || !request.hidden.empty();
}

// Checks each override against the declarations: an unknown feature id, or a treatment its declaration does not
// implement, is INVALID_ARGUMENTS {field: "features.<id>"}.
[[nodiscard]] std::optional<ai::ToolError> checkViewOverrides(
    const std::vector<rendering::DraftDeclaration>& declared,
    const std::vector<std::pair<std::string, rendering::DraftTreatment>>& features);

// The same for `hidden`: an unknown id, or one whose declaration does not implement Hidden, is INVALID_ARGUMENTS
// {field: "hidden"}.
[[nodiscard]] std::optional<ai::ToolError> checkViewHidden(const std::vector<rendering::DraftDeclaration>& declared,
                                                           const std::vector<std::string>& hidden);

} // namespace avgen::api
