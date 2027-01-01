#include "ui/param_widget.hpp"

#include "app/engine.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/page.hpp"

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
    const ParamKind kind = kit::isColourValue({}, param.path(), n) ? ParamKind::Color : param.kind();
    switch (kind) {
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
        values[0] = static_cast<float>(v);
        changed = kit::slider(text, values, std::round(param.softMin(0)), std::round(param.softMax(0)), "%.0f", 0, {param.hardMin(0), param.hardMax(0)});
        values[0] = std::round(values[0]);
        break;
    }
    case ParamKind::Color:
        changed = kit::colour(text, values, n == 4, param.hardMax(0));
        break;
    case ParamKind::Float:
        changed = kit::slider(text, values, param.softMin(0), param.softMax(0), "%.3f", 0, {param.hardMin(0), param.hardMax(0)});
        break;
    default: {
        // The first part's range, for all of them.
        const float lo = param.softMin(0);
        const float hi = param.softMax(0);
        changed = kit::numbers(text, values, static_cast<int>(std::min<std::size_t>(n, 4)), param.hardMin(0), param.hardMax(0), "%.2f", std::max(0.001f, (hi - lo) / 300.0f));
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
