#include "ui/kit/layout.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ui::kit {

void gap(Gap g) {
    const Metrics& m = metrics();
    const float want = g == Gap::Section ? m.gapSection : m.gapGroup;
    // The cursor is already one item spacing below the last item: the gap is the rest. A Dummy adds its own spacing
    // after it, so it is used only when the rest is at least that; a smaller gap moves the cursor (up, never past
    // anything drawn, so it never extends the window).
    const float spacing = ImGui::GetStyle().ItemSpacing.y;
    const float dummy = want - 2.0f * spacing;
    if (dummy >= 0.0f) {
        ImGui::Dummy(ImVec2(0.0f, dummy));
    } else {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (want - spacing));
    }
}

void row() { ImGui::AlignTextToFramePadding(); }

void label(std::string_view text) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

void muted(std::string_view text, bool wrap) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    if (wrap) {
        ImGui::PushTextWrapPos(0.0f);
    }
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    if (wrap) {
        ImGui::PopTextWrapPos();
    }
    ImGui::PopStyleColor();
}

void caption(std::string_view text, bool wrap) {
    ImGui::PushFont(uiFont(), metrics().fontCaption);
    muted(text, wrap);
    ImGui::PopFont();
}

void strong(std::string_view text) {
    StrongScope s;
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

void title(std::string_view text) {
    ImGui::PushFont(strongFont(), metrics().fontTitle);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopFont();
}

namespace {

// The last form row's geometry, for formNext and flow (one UI thread; rows are laid out one after another).
float g_readings = 0.0f; // readingStrength

struct LastRow {
    bool stacked = false;
    float left = 0.0f;     // window-relative x of the row's left edge
    float controlX = 0.0f; // from `left`
    ImGuiID window = 0;
};
LastRow g_lastRow;

float measure(std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; }

// The next item on this line, at window-relative `x` (ImGui::SameLine counts from the group's left edge when in a group).
void sameLineAt(float x) {
    const ImGuiWindowTempData& dc = ImGui::GetCurrentWindow()->DC;
    ImGui::SameLine(x - dc.GroupOffset.x - dc.ColumnsOffset.x);
}

// Lays out one row's label (right-aligned in the column when `rightAlign`) and leaves the cursor at the control.
bool layoutRow(std::string_view text, float controlWidth, float column, float minControl, bool rightAlign, bool isMuted) {
    const Metrics& m = metrics();
    column = column < 0.0f ? m.formLabelColumn : column;
    minControl = minControl < 0.0f ? m.formMinControl : minControl;
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float left = ImGui::GetCursorPosX();
    const float avail = ImGui::GetContentRegionAvail().x;
    const float natural = measure(text);
    const FormRowLayout l = formRowLayout(avail, column, natural, controlWidth, minControl, spacing);
    const std::string shown = l.labelClipped ? ellipsize(text, l.labelWidth, measure) : std::string(text);
    if (rightAlign && !l.stacked) {
        ImGui::SetCursorPosX(left + std::max(0.0f, column - measure(shown)));
    }
    if (!text.empty()) {
        const ReadingScope reading;
        ImGui::AlignTextToFramePadding();
        if (isMuted) {
            ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
        }
        ImGui::TextUnformatted(shown.c_str());
        if (isMuted) {
            ImGui::PopStyleColor();
        }
        if (l.labelClipped && ImGui::IsItemHovered()) {
            ui::tooltip("%.*s", static_cast<int>(text.size()), text.data());
        }
    }
    if (l.stacked) {
        if (!text.empty()) {
            ImGui::SetCursorPosX(left); // the control on the next line, at the row's left
        }
    } else if (text.empty()) {
        ImGui::SetCursorPosX(left + l.controlX); // nothing was drawn to be on the same line as
    } else {
        sameLineAt(left + l.controlX);
    }
    ImGui::SetNextItemWidth(l.controlWidth);
    g_lastRow = LastRow{l.stacked, left, l.controlX, ImGui::GetCurrentWindow()->ID};
    return l.stacked;
}

} // namespace

ReadingScope::ReadingScope() : kept_(ImGui::GetStyle().Alpha) {
    if (g_readings > 0.0f) {
        ImGui::GetStyle().Alpha = g_readings;
    }
}
ReadingScope::~ReadingScope() { ImGui::GetStyle().Alpha = kept_; }

float readingStrength(float alpha) { return std::exchange(g_readings, alpha); }

void formLabel(std::string_view text, float column, float controlWidth) {
    (void)layoutRow(text, controlWidth, column, -1.0f, true, false);
}

void formIndent(float column) {
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + column + ImGui::GetStyle().ItemSpacing.x);
}

bool formRow(std::string_view text, float controlWidth, float column, float minControl) {
    return layoutRow(text, controlWidth, column, minControl, false, true);
}

void formNext(float controlWidth) {
    const bool same = g_lastRow.window == ImGui::GetCurrentWindow()->ID;
    const float x = same ? g_lastRow.left + (g_lastRow.stacked ? 0.0f : g_lastRow.controlX) : ImGui::GetCursorPosX();
    ImGui::SetCursorPosX(x);
    const float room = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    ImGui::SetNextItemWidth(controlWidth < 0.0f ? room : std::min(controlWidth, room));
}

void flow(float width) {
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    if (fitsOnLine(ImGui::GetItemRectMax().x, spacing, width, w->WorkRect.Max.x)) {
        ImGui::SameLine();
        return;
    }
    if (g_lastRow.window == w->ID && ImGui::GetItemRectMin().x >= w->Pos.x - w->Scroll.x + g_lastRow.left + (g_lastRow.stacked ? 0.0f : g_lastRow.controlX) - 1.0f) {
        ImGui::SetCursorPosX(g_lastRow.left + (g_lastRow.stacked ? 0.0f : g_lastRow.controlX));
    }
}

void sameLineRight(float width, float reserve) {
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float x = w->WorkRect.Max.x - width - reserve; // screen
    if (ImGui::GetItemRectMax().x + spacing <= x + 0.5f) {
        sameLineAt(x - w->Pos.x + w->Scroll.x);
    }
}

float buttonWidth(const char* label) {
    return ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.0f;
}

float fit(float want, float minimum) {
    return std::max(minimum, std::min(want, ImGui::GetContentRegionAvail().x));
}

void fitText(std::string_view text, ImU32 colour) {
    const ReadingScope reading;
    const float room = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const std::string shown = ellipsize(text, room, measure);
    if (colour != 0) {
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
    }
    ImGui::TextUnformatted(shown.c_str());
    if (colour != 0) {
        ImGui::PopStyleColor();
    }
    if (shown.size() != text.size() && ImGui::IsItemHovered()) {
        ui::tooltip("%.*s", static_cast<int>(text.size()), text.data());
    }
}

namespace {

float dialogButtonWidth(const char* label) {
    const Metrics& m = metrics();
    return std::max(m.dialogButtonMinWidth, ImGui::CalcTextSize(label, nullptr, true).x + 2.0f * m.dialogButtonPadX);
}

bool drawButton(const char* label, float width, ButtonRole role, const session::Gate& gate) {
    const ButtonKind kind = role == ButtonRole::Primary       ? ButtonKind::Primary
                            : role == ButtonRole::Destructive ? ButtonKind::Danger
                                                              : ButtonKind::Normal;
    return button(label, {.kind = kind, .size = ButtonSize::Page, .width = width}, gate);
}

// Whether the keys belong to this dialog: it (or a child of it) is focused, no popup is open above it, and no
// multi-line field is being typed in (Return is a new line there).
bool dialogHasKeys() {
    // NoPopupHierarchy: a dialog opened from this one (Settings over New Project, ADR-2661) is focused instead, and
    // its Escape is its own. Without it the popup counted as this dialog's child, so one Escape cancelled both
    // (ADR-2697).
    if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows | ImGuiFocusedFlags_NoPopupHierarchy)) {
        return false;
    }
    const ImGuiContext& g = *GImGui;
    if (g.ActiveId != 0 && g.InputTextState.ID == g.ActiveId &&
        (g.InputTextState.Flags & ImGuiInputTextFlags_Multiline) != 0) {
        return false;
    }
    return true;
}

} // namespace

bool dialogButton(const char* label, bool primary, const session::Gate& gate) {
    return drawButton(label, dialogButtonWidth(label), primary ? ButtonRole::Primary : ButtonRole::Secondary, gate);
}

int dialogFooter(std::span<const DialogButton> buttons) {
    const Metrics& m = metrics();
    gap(Gap::Section);
    std::vector<ButtonRole> roles;
    std::vector<float> natural;
    for (const DialogButton& b : buttons) {
        roles.push_back(b.role);
        natural.push_back(dialogButtonWidth(b.label));
    }
    const float left = ImGui::GetCursorPosX();
    const float available = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
    const FooterPlacement place = footerLayout(roles, natural, available, m.itemSpacingX, m.dialogButtonMinWidth);
    const float y = ImGui::GetCursorPosY();
    int pressed = -1;
    for (const std::size_t i : footerOrder(roles)) {
        const DialogButton& b = buttons[i];
        if (!b.gate.visible()) {
            continue;
        }
        ImGui::SetCursorPos(ImVec2(left + place.x[i], y));
        ImGui::PushID(static_cast<int>(i));
        if (drawButton(b.label, place.width[i], b.role, b.gate)) {
            pressed = static_cast<int>(i);
        }
        ImGui::PopID();
    }
    // The close mark, in the corner of the title's line: it does what Cancel does.
    for (std::size_t i = 0; i < buttons.size() && pressed < 0; ++i) {
        if ((buttons[i].role != ButtonRole::Cancel && !buttons[i].dismisses) || !buttons[i].gate.visible()) {
            continue;
        }
        const ImGuiWindow* w = ImGui::GetCurrentWindow();
        const ImVec2 after = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(ImVec2(w->InnerRect.Max.x - m.dialogPadX - m.valueAction + 4.0f, w->InnerRect.Min.y + m.dialogPadY - 2.0f));
        if (iconButton("##dialog-close", icon::kClose, "Close", buttons[i].gate, palette().textMuted)) {
            pressed = static_cast<int>(i);
        }
        ImGui::SetCursorScreenPos(ImVec2(after.x, after.y - ImGui::GetStyle().ItemSpacing.y));
        ImGui::Dummy(ImVec2(0.0f, 0.0f)); // back where the buttons ended
        break;
    }
    if (pressed < 0 && dialogHasKeys()) {
        const bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
        const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        for (std::size_t i = 0; i < buttons.size(); ++i) {
            const DialogButton& b = buttons[i];
            if (!b.gate.enabled()) {
                continue;
            }
            if ((enter && b.role == ButtonRole::Primary) || (escape && (b.role == ButtonRole::Cancel || b.dismisses))) {
                pressed = static_cast<int>(i);
                break;
            }
        }
    }
    return pressed;
}

void pushDialogLook(float width) {
    const Metrics& m = metrics();
    const Palette& p = palette();
    const ImVec2 screen = ImGui::GetMainViewport()->WorkSize;
    const ImVec2 most(std::max(1.0f, screen.x - 24.0f), std::max(1.0f, screen.y - 24.0f));
    if (width > 0.0f) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(width, most.x), 0.0f), ImVec2(std::min(width, most.x), most.y));
    } else {
        ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), most);
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.dialogPadX, m.dialogPadY));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(m.itemSpacingX, m.gapGroup));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, m.radiusDialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, m.radiusDialog);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, p.dialog);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, p.dialog);
}

void popDialogLook() {
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(4);
}

void dialogTitle(std::string_view text) {
    const Metrics& m = metrics();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(120.0f, ImGui::GetContentRegionAvail().x - m.valueAction - m.gapGroup));
    title(text);
    ImGui::PopTextWrapPos();
    // The close mark's room, when the words are all there is.
    ImGui::SameLine(0.0f, m.gapGroup);
    ImGui::Dummy(ImVec2(m.valueAction, 1.0f));
    ImGui::Dummy(ImVec2(0.0f, 1.0f));
}

bool beginDialog(ModalPolicy* policy, const char* policyId, const char* id, bool wanted, float width, std::string_view words) {
    if (wanted && !ImGui::IsPopupOpen(id)) {
        if (policy != nullptr && !policy->request(policyId)) {
            return false; // another modal owns the app; the dialog waits
        }
        ImGui::OpenPopup(id);
    }
    pushDialogLook(width);
    const bool open = ImGui::BeginPopupModal(id, nullptr, kDialogFlags);
    popDialogLook();
    if (open) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(metrics().itemSpacingX, metrics().gapGroup));
        const std::string_view own(id);
        dialogTitle(words.empty() ? own.substr(0, own.find("##")) : words);
    }
    return open;
}

namespace {

struct DialogCard {
    ImVec2 at;
    float width = 0.0f;
    float workMax = 0.0f;
    float contentMax = 0.0f;

    bool any = false;
    ImDrawListSplitter split;
};
DialogCard g_dialogCard; // one at a time, as dialogs are

constexpr float kAnswerMark = 28.0f; // from an answer's mark to its words

// The region's right edge, for what is drawn in a card.
void insideTo(float right) {
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    w->WorkRect.Max.x = right;
    w->ContentRegionRect.Max.x = right;
}

} // namespace

void beginDialogCard() {
    const Metrics& m = metrics();
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    DialogCard& c = g_dialogCard;
    c.at = ImGui::GetCursorScreenPos();
    c.width = std::max(2.0f * m.cardPad + 1.0f, ImGui::GetContentRegionAvail().x);
    c.workMax = w->WorkRect.Max.x;
    c.contentMax = w->ContentRegionRect.Max.x;

    c.any = false;
    c.split.Split(w->DrawList, 2);
    c.split.SetCurrentChannel(w->DrawList, 1);
    insideTo(c.at.x + c.width - m.cardPad);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(9.0f, (m.pageButton - m.fontUi) * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, m.radiusButton);
    ImGui::SetCursorScreenPos(ImVec2(c.at.x + m.cardPad, c.at.y + m.cardPad));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    ImGui::BeginGroup();
}

void endDialogCard() {
    const Metrics& m = metrics();
    const Palette& p = palette();
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    DialogCard& c = g_dialogCard;
    ImGui::EndGroup();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    const float bottom = ImGui::GetItemRectMax().y + m.cardPad;
    w->WorkRect.Max.x = c.workMax;
    w->ContentRegionRect.Max.x = c.contentMax;
    const ImVec2 end(c.at.x + c.width, bottom);
    c.split.SetCurrentChannel(w->DrawList, 0);
    w->DrawList->AddRectFilled(c.at, end, p.dialogCard, m.radiusDialogCard);
    w->DrawList->AddRect(c.at, end, p.line, m.radiusDialogCard);
    c.split.Merge(w->DrawList);
    ImGui::SetCursorScreenPos(c.at);
    ImGui::Dummy(ImVec2(c.width, bottom - c.at.y));
}

void beginAnswer(Answer kind, std::string_view text, std::string_view under) {
    const Metrics& m = metrics();
    const Palette& p = palette();
    DialogCard& c = g_dialogCard;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (c.any) {
        const float y = ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y + m.inset;
        dl->AddLine(ImVec2(c.at.x, y), ImVec2(c.at.x + c.width, y), p.line);
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, y + m.inset));
    }
    c.any = true;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const char* mark = kind == Answer::Good ? icon::kSuccess : kind == Answer::Says ? icon::kInfo : icon::kWarning;
    const ImU32 colour = kind == Answer::Good    ? p.success
                         : kind == Answer::Asks  ? p.warning
                         : kind == Answer::Stops ? p.error
                                                 : p.textMuted;
    markAt(dl, ImVec2(at.x + 9.0f, at.y + ImGui::GetTextLineHeight() * 0.5f), mark, colour, 16.0f);
    ImGui::SetCursorScreenPos(ImVec2(at.x + kAnswerMark, at.y));
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopTextWrapPos();
    if (!under.empty()) {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + 4.0f);
        fitText(under, p.textMuted);
    }
}

void endAnswer() { ImGui::EndGroup(); }

void endDialog(ModalPolicy* policy, const char* policyId, bool close) {
    ImGui::PopStyleVar();
    if (policy != nullptr && !close) {
        policy->drawNested(); // a dialog opened from this one: inside its scope, so it is on top and takes input
    }
    if (close) {
        ImGui::CloseCurrentPopup();
        if (policy != nullptr) {
            policy->release(policyId);
        }
    }
    ImGui::EndPopup();
}

} // namespace avgen::ui::kit
