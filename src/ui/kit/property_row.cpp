#include "ui/kit/property_row.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h> // ClearActiveID: Esc ends the drag the widget still holds

#include <algorithm>
#include <array>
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

// The number beside a slider: room for "-12.34", or for "-12.3 deg", and never more than the slider has.
float numberPart(const RowFacts& f, float width) { return std::min(rowUnit(f).empty() ? 52.0f : 84.0f, width * 0.45f); }

// Draws the value widget over `values` (the number of components the parameter has). True when the person changed it.
bool valueWidget(Widget w, const RowFacts& f, std::vector<float>& values, float width, bool logarithmic) {
    ImGui::PushItemWidth(width);
    bool changed = false;
    const std::string fmtOwned = f.kind == "int" ? std::string("%.0f") : rowValueFormat(f, values);
    const char* fmtStr = fmtOwned.c_str();
    switch (w) {
    case Widget::Toggle: {
        // A box the size of the text's line, in the middle of the row.
        const float y = ImGui::GetCursorPosY();
        const float side = ImGui::GetFontSize() + 4.0f;
        ImGui::SetCursorPosY(y + std::round((metrics().valueRowHeight - side) * 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2.0f, 2.0f));
        bool on = values[0] > 0.5f;
        changed = ImGui::Checkbox("##v", &on);
        ImGui::PopStyleVar();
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
        changed = slider("##v", values.data(), f.softMin, f.softMax, fmtStr,
                         logarithmic ? ImGuiSliderFlags_Logarithmic : ImGuiSliderFlags_None, {f.hardMin, f.hardMax}, numberPart(f, width));
        break;
    case Widget::Whole: {
        values[0] = std::round(values[0]);
        changed = slider("##v", values.data(), std::round(f.softMin), std::round(f.softMax), "%.0f", ImGuiSliderFlags_None, {f.hardMin, f.hardMax},
                         numberPart(f, width));
        values[0] = std::round(values[0]);
        break;
    }
    case Widget::Drag: {
        // Three numbers share a narrow row: one that would be cut is in the small size, as are its neighbours.
        const float n = static_cast<float>(values.size());
        const float field = (width - (n - 1.0f) * ImGui::GetStyle().ItemInnerSpacing.x) / n;
        float widest = 0.0f;
        for (const float v : values) {
            std::array<char, 64> text{};
            ImFormatString(text.data(), text.size(), fmtStr, static_cast<double>(v));
            widest = std::max(widest, ImGui::CalcTextSize(text.data()).x);
        }
        const bool small = values.size() > 1 && widest + 6.0f > field;
        if (small) {
            ImGui::PushFont(nullptr, metrics().fontCaption);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(3.0f, (metrics().valueRowHeight - ImGui::GetFontSize()) * 0.5f));
        }
        changed = ImGui::DragScalarN("##v", ImGuiDataType_Float, values.data(), static_cast<int>(values.size()), 0.01f,
                                     nullptr, nullptr, fmtStr);
        if (small) {
            ImGui::PopStyleVar();
            ImGui::PopFont();
        }
        break;
    }
    }
    ImGui::PopItemWidth();
    if (changed) {
        for (float& v : values) { // the engine clamps to the hard range; the row shows the same
            v = std::clamp(v, std::min(f.hardMin, f.hardMax), std::max(f.hardMin, f.hardMax));
        }
    }
    return changed;
}

// The frame of every control on a row is the row's height.
class RowStyle {
public:
    RowStyle() {
        const float pad = (metrics().valueRowHeight - ImGui::GetFontSize()) * 0.5f;
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(metrics().framePadX, pad));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(metrics().itemInnerX, metrics().valueRowGap));
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
    }
    ~RowStyle() { ImGui::PopStyleVar(3); }
    RowStyle(const RowStyle&) = delete;
    RowStyle& operator=(const RowStyle&) = delete;
};

float textWidth(std::string_view s) { return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x; }

// Text on the row's baseline without an item: the badges and the live value beside a label.
void drawText(ImVec2 at, ImU32 colour, std::string_view text) {
    const float y = at.y + (metrics().valueRowHeight - ImGui::GetFontSize()) * 0.5f;
    ImGui::GetWindowDrawList()->AddText(ImVec2(at.x, std::floor(y)), ImGui::GetColorU32(colour), text.data(), text.data() + text.size());
}

// The value's control, bound to the gesture, `width` wide at the cursor. The values drawn are what the person sees: the
// drag while it runs, the base again after a refusal, else the base.
void valueControl(const RowFacts& facts, const RowView& view, PropertyRowEnv& env, float width, PropertyRowResult& out) {
    RowGesture* g = env.gesture;
    if (g == nullptr || facts.components() == 0) {
        ImGui::AlignTextToFramePadding();
        monoText(view.base);
        return;
    }
    const bool mine = g->path() == facts.path;
    std::vector<float> values = facts.base;
    if (mine && g->phase() == RowGesture::Phase::Dragging && g->latest().size() == values.size()) {
        values = g->latest();
    } else if (mine && g->snapBack() != nullptr && g->snapBack()->size() == values.size()) {
        values = *g->snapBack();
    }
    for (float& v : values) { // never "-0"
        v = std::fabs(v) < 1.0e-6f ? 0.0f : v;
    }
    if (const auto choices = rowChoices(facts); !choices.empty()) {
        // A choice among named options: one pick is one press, one write and one release, so one history entry.
        const long current = std::lround(values[0]);
        std::string shownName = std::to_string(current); // a route or a pad may leave it between two of them
        for (const auto& [value, name] : choices) {
            shownName = value == current ? name : shownName;
        }
        ImGui::SetNextItemWidth(width);
        if (!beginCombo("##v", shownName)) {
            return;
        }
        for (const auto& [value, name] : choices) {
            ImGui::PushID(value);
            const bool pick = ImGui::Selectable(name.c_str(), value == current) && value != current;
            ImGui::PopID();
            if (!pick) {
                continue;
            }
            const std::vector<float> picked{static_cast<float>(value)};
            if (!g->press(env.editGate, "Set " + view.label, facts.path, facts.base, env.now)) {
                g->release(env.now); // refused: the notice shows under the row
                continue;
            }
            g->drag(picked);
            if (g->release(env.now)) {
                out.committed = true;
                if (env.reader != nullptr) {
                    env.reader->noteBase(facts.path, picked);
                }
            }
        }
        ImGui::EndCombo();
        return;
    }
    const Widget w = widgetFor(facts);
    ImGui::BeginGroup();
    const bool changed = valueWidget(w, facts, values, width, env.logarithmic);
    ImGui::EndGroup();
    if (w == Widget::Slider && !facts.modulated.empty() && !env.logarithmic) {
        // Where the value is now, on the slider that sets its base.
        const ImVec2 a = ImGui::GetItemRectMin();
        const ImVec2 b = ImGui::GetItemRectMax();
        const float t = std::clamp((facts.modulated[0] - facts.softMin) / (facts.softMax - facts.softMin), 0.0f, 1.0f);
        const float track = b.x - a.x - numberPart(facts, width) - metrics().itemInnerX;
        const float x = a.x + 3.0f + t * (track - 6.0f);
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x - 1.0f, b.y - 5.0f), ImVec2(x + 1.0f, b.y - 1.0f), palette().accent);
    }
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
}

// Reset and the key mark, at the row's end.
void rowButtons(const RowFacts& facts, const RowView& view, PropertyRowEnv& env, ImVec2 at, PropertyRowResult& out) {
    const Palette& pal = palette();
    const float side = metrics().valueAction;
    const float y = at.y + std::round((metrics().valueRowHeight - side) * 0.5f);
    ImGui::SetCursorPos(ImVec2(at.x, y));
    session::Gate reset = env.editGate;
    if (!view.canReset || env.gesture == nullptr) {
        reset = session::Gate{session::GateState::Disabled, view.resetTip, {}};
    }
    if (iconButton("reset", icon::kReset, view.resetTip.c_str(), reset, pal.text)) {
        out.action = RowAction::Reset;
    }
    ImGui::SetCursorPos(ImVec2(at.x + side, y));
    if (keyButton("key", view.keyHere ? KeyMark::Here : view.keyed ? KeyMark::Elsewhere : KeyMark::None, view.keyTip.c_str(),
                  env.gates.addKey)) {
        out.action = RowAction::AddKey;
    }
}

// The last item's right-click menu.
void rowContextMenu(const RowFacts& facts, PropertyRowEnv& env, PropertyRowResult& out) {
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(metrics().itemSpacingX, metrics().gapGroup));
    if (ImGui::BeginPopupContextItem("rowmenu")) {
        for (const RowMenuEntry& e : rowMenu(facts, env.gates)) {
            if (gatedMenuItem(rowActionLabel(e.action), nullptr, e.gate)) {
                out.action = e.action;
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
}

// What a chosen Reset does: one entry of its own, "Reset <label>"; a refusal leaves the notice under the row.
void applyReset(const RowFacts& facts, const RowView& view, PropertyRowEnv& env, PropertyRowResult& out) {
    if (out.action != RowAction::Reset || env.gesture == nullptr) {
        return;
    }
    if (env.gesture->reset(env.editGate, view.label, facts.path, env.now)) {
        out.committed = true;
        if (env.reader != nullptr) {
            env.reader->noteBase(facts.path, facts.defaults);
        }
    }
    out.action.reset();
}

// The lines under a row: why its base is overwritten, and a refusal while it lives. The cursor is left under them.
void linesUnder(const RowFacts& facts, const RowView& view, PropertyRowEnv& env, float x, float y) {
    const Palette& pal = palette();
    const auto line = [&](ImU32 colour, const std::string& text) {
        ImGui::SetCursorPos(ImVec2(x, y));
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::PushTextWrapPos(env.width > 0.0f ? env.left + env.width : 0.0f);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        y = ImGui::GetCursorPosY() + metrics().grid;
    };
    if (!view.warning.empty()) {
        line(pal.warning, std::string(icon::kWarning) + " " + view.warning);
    }
    if (env.gesture != nullptr && env.gesture->path() == facts.path) {
        if (const std::string* note = env.gesture->notice(env.now)) {
            line(pal.textMuted, *note);
        }
    }
    ImGui::SetCursorPos(ImVec2(x, y));
}

struct Placed {
    ImVec2 at;        // the row's top left, window coordinates
    float left = 0.0f;
    RowColumns columns;
};

Placed place(const PropertyRowEnv& env) {
    Placed p;
    p.at = ImGui::GetCursorPos();
    p.left = env.width > 0.0f ? env.left : p.at.x;
    p.columns = rowColumns(env.width > 0.0f ? env.width : ImGui::GetContentRegionAvail().x);
    return p;
}

} // namespace

PropertyRowResult propertyRow(const char* id, const RowFacts& facts, PropertyRowEnv& env) {
    const Palette& pal = palette();
    const Metrics& m = metrics();
    PropertyRowResult out;
    const RowView view = rowView(facts);
    ImGui::PushID(id);
    const Placed at = place(env);
    const RowColumns& c = at.columns;
    {
        const RowStyle style;
        const float indent = at.at.x - at.left;
        const float labelEnd = std::max(c.labelEnd, indent + 24.0f);
        if (env.off) {
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.6f);
        }
        if (env.gesture != nullptr && env.gesture->path() == facts.path) {
            env.gesture->poll(env.now);
        }

        // What moves the value, at the label's end, right to left: MIDI, routes, then the value in effect.
        const std::string midi = env.midiOf ? env.midiOf(facts.path) : std::string{};
        const float badge = m.valueAction - 4.0f;
        float end = labelEnd;
        const float badgeY = at.at.y + std::round((m.valueRowHeight - m.valueAction) * 0.5f);
        if (!midi.empty()) {
            end -= badge;
            ImGui::SetCursorPos(ImVec2(at.left + end, badgeY));
            if (iconButton("midi", icon::kMidi, ("Moved by " + midi).c_str(), session::Gate::ok(), pal.accent, ImVec2(badge, m.valueAction))) {
                out.action = RowAction::ShowInMidi;
            }
        }
        if (!view.routeTip.empty()) {
            end -= badge;
            ImGui::SetCursorPos(ImVec2(at.left + end, badgeY));
            const std::string tip = view.routeTip + (view.modulated.empty() ? std::string{} : "\nNow " + view.modulated);
            if (iconButton("routes", icon::kRoute, tip.c_str(), session::Gate::ok(), pal.accent, ImVec2(badge, m.valueAction))) {
                out.action = RowAction::ShowInModulation;
            }
        }
        const float room = end - indent - (end < labelEnd ? 2.0f : 0.0f);
        const float labelText = textWidth(view.label);
        if (!view.modulated.empty()) {
            const MonoScope mono;
            const float w = textWidth(view.modulated);
            if (labelText + m.itemSpacingX + w <= room) {
                const ImVec2 origin = ImGui::GetWindowPos();
                drawText(ImVec2(origin.x + at.left + end - w - 2.0f - ImGui::GetScrollX(), origin.y + at.at.y - ImGui::GetScrollY()),
                         pal.textMuted, view.modulated);
            }
        }

        // The label is a selectable, so a right-click opens the row menu and a hover names the path.
        const std::string shown = ellipsize(view.label, room, textWidth);
        ImGui::SetCursorPos(at.at);
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, 0);
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, 0);
        ImGui::Selectable((shown + "###label").c_str(), false, ImGuiSelectableFlags_None, ImVec2(std::max(1.0f, room), m.valueRowHeight));
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemHovered()) {
            std::string tip = shown != view.label ? view.label + "\n" : std::string{};
            if (!facts.label.empty() && facts.label.size() > view.label.size() + 3) {
                tip += facts.label + "\n"; // the engine's longer description
            }
            if (!env.note.empty()) {
                tip += env.note + "\n";
            }
            if (!view.modulated.empty()) {
                tip += "Now " + view.modulated + ", set to " + view.base + "\n";
            }
            tip += facts.path;
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
            ImGui::TextUnformatted(tip.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        rowContextMenu(facts, env, out);

        const float controlLeft = c.stacked ? indent : std::max(c.controlX, labelEnd + m.grid);
        const float controlY = at.at.y + (c.stacked ? m.valueRowPitch() : 0.0f);
        ImGui::SetCursorPos(ImVec2(at.left + controlLeft, controlY));
        ImGui::BeginDisabled(env.off);
        valueControl(facts, view, env, std::max(24.0f, c.controlEnd - controlLeft), out);
        ImGui::EndDisabled();
        rowButtons(facts, view, env, ImVec2(at.left + c.actionsX, at.at.y), out);
        applyReset(facts, view, env, out);
        if (env.off) {
            ImGui::PopStyleVar();
        }
        linesUnder(facts, view, env, at.at.x, controlY + m.valueRowPitch());
    }
    ImGui::PopID();
    return out;
}

float headingHeight(bool strong) { return strong ? metrics().pageButton : metrics().valueRowHeight; }

float headingPitch(bool strong, bool open) {
    return headingHeight(strong) + metrics().valueRowGap + (strong && open ? 6.0f : 0.0f); // the first row stands off its card
}

HeadingResult propertyHeading(const HeadingSpec& spec, PropertyRowEnv& env) {
    const Palette& pal = palette();
    const Metrics& m = metrics();
    const float tall = headingHeight(spec.strong);
    HeadingResult out;
    ImGui::PushID(spec.id);
    const Placed at = place(env);
    const RowColumns& c = at.columns;
    const float width = env.width > 0.0f ? env.width : ImGui::GetContentRegionAvail().x;
    {
        const RowStyle style;
        const float indent = at.at.x - at.left;
        const ImVec2 origin(ImGui::GetWindowPos().x - ImGui::GetScrollX(), ImGui::GetWindowPos().y - ImGui::GetScrollY());
        if (spec.strong) {
            const ImVec2 corner(origin.x + at.left, origin.y + at.at.y);
            const ImVec2 end(corner.x + width, corner.y + tall);
            ImGui::GetWindowDrawList()->AddRectFilled(corner, end, pal.card, m.radiusCard);
            ImGui::GetWindowDrawList()->AddRect(corner, end, pal.line, m.radiusCard);
        }
        // The heading's own item ends where its switch and buttons begin, so a click on one is never a click on the other.
        const bool gated = spec.gated || spec.gate != nullptr;
        const float switchX = c.stacked ? width - tall : c.controlX;
        const float selectX = !gated ? width - m.valueAction : (c.stacked ? switchX : c.actionsX) - m.grid - m.valueAction;
        const float itemEnd = gated && !c.stacked    ? c.labelEnd
                              : !spec.select.empty() ? selectX - m.grid
                              : gated                ? switchX - m.grid
                                                     : width;
        const float inner = spec.strong && itemEnd > 180.0f ? 9.0f : 3.0f; // a card keeps its arrow off its edge, where there is room
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(inner, (tall - ImGui::GetFontSize()) * 0.5f));
        const float textX = indent + inner + ImGui::GetFontSize() + (spec.strong ? 6.0f : 3.0f);
        const std::string count = spec.count > 0 ? std::to_string(spec.count) : std::string{};
        std::string title;
        float titleW = 0.0f;
        {
            std::optional<StrongScope> strong;
            if (spec.strong) {
                strong.emplace();
            }
            title = ellipsize(spec.title, std::max(1.0f, itemEnd - textX), textWidth);
            titleW = textWidth(title);
            ImGui::SetCursorPos(at.at);
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, pal.hover);
            ImGui::PushStyleColor(ImGuiCol_HeaderActive, pal.active);
            ImGui::PushStyleColor(ImGuiCol_Header, 0);
            ImGui::PushStyleColor(ImGuiCol_Text, 0); // its arrow and its words are drawn below, as the cards draw theirs
            ImGui::SetNextItemOpen(spec.open, ImGuiCond_Always);
            ImGui::PushClipRect(ImVec2(origin.x + at.at.x, origin.y + at.at.y - 1.0f),
                                ImVec2(origin.x + at.left + itemEnd, origin.y + at.at.y + tall + 1.0f), true);
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, false);
            // SpanAvailWidth takes the window's width: the item itself ends at itemEnd too, not only what is seen of it.
            ImGuiWindow* window = ImGui::GetCurrentWindow();
            const float workEnd = window->WorkRect.Max.x;
            window->WorkRect.Max.x = std::min(workEnd, origin.x + at.left + itemEnd);
            (void)ImGui::TreeNodeEx((title + "###heading").c_str(),
                                    ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_FramePadding);
            window->WorkRect.Max.x = workEnd;
            ImGui::PopItemFlag();
            out.toggled = ImGui::IsItemToggledOpen();
            ImGui::PopStyleColor(4);
            const float midY = origin.y + at.at.y + tall * 0.5f;
            markAt(ImGui::GetWindowDrawList(), ImVec2(origin.x + at.left + indent + inner + ImGui::GetFontSize() * 0.5f, midY),
                   spec.open ? icon::kChevronDown : icon::kChevronRight, ImGui::GetColorU32(pal.textMuted), 14.0f);
            textAt(ImGui::GetWindowDrawList(), origin.x + at.left + textX, midY, title, ImGui::GetColorU32(pal.text));
            ImGui::PopClipRect();
        }
        ImGui::PopStyleVar();
        if (title != spec.title && ImGui::IsItemHovered()) {
            ui::tooltip("%s", spec.title.c_str());
        }
        if (!count.empty() && textX + titleW + m.itemSpacingX + textWidth(count) <= itemEnd) {
            textAt(ImGui::GetWindowDrawList(), origin.x + at.left + textX + titleW + m.itemSpacingX, origin.y + at.at.y + tall * 0.5f, count,
                   ImGui::GetColorU32(pal.textMuted));
        }
        if (!spec.select.empty()) {
            ImGui::SetCursorPos(ImVec2(at.left + selectX, at.at.y + std::round((tall - m.valueAction) * 0.5f)));
            out.selected = iconButton("select", icon::kSelect, spec.select.c_str(), session::Gate::ok(), pal.textMuted);
        }
        float bottom = at.at.y + headingPitch(spec.strong, spec.open);
        if (spec.gate != nullptr) {
            RowFacts gate = *spec.gate;
            gate.label = spec.title; // "Set Bloom" in the history, not "Set Enabled"
            const RowView view = rowView(gate);
            if (env.gesture != nullptr && env.gesture->path() == gate.path) {
                env.gesture->poll(env.now);
            }
            ImGui::SetCursorPos(ImVec2(at.left + switchX, at.at.y));
            valueControl(gate, view, env, tall, out.gate);
            if (ImGui::IsItemHovered()) {
                ui::tooltip("%s\n%s", gate.base.empty() || gate.base[0] < 0.5f ? "Off" : "On", gate.path.c_str());
            }
            rowContextMenu(gate, env, out.gate);
            if (!c.stacked) { // in a narrow panel the title has their room; the switch's menu has both
                rowButtons(gate, view, env, ImVec2(at.left + c.actionsX, at.at.y), out.gate);
            }
            applyReset(gate, view, env, out.gate);
            linesUnder(gate, view, env, at.left + textX, bottom);
            bottom = ImGui::GetCursorPosY();
        }
        ImGui::SetCursorPos(ImVec2(at.at.x, bottom));
    }
    ImGui::PopID();
    return out;
}

} // namespace avgen::ui::kit
