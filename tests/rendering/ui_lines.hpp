#pragma once

// The dividers of the last frame, read from what Dear ImGui was told to draw: filled, one point thick, at least 100 long,
// and on whole points. A line drawn by `AddLine` is soft at its edges and is not one of them.

#include <imgui.h>
#include <imgui_internal.h>

#include <cmath>
#include <vector>

namespace testui {

struct Dividers {
    std::vector<float> across;  // the top of each
    std::vector<float> upright; // the left of each
};

// Of `window`, or with nullptr of every window that was drawn, in `color`.
inline Dividers dividers(const ImGuiWindow* window, ImU32 color) {
    Dividers out;
    const auto read = [&out, color](const ImDrawList* dl) {
        for (int i = 0; i + 5 < dl->IdxBuffer.Size; i += 3) {
            ImRect box(ImVec2(FLT_MAX, FLT_MAX), ImVec2(-FLT_MAX, -FLT_MAX));
            bool same = true;
            for (int k = 0; k < 6; ++k) {
                const ImDrawVert& v = dl->VtxBuffer[dl->IdxBuffer[i + k]];
                box.Add(v.pos);
                same = same && v.col == color;
            }
            const auto whole = [](float v) { return v == std::floor(v); };
            if (!same || !whole(box.Min.x) || !whole(box.Min.y) || !whole(box.Max.x) || !whole(box.Max.y)) {
                continue;
            }
            if (box.GetHeight() == 1.0f && box.GetWidth() >= 100.0f) {
                out.across.push_back(box.Min.y);
            } else if (box.GetWidth() == 1.0f && box.GetHeight() >= 100.0f) {
                out.upright.push_back(box.Min.x);
            }
        }
    };
    if (window != nullptr) {
        read(window->DrawList);
        return out;
    }
    for (const ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
        if (w->WasActive || w->Active) {
            read(w->DrawList);
        }
    }
    return out;
}

} // namespace testui
