#include "ui/harmony_controls.hpp"

#include "core/color.hpp"
#include "params/harmony_palette.hpp"
#include "params/parameter.hpp"
#include "sonic/chord.hpp"
#include "ui/style.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui {

namespace {

constexpr float kLabelWidth = 96.0f;

TransportBar::FieldRect lastItem() {
    return {ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y};
}

void label(const char* text) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", text);
    ImGui::SameLine(kLabelWidth);
}

ImU32 screenColor(const glm::vec3& linear) {
    const glm::vec3 c = glm::clamp(color::linearToSrgb(glm::max(linear, glm::vec3(0.0f))), glm::vec3(0.0f), glm::vec3(1.0f));
    return ImGui::GetColorU32(ImVec4(c.r, c.g, c.b, 1.0f)); // dimmed with the rest when disabled
}

void seconds(app::Engine& engine, const HarmonyWrite& write, const char* path, const char* name, float most, float none,
             TransportBar::FieldRect& rect) {
    label(name);
    const params::IParameter* p = engine.params().find(path);
    float v = p != nullptr ? p->baseComponent(0) : none;
    ImGui::PushID(path);
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::SliderFloat("##v", &v, 0.0f, std::max(most, v), "%.2f s") && p != nullptr) {
        write(*p, std::max(v, 0.0f));
    }
    rect = lastItem();
    ImGui::PopID();
}

void wheelRows(app::Engine& engine, const HarmonyWrite& write, HarmonyRects& drawn) {
    const params::HarmonyPalette& harmony = engine.harmony();
    const params::IParameter* p = engine.params().find("harmony/wheel");
    const int last = static_cast<int>(harmony.wheels.size()) - 1;
    const int chosen =
        p != nullptr && last >= 0 ? std::clamp(static_cast<int>(std::lround(p->baseComponent(0))), 0, last) : -1;
    label("Colour wheel");
    ImGui::SetNextItemWidth(-1.0f);
    const bool open = ImGui::BeginCombo(
        "##wheel", chosen >= 0 ? harmony.wheels[static_cast<std::size_t>(chosen)].name.c_str() : "not in this project");
    drawn.wheel = lastItem();
    if (open) {
        for (int i = 0; i <= last; ++i) {
            ImGui::PushID(i);
            if (ImGui::Selectable(harmony.wheels[static_cast<std::size_t>(i)].name.c_str(), i == chosen) && p != nullptr) {
                write(*p, static_cast<float>(i));
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }

    // The wheel in use (a track or a route can move it), and the three notes the colours are of.
    const int shown = last >= 0 ? std::clamp(harmony.wheelNow(), 0, last) : -1;
    const sonic::Chord& chord = harmony.state().chord;
    const float gap = 2.0f;
    const float width = std::max(4.0f, (ImGui::GetContentRegionAvail().x - gap * 11.0f) / 12.0f);
    const float height = ImGui::GetFrameHeight();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (int note = 0; note < 12; ++note) {
        if (note > 0) {
            ImGui::SameLine(0.0f, gap);
        }
        ImGui::Dummy(ImVec2(width, height));
        const auto at = static_cast<std::size_t>(note);
        drawn.notes[at] = lastItem();
        const ImVec2 a = ImGui::GetItemRectMin();
        const ImVec2 b = ImGui::GetItemRectMax();
        draw->AddRectFilled(a, b,
                            shown >= 0 ? screenColor(harmony.wheels[static_cast<std::size_t>(shown)].colors[at])
                                       : ImGui::GetColorU32(ImGuiCol_FrameBg),
                            2.0f);
        if (shown >= 0 && chord.root >= 0 && (note == chord.root || note == (chord.root + chord.third) % 12 ||
                                                note == (chord.root + chord.fifth) % 12)) {
            draw->AddRect(a, b, ImGui::GetColorU32(ImGuiCol_Text), 2.0f, 0, note == chord.root ? 3.0f : 1.5f);
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("%s", sonic::pitchClassName(note));
        }
    }
}

} // namespace

void drawHarmonyWheel(app::Engine& engine, const HarmonyWrite& write, HarmonyRects* rects) {
    HarmonyRects drawn;
    ImGui::PushID("harmony");
    ImGui::BeginDisabled(engine.harmony().empty());
    wheelRows(engine, write, drawn);
    ImGui::EndDisabled();
    ImGui::PopID();
    if (rects != nullptr) {
        *rects = drawn;
    }
}

void drawHarmony(app::Engine& engine, const HarmonyWrite& write, HarmonyRects* rects) {
    HarmonyRects drawn;
    ImGui::PushID("harmony");
    ImGui::BeginDisabled(engine.harmony().empty());
    wheelRows(engine, write, drawn);
    seconds(engine, write, "harmony/transition", "Chord fade", 8.0f, 0.0f, drawn.transition);
    seconds(engine, write, "harmony/hold", "Least hold", 8.0f, 0.0f, drawn.hold);
    seconds(engine, write, "harmony/wheelTransition", "Wheel fade", 20.0f, 0.0f, drawn.wheelTransition);
    label("Hold colours");
    const params::IParameter* p = engine.params().find("harmony/lock");
    bool locked = p != nullptr && p->baseComponent(0) >= 0.5f;
    if (ImGui::Checkbox("##lock", &locked) && p != nullptr) {
        write(*p, locked ? 1.0f : 0.0f);
    }
    drawn.lock = lastItem();
    ImGui::EndDisabled();
    ImGui::PopID();
    if (rects != nullptr) {
        *rects = drawn;
    }
}

} // namespace avgen::ui
