#include "ui/render_frame_preview.hpp"

#include "ui/kit/page_parts.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/render_logic.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>

namespace avgen::ui {

void drawRenderFramePreview(const RenderFramePreview& view) {
    const Palette& p = palette();
    if (!view.hasFrame()) {
        if (view.live) {
            kit::words("Waiting for the first frame");
        }
        return;
    }
    const float width = std::max(ImGui::GetContentRegionAvail().x, 64.0f);
    const float aspect = static_cast<float>(view.width) / static_cast<float>(std::max<std::uint32_t>(view.height, 1));
    // As wide as the card. A frame that is higher than wide gets the height of a wide one, so what is under it stays in sight.
    const float high = std::min(width / std::max(aspect, 0.01f), width * 9.0f / 16.0f);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    kit::picture(ImGui::GetWindowDrawList(), at, ImVec2(at.x + width, at.y + high),
                 {.texture = static_cast<ImTextureID>(view.texture), .uv1 = ImVec2(view.u1, view.v1), .aspect = aspect}, 3.0f);
    ImGui::Dummy(ImVec2(width, high));
    const bool over = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal);
    kit::words(fmt::format("Frame {}, {} x {}", workspace::countLabel(view.index), view.sourceWidth, view.sourceHeight));
    if (over || ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        // The frame's own code, as written to the file, ties what is on screen to one frame of the film (ADR-182).
        std::string more = fmt::format("The frame as it is in the file, made smaller.\nIts code: {:016x}", view.hash);
        if (view.dropped > 0) {
            more += fmt::format("\n{} frames went by without being shown.", workspace::countLabel(view.dropped));
        }
        ui::tooltipUnformatted(more.c_str());
    }
    if (!view.live) {
        // A still picture cannot say that its render is over.
        kit::words("The render has ended. This is the last frame it made.", p.warning);
    }
    if (view.linearSource) {
        kit::words("EXR, without the project's colours");
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ui::tooltipUnformatted("An EXR file holds the light itself. The project's tone, exposure, vignette and grain are not in it, "
                                   "and they are not shown here.");
        }
    }
}

} // namespace avgen::ui
