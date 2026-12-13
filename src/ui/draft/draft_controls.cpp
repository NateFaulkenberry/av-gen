#include "ui/draft/draft_controls.hpp"

#include "ui/kit/icons.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>

#include <algorithm>

namespace avgen::ui::draft {

namespace tool = session::tool;

// ---- drawing ------------------------------------------------------------------------------------------------------

void DraftControls::drawToolbar() {
    const SwitchFacts facts = model_.switchFacts();
    const SwitchView sv = switchView(facts);
    if (sv.state == SwitchState::Absent) {
        return;
    }
    const Palette& p = palette();
    ImGui::SameLine();
    const bool disabled = sv.state == SwitchState::Disabled;
    // Full | Draft. A disabled switch can still go back to Full (Full is always accepted), so only Draft is greyed.
    const std::string draftReason = sv.reason;
    const kit::Segment segments[2] = {
        {"Full", true, true, nullptr, "The final picture, as a render draws it."},
        {"Draft", !disabled, true, draftReason.empty() ? nullptr : draftReason.c_str(),
         "Heavy features are reduced or drawn as stand-ins so the viewport stays responsive. The badge lists what "
         "differs."},
    };
    const int clicked = kit::segmented("draft-switch", segments, 2, model_.report().draft ? 1 : 0);
    if (clicked == 0 && model_.report().draft) {
        model_.setMode(false);
    } else if (clicked == 1 && !model_.report().draft) {
        model_.setMode(true);
    }
    // "Render this view".
    ImGui::SameLine();
    const session::Gate gate = captureGate(model_.captureFacts());
    if (gate.visible()) {
        ImGui::PushStyleColor(ImGuiCol_Button, p.raised);
        ImGui::BeginDisabled(!gate.enabled());
        if (ImGui::SmallButton(fmt::format("{} Render this view", kit::icon::kRender).c_str())) {
            model_.renderThisView();
        }
        ImGui::EndDisabled();
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (!gate.enabled()) {
                kit::gateTooltip(gate);
            } else {
                ImGui::SetTooltip("Renders this camera at this moment through the offline path, and shows the finished "
                                  "frame here until you move. It is also kept in Results.");
            }
        }
    }
}

bool DraftControls::drawBadges(const ui::CanvasRect& image, float top) {
    const Palette& p = palette();
    bool onControl = false;
    ImGui::SetCursorScreenPos(ImVec2(image.x + 8.0f, top));
    // The progress chip replaces the badge's right end while a full frame renders.
    if (model_.report().draft) {
        // One chip per line, as many segments to a line as the viewport is wide: the badge never runs off the picture.
        const std::vector<std::string> segments = badgeSegments(model_.report());
        const float room = std::max(120.0f, image.width - 28.0f);
        std::vector<std::string> lines;
        std::string line;
        for (const std::string& s : segments) {
            const std::string next = line.empty() ? s : line + " \xC2\xB7 " + s;
            if (!line.empty() && ImGui::CalcTextSize(next.c_str()).x > room) {
                lines.push_back(line);
                line = s;
            } else {
                line = next;
            }
        }
        if (!line.empty()) {
            lines.push_back(line);
        }
        popoverAt_ = ImVec2(image.x + 8.0f, ImGui::GetCursorScreenPos().y + ImGui::GetFrameHeight());
        for (std::size_t i = 0; i < lines.size(); ++i) {
            ImGui::SetCursorScreenPos(ImVec2(image.x + 8.0f, top + static_cast<float>(i) * (ImGui::GetFrameHeight() + 2.0f)));
            if (kit::chip(fmt::format("draft-badge-{}", i).c_str(), lines[i], p.draft, p.panel,
                          "What Draft changes, exactly as the engine reports it. Click to change this session's choices.")) {
                popoverWanted_ = true;
            }
            onControl = onControl || ImGui::IsItemHovered();
            if (ImGui::IsItemHovered()) {
                std::string tip;
                for (const Row& row : model_.report().rows) {
                    if (!row.detail.empty()) {
                        tip += (tip.empty() ? "" : "\n") + row.label + ": " + row.detail;
                    }
                }
                if (!tip.empty()) {
                    ImGui::SetTooltip("%s", tip.c_str());
                }
            }
            popoverAt_ = ImVec2(image.x + 8.0f, ImGui::GetItemRectMax().y + 2.0f);
        }
    } else if (const auto text = model_.forcedChip().text()) {
        (void)kit::chip("draft-forced", *text, p.live, p.panel,
                        "Draft was set aside because an audience is watching. The output shows the final picture.");
        onControl = onControl || ImGui::IsItemHovered();
    }
    if (model_.capture().busy()) {
        ImGui::SameLine();
        (void)kit::chip("draft-progress", model_.capture().progressText(), p.processing, p.panel);
        ImGui::SameLine();
        if (ImGui::SmallButton("Cancel")) {
            model_.cancelCapture();
        }
        onControl = true;
    }
    if (model_.particles().showing() && !model_.capture().still()) {
        ImGui::SetCursorScreenPos(ImVec2(image.x + 8.0f, ImGui::GetCursorScreenPos().y + 2.0f));
        const bool playing = model_.host.playing && model_.host.playing();
        (void)kit::chip("draft-particles", model_.particles().text(playing), p.warning, p.panel, nullptr);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", ParticleSettle::tooltip().c_str());
        }
        onControl = onControl || ImGui::IsItemHovered();
    }
    drawPopover();
    return onControl || ImGui::IsPopupOpen("draft-overrides");
}

void DraftControls::drawPopover() {
    if (popoverWanted_) {
        ImGui::OpenPopup("draft-overrides");
        popoverWanted_ = false;
    }
    ImGui::SetNextWindowPos(popoverAt_, ImGuiCond_Appearing);
    if (!ImGui::BeginPopup("draft-overrides")) {
        return;
    }
    const Palette& p = palette();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(p.draft), "Draft view");
    ImGui::TextDisabled("Choices here last for this session. The project's own defaults are edited in Edit.");
    ImGui::Separator();
    for (const Declared& d : model_.report().declared) {
        const std::string current = model_.report().treatmentOf(d.feature);
        ImGui::PushID(d.feature.c_str());
        ImGui::TextUnformatted(d.label.c_str());
        for (const std::string& t : d.supported) {
            ImGui::SameLine();
            const bool on = current == t;
            ImGui::PushStyleColor(ImGuiCol_Button, on ? p.selected : p.panel);
            const std::string label = treatmentWord(t) + (t == d.defaultTreatment ? " (default)" : "");
            if (ImGui::SmallButton(label.c_str()) && !on) {
                model_.setOverride(d.feature, t);
            }
            ImGui::PopStyleColor();
        }
        ImGui::PopID();
    }
    ImGui::Separator();
    ImGui::TextUnformatted("Clock while parked");
    for (const char* c : {"frozen", "ambient"}) {
        ImGui::SameLine();
        const bool on = model_.report().clock == c;
        ImGui::PushStyleColor(ImGuiCol_Button, on ? p.selected : p.panel);
        if (ImGui::SmallButton(c) && !on) {
            model_.setClock(c);
        }
        ImGui::PopStyleColor();
    }
    ImGui::Separator();
    if (ImGui::SmallButton("Reset to project defaults")) {
        model_.resetOverrides();
    }
    ImGui::EndPopup();
}

bool DraftControls::drawStill(const ui::CanvasRect& image) {
    const ViewCapture::Still* still = model_.capture().still();
    if (still == nullptr) {
        return false;
    }
    const Palette& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    kit::ImageCache* cache = model_.host.images ? model_.host.images() : nullptr;
    if (cache != nullptr) {
        const kit::ImageCache::Image img = cache->get(still->file, model_.capture().jobId());
        if (img.ready()) {
            // Letterboxed into the picture: its own aspect inside the canvas image.
            const float aspect = static_cast<float>(img.sourceWidth) / static_cast<float>(std::max(1u, img.sourceHeight));
            float w = image.width;
            float h = w / aspect;
            if (h > image.height) {
                h = image.height;
                w = h * aspect;
            }
            const ImVec2 a(image.x + (image.width - w) * 0.5f, image.y + (image.height - h) * 0.5f);
            dl->AddRectFilled(ImVec2(image.x, image.y), ImVec2(image.x + image.width, image.y + image.height),
                              palette().ground);
            dl->AddImage(static_cast<ImTextureID>(img.texture), a, ImVec2(a.x + w, a.y + h), ImVec2(img.u0, img.v0),
                         ImVec2(img.u1, img.v1));
        } else {
            // Loading from disk: say so rather than flash the Draft frame back.
            dl->AddText(ImVec2(image.x + 12.0f, image.y + image.height - 24.0f), p.textMuted, "loading the full frame...");
        }
    }
    // The chip: FULL · offline path · 14 s ago, with Dismiss and Results.
    const auto age = std::chrono::duration_cast<std::chrono::seconds>(model_.now() - still->finished);
    ImGui::SetCursorScreenPos(ImVec2(image.x + 8.0f, image.y + image.height - 32.0f));
    (void)kit::chip("still-chip", stillChipText(age), p.success, p.panel,
                    "The finished offline frame for exactly this camera and moment. It goes when you move.");
    ImGui::SameLine();
    bool onActions = ImGui::IsItemHovered();
    if (ImGui::SmallButton("Dismiss")) {
        model_.capture().dismiss();
    }
    onActions = onActions || ImGui::IsItemHovered();
    ImGui::SameLine();
    if (ImGui::SmallButton("Open in Results") && model_.host.openResults) {
        model_.host.openResults();
    }
    onActions = onActions || ImGui::IsItemHovered();
    return onActions;
}

} // namespace avgen::ui::draft
