#include "ui/kit/property_row.hpp"

#include "ui/kit/icons.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h> // ClearActiveID: Esc ends the drag the widget still holds

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace avgen::ui::kit {

namespace {

enum class Widget { Slider, Drag, Colour, Toggle, Whole };

Widget widgetFor(const RowFacts& f) {
    if (f.kind == "bool") {
        return Widget::Toggle;
    }
    if (f.isColour()) {
        return Widget::Colour;
    }
    if (f.kind == "int" && f.components() == 1 && f.softMax > f.softMin && std::isfinite(f.softMin) && std::isfinite(f.softMax)) {
        return Widget::Whole; // a step COUNT drawn as a float reads "3.47" (ADR-570)
    }
    if (f.components() == 1 && f.softMax > f.softMin && std::isfinite(f.softMin) && std::isfinite(f.softMax) &&
        f.softMax - f.softMin < 1.0e5f) {
        return Widget::Slider;
    }
    return Widget::Drag;
}

// Draws the value widget over `values` (the number of components the parameter has). True when the person changed it.
bool valueWidget(Widget w, const RowFacts& f, std::vector<float>& values, float width, bool logarithmic) {
    ImGui::PushItemWidth(width);
    bool changed = false;
    const std::string fmtOwned = f.kind == "int" ? std::string("%.0f") : rowValueFormat(f.path, values);
    const char* fmtStr = fmtOwned.c_str();
    switch (w) {
    case Widget::Toggle: {
        bool on = values[0] > 0.5f;
        changed = ImGui::Checkbox("##v", &on);
        values[0] = on ? 1.0f : 0.0f;
        break;
    }
    case Widget::Colour: {
        // A colour whose range passes 1 is HDR (an emissive, a light): the picker must not clamp it.
        const ImGuiColorEditFlags hdr = f.hardMax > 1.0f ? (ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR) : 0;
        // R, G and B fields need about 44 pt each to show "255" unclipped. A narrower row shows one hex field instead
        // (or, for an HDR colour hex cannot hold, the swatch alone; its picker has the fields).
        const float fieldsNeed = static_cast<float>(values.size()) * (44.0f + ImGui::GetStyle().ItemInnerSpacing.x) +
                                 ImGui::GetFrameHeight();
        ImGuiColorEditFlags fit = 0;
        if (width < fieldsNeed) {
            fit = hdr != 0 ? ImGuiColorEditFlags_NoInputs : ImGuiColorEditFlags_DisplayHex;
        }
        changed = values.size() == 4
                      ? ImGui::ColorEdit4("##v", values.data(), ImGuiColorEditFlags_AlphaPreviewHalf | hdr | fit)
                      : ImGui::ColorEdit3("##v", values.data(), hdr | fit);
        break;
    }
    case Widget::Slider:
        changed = ImGui::SliderFloat("##v", values.data(), f.softMin, f.softMax, fmtStr,
                                     logarithmic ? ImGuiSliderFlags_Logarithmic : ImGuiSliderFlags_None);
        break;
    case Widget::Whole: {
        int whole = static_cast<int>(std::lround(values[0]));
        changed = ImGui::SliderInt("##v", &whole, static_cast<int>(f.softMin), static_cast<int>(f.softMax));
        if (changed) {
            values[0] = static_cast<float>(whole);
        }
        break;
    }
    case Widget::Drag:
        changed = ImGui::DragScalarN("##v", ImGuiDataType_Float, values.data(), static_cast<int>(values.size()), 0.01f,
                                     nullptr, nullptr, fmtStr);
        break;
    }
    ImGui::PopItemWidth();
    if (changed) {
        for (float& v : values) { // the engine clamps to the hard range; the row shows the same
            v = std::clamp(v, std::min(f.hardMin, f.hardMax), std::max(f.hardMin, f.hardMax));
        }
    }
    return changed;
}

} // namespace

PropertyRowResult propertyRow(const char* id, const RowFacts& facts, PropertyRowEnv& env) {
    const Palette& pal = palette();
    PropertyRowResult out;
    const RowView view = rowView(facts);
    const bool editable = env.gesture != nullptr && facts.components() > 0;
    RowGesture* g = env.gesture;
    const bool mine = g != nullptr && g->path() == facts.path;

    ImGui::PushID(id);
    const float avail = ImGui::GetContentRegionAvail().x;
    // The label column fits its own label (the section passes the longest), between 38% and 55% of the width.
    float labelW = env.labelWidth;
    if (labelW <= 0.0f) {
        const float want = ImGui::CalcTextSize(view.label.c_str()).x + metrics().itemSpacingX * 2.0f;
        labelW = std::clamp(want, avail * 0.38f, avail * 0.55f);
    }
    labelW = std::min(labelW, avail * 0.55f);
    // ADR-2672: a panel dragged narrow stacks the row (label above, value under it at the full width) rather than
    // squeezing the value under its minimum and pushing the trailing controls past the edge.
    const FormRowLayout fl = formRowLayout(avail, labelW, ImGui::CalcTextSize(view.label.c_str()).x, -1.0f,
                                           metrics().formMinControl + 110.0f, 0.0f);
    if (fl.stacked) {
        labelW = avail;
    }

    // The label is a selectable, so a right-click opens the row menu and a hover names the path.
    ImGui::AlignTextToFramePadding();
    ImGui::Selectable(view.label.c_str(), false, ImGuiSelectableFlags_None, ImVec2(labelW - metrics().itemSpacingX, 0.0f));
    if (ImGui::IsItemHovered()) {
        const bool clipped = ImGui::CalcTextSize(view.label.c_str()).x > labelW - metrics().itemSpacingX;
        const bool described = !facts.label.empty() && facts.label.size() > view.label.size() + 3;
        ImGui::SetTooltip("%s%s%s%s%s", clipped ? view.label.c_str() : "", clipped ? "\n" : "",
                          described ? facts.label.c_str() : "", described ? "\n" : "", facts.path.c_str());
    }
    if (ImGui::BeginPopupContextItem("rowmenu")) {
        for (const RowMenuEntry& e : rowMenu(facts, env.gates)) {
            if (gatedMenuItem(rowActionLabel(e.action), nullptr, e.gate)) {
                out.action = e.action;
            }
        }
        ImGui::EndPopup();
    }
    if (!fl.stacked) {
        ImGui::SameLine(labelW);
    }

    if (mine) {
        g->poll(env.now);
    }
    // The value: what the person sees is the drag while it runs, the base again after a refusal, else the base.
    std::vector<float> values = facts.base;
    if (mine && g->phase() == RowGesture::Phase::Dragging && g->latest().size() == values.size()) {
        values = g->latest();
    } else if (mine && g->snapBack() != nullptr && g->snapBack()->size() == values.size()) {
        values = *g->snapBack();
    }

    const std::vector<std::string> choices = rowChoices(facts.path);
    if (editable && !choices.empty() && facts.components() == 1) {
        // A choice among named options: one pick is one press, one write and one release, so one history entry.
        const long current = std::lround(values[0]);
        const std::string shownName = current >= 0 && static_cast<std::size_t>(current) < choices.size()
                                          ? choices[static_cast<std::size_t>(current)]
                                          : std::string("?");
        ImGui::PushItemWidth(std::max(std::min(80.0f, ImGui::GetContentRegionAvail().x - 60.0f), ImGui::GetContentRegionAvail().x - 150.0f));
        if (ImGui::BeginCombo("##v", shownName.c_str())) {
            for (std::size_t i = 0; i < choices.size(); ++i) {
                if (ImGui::Selectable(choices[i].c_str(), static_cast<long>(i) == current) && static_cast<long>(i) != current) {
                    const std::vector<float> picked{static_cast<float>(i)};
                    if (g->press(env.editGate, "Set " + view.label, facts.path, facts.base, env.now)) {
                        g->drag(picked);
                        if (g->release(env.now)) {
                            out.committed = true;
                            if (env.reader != nullptr) {
                                env.reader->noteBase(facts.path, picked);
                            }
                        }
                    } else {
                        g->release(env.now); // refused: the notice shows under the row
                    }
                }
            }
            ImGui::EndCombo();
        }
        ImGui::PopItemWidth();
    } else if (editable) {
        const Widget w = widgetFor(facts);
        const float trailing = 150.0f; // the modulated value, key dot, route badge and reset
        ImGui::BeginGroup();
        const bool changed = valueWidget(w, facts, values, std::max(std::min(80.0f, ImGui::GetContentRegionAvail().x - 60.0f), ImGui::GetContentRegionAvail().x - trailing), env.logarithmic);
        ImGui::EndGroup();
        const bool activated = w != Widget::Colour && ImGui::IsItemActivated();
        const bool deactivated = w != Widget::Colour && ImGui::IsItemDeactivated();
        bool pressedNow = false;
        if (activated || (changed && !g->active())) {
            pressedNow = g->press(env.editGate, "Set " + view.label, facts.path, facts.base, env.now);
        }
        // The press frame's change counts too (ADR-2698): a slider jumps to the click on the frame it is pressed, and a
        // click released on the next frame (a quick click, or any click at a low frame rate) changes nothing after
        // that. `mine` was read before the press, so without this the click committed the old value.
        if (changed && (mine || pressedNow)) {
            g->drag(values);
        }
        const bool open = mine && g->phase() == RowGesture::Phase::Dragging;
        if (open && ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            g->cancel();
            ImGui::ClearActiveID();
            values = facts.base;
        } else if (open && (deactivated || (w == Widget::Colour && !ImGui::IsAnyItemActive() &&
                                           !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)))) {
            const std::vector<float> sent = g->latest();
            if (g->release(env.now)) {
                out.committed = true;
                if (env.reader != nullptr) {
                    env.reader->noteBase(facts.path, sent);
                }
            }
        } else if (mine && g->phase() == RowGesture::Phase::Refused && (deactivated || !ImGui::IsAnyItemActive())) {
            g->release(env.now);
        }
    } else {
        monoText(view.base);
    }

    // The value in effect this frame, when something else is moving it.
    if (!view.modulated.empty()) {
        ImGui::SameLine();
        monoText("~" + view.modulated, pal.textMuted);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("In effect this frame. The slider sets the base value, %s.", view.base.c_str());
        }
    }
    // The key dot: filled when a track drives the value; a click adds a key.
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, view.keyed ? pal.accent : pal.textDisabled);
    ImGui::PushStyleColor(ImGuiCol_Button, 0);
    if (ImGui::SmallButton(icon::kDot)) {
        out.action = RowAction::AddKey;
    }
    ImGui::PopStyleColor(2);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", view.keyed ? "A track drives this value. Click to add a key here."
                                           : "Click to add a key here.");
    }
    if (!view.routeBadge.empty()) {
        ImGui::SameLine();
        if (chip("routes", view.routeBadge, 0, pal.textMuted, view.routeTip.c_str())) {
            out.action = RowAction::ShowInModulation;
        }
    }
    if (editable && view.canReset) {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, 0);
        const bool reset = gatedButton(icon::kUndo, env.editGate);
        ImGui::PopStyleColor();
        if (reset) {
            out.action = RowAction::Reset;
        }
    }

    if (out.action == RowAction::Reset && editable) {
        // Reset is one entry of its own, labelled "Reset <label>"; a refusal leaves the notice under the row.
        if (g->reset(env.editGate, view.label, facts.path, env.now)) {
            out.committed = true;
            if (env.reader != nullptr) {
                env.reader->noteBase(facts.path, facts.defaults);
            }
        }
        out.action.reset();
    }
    if (!view.warning.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, pal.warning);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::Text("%s %s", icon::kWarning, view.warning.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    if (mine) {
        if (const std::string* note = g->notice(env.now)) {
            ImGui::PushStyleColor(ImGuiCol_Text, pal.textMuted);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(note->c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
    }
    ImGui::PopID();
    return out;
}

} // namespace avgen::ui::kit
