#include "ui/draft/draft_controls.hpp"

#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>

namespace avgen::ui::draft {

namespace tool = session::tool;

// ---- drawing ------------------------------------------------------------------------------------------------------

ImVec2 DraftControls::drawToolbar(ImVec2 at, bool words) {
    const SwitchFacts facts = model_.switchFacts();
    const SwitchView sv = switchView(facts);
    if (sv.state == SwitchState::Absent) {
        return at;
    }
    const bool disabled = sv.state == SwitchState::Disabled;
    const bool draft = model_.report().draft;
    kit::Over over(at);
    // Full | Draft. A disabled switch can still go back to Full (Full is always accepted), so only Draft is greyed.
    if (kit::button("Full", {.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::View, .tooltip = "The final picture, as a render draws it", .on = !draft}) &&
        draft) {
        model_.setMode(false);
    }
    ImGui::SameLine(0.0f, 2.0f);
    const session::Gate draftGate = disabled ? session::Gate{session::GateState::Disabled, sv.reason, {}} : session::Gate::ok();
    if (kit::button("Draft", {.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::View, .tooltip = "Heavy features are reduced or drawn simply, so the viewport stays smooth", .on = draft}, draftGate) &&
        !draft) {
        model_.setMode(true);
    }
    const session::Gate gate = captureGate(model_.captureFacts());
    if (gate.visible()) {
        ImGui::SameLine(0.0f, 2.0f);
        if (kit::button("Render this view", renderLook(words), gate)) {
            model_.renderThisView();
        }
    }
    return ImVec2(over.end().x, at.y);
}

kit::ButtonLook DraftControls::renderLook(bool words) {
    return {.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::View, .icon = kit::icon::kRender,
            .tooltip = "Render this view: the finished picture from here, shown until you move and kept in Results", .wordless = !words};
}

float DraftControls::renderWords() {
    return kit::buttonSize("Render this view", renderLook(true)).x - kit::buttonSize("Render this view", renderLook(false)).x;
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
                    ui::tooltip("%s", tip.c_str());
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
        if (kit::button("Cancel")) {
            model_.cancelCapture();
        }
        onControl = true;
    }
    if (model_.particles().showing() && !model_.capture().still()) {
        ImGui::SetCursorScreenPos(ImVec2(image.x + 8.0f, ImGui::GetCursorScreenPos().y + 2.0f));
        const bool playing = model_.host.playing && model_.host.playing();
        (void)kit::chip("draft-particles", model_.particles().text(playing), p.warning, p.panel, nullptr);
        if (ImGui::IsItemHovered()) {
            ui::tooltip("%s", ParticleSettle::tooltip().c_str());
        }
        onControl = onControl || ImGui::IsItemHovered();
    }
    ImGui::Dummy(ImVec2(0.0f, 0.0f)); // the cursor was moved, and there may have been nothing to say
    drawPopover();
    return onControl || ImGui::IsPopupOpen("draft-overrides");
}

void DraftControls::drawPopover() {
    if (popoverWanted_) {
        ImGui::OpenPopup("draft-overrides");
        popoverWanted_ = false;
    }
    ImGui::SetNextWindowPos(popoverAt_, ImGuiCond_Appearing);
    const kit::MenuLook look;
    if (!ImGui::BeginPopup("draft-overrides")) {
        return;
    }
    constexpr float kLabels = 150.0f;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7.0f, (kit::metrics().fieldHeight - kit::metrics().fontUi) * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(kit::metrics().itemSpacingX, kit::metrics().itemSpacingY));
    kit::strong("Draft view");
    for (const Declared& d : model_.report().declared) {
        const std::string current = model_.report().treatmentOf(d.feature);
        kit::label(d.label);
        ImGui::SameLine(kLabels);
        std::vector<std::string> names;
        for (const std::string& t : d.supported) {
            std::string name = treatmentWord(t);
            name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
            names.push_back(name + (t == d.defaultTreatment ? " (usual)" : ""));
        }
        std::vector<kit::Segment> segments;
        int on = -1;
        for (std::size_t i = 0; i < names.size(); ++i) {
            segments.push_back({.label = names[i].c_str()});
            on = d.supported[i] == current ? static_cast<int>(i) : on;
        }
        if (const int hit = kit::segmented(d.feature.c_str(), segments.data(), static_cast<int>(segments.size()), on); hit >= 0 && hit != on) {
            model_.setOverride(d.feature, d.supported[static_cast<std::size_t>(hit)]);
        }
    }
    kit::label("When stopped");
    ImGui::SameLine(kLabels);
    const kit::Segment clocks[2] = {{.label = "Still", .tooltip = "Nothing moves while it is stopped"},
                                    {.label = "Moving", .tooltip = "Clouds, water and fire go on moving while it is stopped"}};
    const int clock = model_.report().clock == "ambient" ? 1 : 0;
    if (const int hit = kit::segmented("clock", clocks, 2, clock); hit >= 0 && hit != clock) {
        model_.setClock(hit == 1 ? "ambient" : "frozen");
    }
    kit::gap(kit::Gap::Group);
    if (kit::button("Use the project's own")) {
        model_.resetOverrides();
    }
    ImGui::PopStyleVar(2);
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
            dl->AddText(ImVec2(image.x + 12.0f, image.y + image.height - 24.0f), p.textMuted, "Loading the picture...");
        }
    }
    // The chip: FULL · offline path · 14 s ago, with Dismiss and Results.
    const auto age = std::chrono::duration_cast<std::chrono::seconds>(model_.now() - still->finished);
    ImGui::SetCursorScreenPos(ImVec2(image.x + 8.0f, image.y + image.height - 32.0f));
    (void)kit::chip("still-chip", stillChipText(age), p.success, p.panel,
                    "The finished offline frame for exactly this camera and moment. It goes when you move.");
    ImGui::SameLine();
    bool onActions = ImGui::IsItemHovered();
    if (kit::button("Dismiss")) {
        model_.capture().dismiss();
    }
    onActions = onActions || ImGui::IsItemHovered();
    ImGui::SameLine();
    if (kit::button("Open in Results") && model_.host.openResults) {
        model_.host.openResults();
    }
    onActions = onActions || ImGui::IsItemHovered();
    return onActions;
}

} // namespace avgen::ui::draft
