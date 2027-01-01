#pragma once

// The Draft view's controls on the viewport (114 Phase D2; A3 section 4.4), drawn into the canvas overlay Inspect and
// Edit share. Everything it shows is the engine's: `view.get_state` is read once a frame (the one read the plan allows
// per frame besides session.info), the switch and the popover call `view.set_mode`, and "Render this view" calls
// `render.capture {camera: "viewport", view: "full", history: "seek"}`.
//
//   [Editor viewpoint ▾] [Full Draft Render this view] [move turn scale] [frame, frame all]      [clean] [keys]
//   DRAFT · Clouds: flat layer · Shadows: reduced · Crowd: 10 Hz · Clock: frozen      <- the badge; click: overrides
//   Particles may differ from the render                                               <- after a scrub (ADR-2235)

#include "ui/draft/draft_model.hpp"
#include "ui/editor_layout.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/page.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"

#include <imgui.h>

#include <functional>
#include <string>

namespace avgen::ui::draft {

class DraftControls {
public:
    DraftControls(session::SessionClient& client, studio::StudioStore& store) : model_(client, store) {}

    [[nodiscard]] DraftModel& model() { return model_; }
    [[nodiscard]] const DraftModel& model() const { return model_; }

    // The switch and the Render this view button, a group of the viewport's controls at `at`. Without `words`, Render this
    // view is its mark alone. Returns the group's top right corner; `at` when there is nothing to draw.
    ImVec2 drawToolbar(ImVec2 at, bool words);
    [[nodiscard]] static float renderWords(); // how much wider it is with its words
    // The badge, the progress chip and the pre-roll badge, down the viewport's left edge below the toolbar, from `top`.
    // True while the pointer is on one of them.
    bool drawBadges(const ui::CanvasRect& image, float top);
    // The still, over the picture, letterboxed. True while the pointer is on its actions.
    bool drawStill(const ui::CanvasRect& image);
    // Capture and tests: opens the override popover on the next frame.
    void openPopoverNext() { popoverWanted_ = true; }

private:
    void drawPopover();
    static kit::ButtonLook renderLook(bool words);

    DraftModel model_;
    bool popoverWanted_ = false;
    ImVec2 popoverAt_{};
};

} // namespace avgen::ui::draft
