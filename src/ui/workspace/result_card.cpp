#include "ui/workspace/result_card.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/widgets.hpp"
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
    const float cardH = thumbH + lineH * 2.0f + 10.0f;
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
    dl->AddRectFilled(at, ImVec2(at.x + width, at.y + cardH), p.raised, 4.0f);
    dl->AddRect(at, ImVec2(at.x + width, at.y + cardH),
                isA ? p.accent : isB ? p.agent : hovered ? p.borderStrong : p.border, 4.0f, 0,
                isA || isB ? 2.0f : 1.0f);
    // The thumbnail: the output's own PNG, downscaled, letterboxed; its kind's icon until it is ready.
    const ImVec2 t0(at.x + 1.0f, at.y + 1.0f);
    const ImVec2 t1(at.x + width - 1.0f, at.y + thumbH);
    dl->AddRectFilled(t0, t1, p.ground, 4.0f, ImDrawFlags_RoundCornersTop);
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
            dl->AddImage(static_cast<ImTextureID>(img.texture), i0, ImVec2(i0.x + w, i0.y + h), ImVec2(img.u0, img.v0),
                         ImVec2(img.u1, img.v1));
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
        const char* icon = kit::icon::kRender;
        const ImVec2 sz = ImGui::CalcTextSize(icon);
        dl->AddText(ImVec2((t0.x + t1.x - sz.x) * 0.5f, (t0.y + t1.y - sz.y) * 0.5f), p.textDisabled, icon);
    }
    {
        // The viewer's picks, and a result made from an earlier state of the scene.
        const auto badge = [&](const char* text, ImU32 colour, ImVec2 corner, bool rightAligned) {
            const ImVec2 sz = ImGui::CalcTextSize(text);
            const float x = rightAligned ? corner.x - sz.x - 8.0f : corner.x;
            dl->AddRectFilled(ImVec2(x, corner.y), ImVec2(x + sz.x + 8.0f, corner.y + sz.y + 2.0f),
                              withAlpha(p.ground, 0.92f), 3.0f);
            dl->AddText(ImVec2(x + 4.0f, corner.y + 1.0f), colour, text);
        };
        if (isA || isB) {
            badge(isA ? "A" : "B", isA ? p.accent : p.agent, ImVec2(t1.x - 6.0f, t0.y + 6.0f), true);
        }
        // ADR-3448: Final or Preview keeps the bottom corner whatever else the card says; its reason may take a second line.
        float bottom = t1.y - 4.0f;
        if (const std::string label = finalLabel(card, true); !label.empty()) {
            const float room = t1.x - t0.x - 12.0f - 8.0f;
            const ImVec2 sz = ImGui::CalcTextSize(label.c_str(), nullptr, false, room);
            const ImVec2 lo(t0.x + 6.0f, bottom - sz.y - 2.0f);
            const ImVec2 hi(lo.x + sz.x + 8.0f, bottom);
            dl->AddRectFilled(lo, hi, withAlpha(p.ground, 0.92f), 3.0f);
            dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(lo.x + 4.0f, lo.y + 1.0f),
                        card.isFinal.value_or(false) ? p.text : p.draft, label.c_str(), nullptr, room + 1.0f);
            if (env.labelsDrawn != nullptr) {
                (*env.labelsDrawn)[card.job] = {label, lo.x, lo.y, hi.x, hi.y};
            }
            bottom = lo.y - 2.0f;
        }
        if (card.older) {
            badge("older version", p.warning, ImVec2(t0.x + 6.0f, bottom - ImGui::GetTextLineHeight() - 2.0f), false);
        }
    }
    if (card.reference) { // a picture kept for reference, not something the engine rendered
        const char* badge = "Reference";
        const ImVec2 sz = ImGui::CalcTextSize(badge);
        dl->AddRectFilled(ImVec2(t0.x + 6.0f, t0.y + 6.0f), ImVec2(t0.x + 14.0f + sz.x, t0.y + 8.0f + sz.y),
                          withAlpha(p.ground, 0.92f), 3.0f);
        dl->AddText(ImVec2(t0.x + 10.0f, t0.y + 7.0f), p.agent, badge);
    }
    if (card.kind == ResultKind::Clip) {
        const char* badge = "\xe2\x96\xb6 Clip";
        const ImVec2 sz = ImGui::CalcTextSize(badge);
        dl->AddRectFilled(ImVec2(t0.x + 6.0f, t0.y + 6.0f), ImVec2(t0.x + 14.0f + sz.x, t0.y + 8.0f + sz.y),
                          withAlpha(p.ground, 0.92f), 3.0f);
        dl->AddText(ImVec2(t0.x + 10.0f, t0.y + 7.0f), p.text, badge);
    }
    {
        kit::StrongScope strong;
        dl->AddText(ImVec2(at.x + 8.0f, at.y + thumbH + 6.0f), card.present ? p.text : p.textMuted,
                    fitLine(card.title, width - 16.0f).c_str());
    }
    const std::string by = fmt::format("{} \xc2\xb7 {}",
                                       card.reference && !card.source.empty() ? card.source
                                       : card.author.empty()                  ? std::string("Earlier")
                                                                              : card.author,
                                       relativeTime(card.at, std::chrono::system_clock::now()));
    dl->AddText(ImVec2(at.x + 8.0f, at.y + thumbH + 6.0f + lineH), p.textMuted, fitLine(by, width - 16.0f).c_str());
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
                   ? "\nClick to show it in the viewer as A (then click the picture there to note it); Shift-click "
                     "to compare against it as B."
                   : "\nA sequence of frames: its folder is on disk; it does not play in the viewer.";
        ImGui::SetTooltip("%s", tip.c_str());
    }
}

} // namespace avgen::ui::workspace
