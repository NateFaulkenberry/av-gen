#include "ui/studio/hands.hpp"

#include <imgui.h>

namespace avgen::ui::studio {

Hands handsNow() {
    Hands h;
    h.held = ImGui::IsAnyMouseDown(); // not IsAnyItemActive: a field with the cursor left in it is nobody's hand
    const ImGuiIO& io = ImGui::GetIO();
    h.input = h.held || io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f || io.MouseWheel != 0.0f ||
              io.MouseWheelH != 0.0f || !io.InputQueueCharacters.empty();
    for (int key = ImGuiKey_NamedKey_BEGIN; !h.input && key < ImGuiKey_NamedKey_END; ++key) {
        h.input = ImGui::IsKeyDown(static_cast<ImGuiKey>(key));
    }
    return h;
}

} // namespace avgen::ui::studio
