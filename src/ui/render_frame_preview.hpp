#pragma once

// The frames a render is actually writing (ADR-320), as the interface draws them: the host fills one of these from
// `RenderJob::takePreview` and the Render panel and the Render workspace both draw it.
//
// Not a second render of the same moment: these are the pixels `RenderJob` hashed and handed to the encoder,
// downscaled and uploaded by the host into one fixed 512x512 texture that is created once and written into in place --
// recreating it per frame would make ImGui cache a new bind group per frame, and the only way to clear that cache in
// this backend is to invalidate the whole device object set.

#include <cstdint>

namespace avgen::ui {

struct RenderFramePreview {
    bool enabled = false;            // the toggle; persisted in AppSettings (ADR-225)
    std::uint64_t texture = 0;       // ImTextureID of the host's upload target; 0 = nothing yet
    float u1 = 0.0f;                 // the corner of it the frame occupies
    float v1 = 0.0f;
    std::uint32_t width = 0;         // the copy's size
    std::uint32_t height = 0;
    std::uint32_t sourceWidth = 0;   // the deliverable's size it was sampled from
    std::uint32_t sourceHeight = 0;
    std::uint64_t index = 0;         // which frame of the sequence this is
    std::uint64_t hash = 0;          // that frame's own hash, as written to the file
    bool linearSource = false;       // an EXR render: the view must say the tone map is not applied
    bool live = false;               // a render is running; false = the last frame of one that ended
    std::uint64_t dropped = 0;       // frames the UI was too slow to collect (the drop policy working)
    [[nodiscard]] bool hasFrame() const { return texture != 0 && width > 0 && height > 0; }
};

// The picture, its caption (which frame, its hash) and the lines that say what it is not. Draws what the toggle shows
// once it is on; the checkbox itself belongs to the surface.
void drawRenderFramePreview(const RenderFramePreview& view);

// The checkbox's tooltip.
inline constexpr const char* kRenderFramePreviewHelp =
    "The frames this render is writing to the file -- the encoder's own pixels,\n"
    "read where they are hashed, not a second render of the same moment.\n"
    "Point-sampled down to at most 480 px, so fine detail aliases here and\n"
    "not in the file. Only the newest frame is kept.";

} // namespace avgen::ui
