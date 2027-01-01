#include "ui/param_widget.hpp"

#include "app/engine.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/controls.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>

namespace avgen::ui {

bool drawParameterValue(app::Engine& engine, params::IParameter& param, const char* label) {
    using namespace params;
    // The label in a column of its own on the left, as Inspect's rows have it (ADR-3443). The label and the control are
    // one item to the caller, so its tooltip and its menu answer on both.
    const std::string name = label != nullptr ? label : param.label();
    std::string shown; // in words; a label that names a group keeps it ("fungi/lightWave" is "Fungi / Light wave")
    if (const std::string given = name.substr(0, name.find("##")); label != nullptr) {
        for (std::size_t from = 0; from <= given.size();) {
            const std::size_t slash = std::min(given.find('/', from), given.size());
            shown += (shown.empty() ? "" : " / ") + kit::readableLabel(given.substr(from, slash - from), param.path());
            from = slash + 1;
        }
    } else {
        shown = kit::readableLabel(given, param.path());
    }
    const kit::RowColumns columns = kit::rowColumns(ImGui::GetContentRegionAvail().x);
    const float left = ImGui::GetCursorPosX();
    ImGui::BeginGroup();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(kit::ellipsize(shown, columns.labelEnd,
                                          [](std::string_view s) { return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x; }).c_str());
    if (!columns.stacked) {
        ImGui::SameLine();
        ImGui::SetCursorPosX(left + columns.controlX);
    }
    ImGui::SetNextItemWidth(-1.0f);
    const std::string id = "##" + name;
    const char* text = id.c_str();
    const std::size_t n = param.componentCount();
    float values[4] = {};
    for (std::size_t i = 0; i < n && i < 4; ++i) {
        values[i] = param.baseComponent(i);
    }
    bool changed = false;
    switch (param.kind()) {
    case ParamKind::Bool: {
        bool b = values[0] >= 0.5f;
        changed = kit::check(text, &b);
        values[0] = b ? 1.0f : 0.0f;
        break;
    }
    case ParamKind::Int: {
        int v = static_cast<int>(std::lround(values[0]));
        if (const auto& choices = param.choices(); !choices.empty()) {
            const auto now = std::find_if(choices.begin(), choices.end(), [&](const ParamChoice& c) { return c.value == v; });
            if (kit::beginCombo(text, now != choices.end() ? now->name.c_str() : std::to_string(v).c_str())) {
                for (const ParamChoice& c : choices) {
                    ImGui::PushID(c.value);
                    if (ImGui::Selectable(c.name.c_str(), c.value == v) && c.value != v) {
                        values[0] = static_cast<float>(c.value);
                        changed = true;
                    }
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            break;
        }
        changed = ImGui::SliderInt(text, &v, static_cast<int>(param.softMin(0)),
                                   static_cast<int>(param.softMax(0)));
        values[0] = static_cast<float>(v);
        break;
    }
    case ParamKind::Color:
        changed = n == 4 ? ImGui::ColorEdit4(text, values, ImGuiColorEditFlags_Float)
                         : ImGui::ColorEdit3(text, values, ImGuiColorEditFlags_Float);
        break;
    case ParamKind::Float:
        changed = ImGui::SliderFloat(text, values, param.softMin(0), param.softMax(0));
        break;
    default: {
        // ImGui dereferences the range pointers; use the component-0 soft range for all lanes.
        const float lo = param.softMin(0);
        const float hi = param.softMax(0);
        changed = ImGui::SliderScalarN(text, ImGuiDataType_Float, values, static_cast<int>(n), &lo, &hi);
        break;
    }
    }
    ImGui::EndGroup();
    if (changed) {
        for (std::size_t i = 0; i < n && i < 4; ++i) {
            engine.setAuthoredBaseWithoutUndo(param, i, values[i]);
        }
    }
    return changed;
}

} // namespace avgen::ui
