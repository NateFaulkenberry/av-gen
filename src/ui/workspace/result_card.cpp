#include "ui/workspace/result_card.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/create_thread_logic.hpp"
#include "ui/workspace/notes_panel.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <chrono>

namespace avgen::ui::workspace {

namespace {

ImU32 withAlpha(ImU32 c, float a) {
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    v.w *= a;
    return ImGui::ColorConvertFloat4ToU32(v);
}

} // namespace

// The longest prefix of `text` (one line) that fits `width`, with an ellipsis when cut.
std::string fitLine(std::string_view text, float width) {
    std::string line(text.substr(0, text.find('\n')));
    if (ImGui::CalcTextSize(line.c_str()).x <= width) {
        return line;
    }
    const float ell = ImGui::CalcTextSize("...").x;
    while (!line.empty() && ImGui::CalcTextSize(line.c_str()).x + ell > width) {
        line.pop_back();
        // Never leave half a UTF-8 sequence.
        while (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xC0) == 0x80) {
            line.pop_back();
        }
        if (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xC0) == 0xC0) {
            line.pop_back();
        }
    }
    return line + "...";
}

void drawResultCard(const ResultCard& card, float width, const ResultCardEnv& env) {
    const Palette& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float thumbH = std::floor(width * 9.0f / 16.0f);
    const float lineH = ImGui::GetTextLineHeightWithSpacing();
    const float cardH = thumbH + 7.0f + lineH * 2.0f; // every card is one size: the picture, its name, and whose and when
    ImGui::InvisibleButton("##card", ImVec2(width, cardH));
    const bool hovered = ImGui::IsItemHovered();
    // C1: a click shows the result in the viewer as A; Shift-click or the menu compares against it as B.
    const bool isA = card.job == env.viewer->a;
    const bool isB = !env.viewer->b.empty() && card.job == env.viewer->b;
    const bool playable = card.kind == ResultKind::Clip && !card.video.empty() && card.present;
    const bool viewable = (card.kind == ResultKind::Still && !card.image.empty() && card.present) || playable;
    if (viewable && ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
        (ImGui::GetIO().KeyShift ? pickB : pickA)(*env.viewer, card.job);
    }
    if (ImGui::BeginPopupContextItem("##cardmenu")) {
        if (ImGui::MenuItem("Show as A", nullptr, false, viewable)) {
            pickA(*env.viewer, card.job);
        }
        if (ImGui::MenuItem("Compare against this (B)", nullptr, false, viewable)) {
            pickB(*env.viewer, card.job);
        }
        ImGui::Separator();
        // This card's own file, not the one shown as A.
        const std::filesystem::path file(card.image.empty() ? card.video : card.image);
        if (ImGui::MenuItem("Reveal in Finder", nullptr, false, !file.empty() && card.present && static_cast<bool>(env.reveal))) {
            env.reveal(file);
        }
        ImGui::EndPopup();
    }
    if (!ImGui::IsItemVisible()) {
        return; // scrolled out of the rail: its room is taken, nothing is read or formatted for it (ADR-3374)
    }
    // The picture: the output's own, in its shape on the dark ground; its kind's mark until it is ready.
    const ImVec2 t0 = at;
    const ImVec2 t1(at.x + width, at.y + thumbH);
    const float round = kit::metrics().radiusCard;
    dl->AddRectFilled(t0, t1, p.ground, round);
    bool drawn = false;
    std::string why;
    // A clip's thumbnail is a frame of the video itself (the cache decodes one a third of the way in); a sequence of frames
    // shows its first.
    const std::string& thumbFile = card.image.empty() ? card.video : card.image;
    // Only a thumbnail that is on screen asks the cache for its picture: a card scrolled out of the rail would otherwise
    // hold a slot every frame and push the visible ones out (a project with more cards than slots flickered).
    const bool onScreen = ImGui::IsRectVisible(t0, t1);
    if (env.images != nullptr && !thumbFile.empty() && card.present && onScreen) {
        const kit::ImageCache::Image img =
            env.images->get(thumbFile, card.image.empty() ? card.at : card.imageHash);
        if (img.ready()) {
            const float boxW = t1.x - t0.x;
            const float boxH = t1.y - t0.y;
            const float aspect = static_cast<float>(img.width) / static_cast<float>(img.height);
            float w = boxW;
            float h = w / aspect;
            if (h > boxH) {
                h = boxH;
                w = h * aspect;
            }
            const ImVec2 i0(t0.x + (boxW - w) * 0.5f, t0.y + (boxH - h) * 0.5f);
            dl->AddImageRounded(static_cast<ImTextureID>(img.texture), i0, ImVec2(i0.x + w, i0.y + h), ImVec2(img.u0, img.v0),
                                ImVec2(img.u1, img.v1), IM_COL32_WHITE, w >= boxW - 1.0f && h >= boxH - 1.0f ? round : 0.0f);
            env.notes->drawMarks(dl, CanvasRect{i0.x, i0.y, w, h, false}, card);
            drawn = true;
        } else {
            why = img.error;
        }
    }
    if (env.thumbsDrawn != nullptr && onScreen) {
        (*env.thumbsDrawn)[card.job] = drawn;
    }
    if (!drawn) {
        kit::markAt(dl, ImVec2((t0.x + t1.x) * 0.5f, (t0.y + t1.y) * 0.5f), kit::icon::kRender, p.textDisabled, 20.0f);
    }
    if (isA || isB || hovered) { // round it, not on it
        const float out = isA || isB ? 3.0f : 1.0f;
        dl->AddRect(ImVec2(t0.x - out, t0.y - out), ImVec2(t1.x + out, t1.y + out), isA ? p.accent : isB ? p.agent : p.borderStrong, round + out,
                    isA || isB ? 2.0f : 1.0f);
    }
    const float plateH = ImGui::GetTextLineHeight() + 6.0f;
    const auto plate = [&](ImVec2 corner, std::string_view text, ImU32 colour, const char* mark = nullptr) {
        const float lead = mark != nullptr ? 17.0f : 0.0f;
        const std::string shown = fitLine(text, std::max(1.0f, t1.x - corner.x - 6.0f - 14.0f - lead));
        const ImVec2 end(corner.x + lead + ImGui::CalcTextSize(shown.c_str()).x + 14.0f, corner.y + plateH);
        dl->AddRectFilled(corner, end, withAlpha(p.ground, 0.92f), 3.0f);
        if (mark != nullptr) {
            kit::markAt(dl, ImVec2(corner.x + 13.0f, corner.y + plateH * 0.5f), mark, colour, 12.0f);
        }
        kit::textAt(dl, corner.x + 7.0f + lead, corner.y + plateH * 0.5f, shown, colour);
        return end;
    };
    const ImU32 badge = isA ? p.primary : p.agentFill;
    {
        const OverPicture dark; // what is said on the picture is on dark, in both themes: `p` is the dark palette from here
        if (isA || isB) {
            const ImVec2 b0(t1.x - 6.0f - plateH, t0.y + 6.0f);
            dl->AddRectFilled(b0, ImVec2(b0.x + plateH, b0.y + plateH), badge, 3.0f);
            const kit::StrongScope strong;
            const char* letter = isA ? "A" : "B";
            kit::textAt(dl, b0.x + (plateH - ImGui::CalcTextSize(letter).x) * 0.5f, b0.y + plateH * 0.5f, letter, p.onPrimary);
        }
        // Final or Preview keeps the bottom corner whatever else the card says.
        float bottom = t1.y - 6.0f;
        if (const std::string label = finalLabel(card, true); !label.empty()) {
            // Its reason may take a second line: it is never cut off.
            const float room = (t1.x - t0.x) - 12.0f - 14.0f;
            const ImVec2 sz = ImGui::CalcTextSize(label.c_str(), nullptr, false, room);
            const ImVec2 lo(t0.x + 6.0f, bottom - sz.y - 6.0f);
            const ImVec2 hi(lo.x + sz.x + 14.0f, bottom);
            dl->AddRectFilled(lo, hi, withAlpha(p.ground, 0.92f), 3.0f);
            dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(lo.x + 7.0f, lo.y + 3.0f), card.isFinal.value_or(false) ? p.text : p.warning,
                        label.c_str(), nullptr, room + 1.0f);
            if (env.labelsDrawn != nullptr) {
                (*env.labelsDrawn)[card.job] = {label, lo.x, lo.y, hi.x, hi.y};
            }
            bottom = lo.y - 3.0f;
        }
        if (card.older) {
            (void)plate(ImVec2(t0.x + 6.0f, bottom - plateH), "Older version", p.warning);
        }
        if (card.reference) { // a picture kept for reference, not something the engine rendered
            (void)plate(ImVec2(t0.x + 6.0f, t0.y + 6.0f), "Reference", p.text);
        } else if (card.kind == ResultKind::Clip) {
            (void)plate(ImVec2(t0.x + 6.0f, t0.y + 6.0f), "Clip", p.text, kit::icon::kPlay);
        }
    }
    const float nameY = t1.y + 7.0f;
    dl->AddText(ImVec2(at.x, nameY), card.present ? p.text : p.textMuted, fitLine(card.title, width).c_str());
    const std::string by = fmt::format("{}, {}",
                                       card.reference && !card.source.empty() ? card.source
                                       : card.author.empty()                  ? std::string("Earlier")
                                                                              : card.author,
                                       relativeTime(card.at, std::chrono::system_clock::now()));
    dl->AddText(ImVec2(at.x, nameY + lineH), p.textMuted, fitLine(by, width).c_str());
    if (hovered) {
        std::string tip = card.image.empty() ? card.video : card.image;
        if (!card.present) {
            tip += "\nThe file is no longer on disk.";
        } else if (!why.empty()) {
            tip += "\n" + why;
        } else if (card.small) {
            tip = card.title + "\nA small copy. The original was removed by the clean-up.";
        }
        if (card.reference && !card.sourceUrl.empty()) {
            tip += "\nFrom " + card.sourceUrl;
        }
        if (const std::string label = finalLabel(card); !label.empty()) {
            tip += "\n" + label;
        }
        tip += card.current ? "\nMade from the scene as it is now." : "\nMade from an earlier state of the scene.";
        tip += (card.kind == ResultKind::Still && card.present) || playable
                   ? "\nClick shows it as A, Shift-click compares it as B."
                   : "\nA sequence of frames: its folder is on disk; it does not play in the viewer.";
        ui::tooltip("%s", tip.c_str());
    }
}

} // namespace avgen::ui::workspace
