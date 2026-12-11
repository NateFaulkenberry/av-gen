#include "ui/render_frame_preview.hpp"

#include "ui/theme.hpp"

#include <imgui.h>

#include <algorithm>

namespace avgen::ui {

void drawRenderFramePreview(const RenderFramePreview& view) {
    // The tallest the thumbnail is allowed to be, in ImGui points. A 16:9 frame comes out 320x180 and a 9:16 one
    // 101x180, so a portrait output cannot push the caption off the surface.
    constexpr float kMaxPoints = 180.0f;
    if (view.hasFrame()) {
        // Fitted into a box, not given the width it would like: a preview whose only guarantee is that it says which
        // frame it is showing must not have the line that says so scrolled out of sight.
        const float avail = std::max(ImGui::GetContentRegionAvail().x, 64.0f);
        const float aspect = static_cast<float>(view.height) / static_cast<float>(std::max<std::uint32_t>(view.width, 1));
        float shown = std::min(avail, static_cast<float>(view.width));
        float tall = shown * aspect;
        if (tall > kMaxPoints) {
            tall = kMaxPoints;
            shown = tall / std::max(aspect, 0.01f);
        }
        ImGui::Image(static_cast<ImTextureID>(view.texture), ImVec2(shown, tall), ImVec2(0.0f, 0.0f),
                     ImVec2(view.u1, view.v1));
        // The hash is the frame's own, as written to the file, so what is on screen can be tied to a specific frame of
        // the deliverable rather than taken on trust (ADR-182).
        ImGui::TextDisabled("frame %llu of %ux%u, hash %016llx", static_cast<unsigned long long>(view.index),
                            view.sourceWidth, view.sourceHeight, static_cast<unsigned long long>(view.hash));
        if (!view.live) {
            // A finished, failed or cancelled render leaves its last frame on screen, and a still picture cannot tell
            // you which of those happened. Saying so is the whole difference between a record and a lie.
            ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
            ImGui::TextUnformatted("this render has ended -- the last frame it wrote");
            ImGui::PopStyleColor();
        }
        if (view.linearSource) {
            ImGui::TextWrapped("EXR is scene-linear, so it has no display appearance of its own. Shown clamped to 0-1 "
                               "and sRGB-encoded. The project's tone map, exposure, vignette and grain are NOT applied: "
                               "this shows what is in the file, not what a graded view of it looks like.");
        }
        if (view.dropped > 0) {
            ImGui::TextDisabled("%llu frames went by unshown (the newest always wins)",
                                static_cast<unsigned long long>(view.dropped));
        }
    } else if (view.live) {
        ImGui::TextDisabled("waiting for the first frame to come back");
    } else {
        ImGui::TextDisabled("frames appear here once a render starts");
    }
}

} // namespace avgen::ui
