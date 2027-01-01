#include "ui/workspace/transport_strip.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/kit/controls.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

namespace {

void muted(std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopStyleColor();
}

enum class Glyph { Play, Pause, Stop, StepBack, StepForward, Loop };

void drawGlyph(ImDrawList* list, Glyph glyph, ImVec2 c, float r, ImU32 colour) {
    switch (glyph) {
    case Glyph::Play:
        list->AddTriangleFilled(ImVec2(c.x - r * 0.6f, c.y - r), ImVec2(c.x - r * 0.6f, c.y + r), ImVec2(c.x + r, c.y), colour);
        break;
    case Glyph::Pause:
        list->AddRectFilled(ImVec2(c.x - r * 0.8f, c.y - r), ImVec2(c.x - r * 0.15f, c.y + r), colour);
        list->AddRectFilled(ImVec2(c.x + r * 0.15f, c.y - r), ImVec2(c.x + r * 0.8f, c.y + r), colour);
        break;
    case Glyph::Stop:
        list->AddRectFilled(ImVec2(c.x - r * 0.8f, c.y - r * 0.8f), ImVec2(c.x + r * 0.8f, c.y + r * 0.8f), colour);
        break;
    case Glyph::StepBack:
        list->AddRectFilled(ImVec2(c.x - r * 0.9f, c.y - r * 0.9f), ImVec2(c.x - r * 0.55f, c.y + r * 0.9f), colour);
        list->AddTriangleFilled(ImVec2(c.x + r * 0.8f, c.y - r * 0.9f), ImVec2(c.x + r * 0.8f, c.y + r * 0.9f),
                                ImVec2(c.x - r * 0.35f, c.y), colour);
        break;
    case Glyph::StepForward:
        list->AddRectFilled(ImVec2(c.x + r * 0.55f, c.y - r * 0.9f), ImVec2(c.x + r * 0.9f, c.y + r * 0.9f), colour);
        list->AddTriangleFilled(ImVec2(c.x - r * 0.8f, c.y - r * 0.9f), ImVec2(c.x - r * 0.8f, c.y + r * 0.9f),
                                ImVec2(c.x + r * 0.35f, c.y), colour);
        break;
    case Glyph::Loop:
        list->AddRect(ImVec2(c.x - r * 0.9f, c.y - r * 0.6f), ImVec2(c.x + r * 0.9f, c.y + r * 0.6f), colour, r * 0.5f, 0, 1.6f);
        list->AddTriangleFilled(ImVec2(c.x + r * 0.05f, c.y - r * 0.6f - r * 0.45f), ImVec2(c.x + r * 0.05f, c.y - r * 0.6f + r * 0.45f),
                                ImVec2(c.x + r * 0.55f, c.y - r * 0.6f), colour);
        break;
    }
}

// A small button drawn with a glyph; true when clicked.
bool glyphButton(const char* id, Glyph glyph, const char* tip, bool enabled = true, bool lit = false) {
    const float h = ImGui::GetFrameHeight();
    const ImVec2 size(h * 1.2f, h);
    const ImVec2 lo = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!enabled);
    const bool clicked = ImGui::Button((std::string("##") + id).c_str(), size);
    ImGui::EndDisabled();
    const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    if (hovered && tip != nullptr) {
        tooltipUnformatted(tip);
    }
    const Palette& p = palette();
    ImU32 colour = lit ? p.accent : (hovered && enabled ? p.text : p.textMuted);
    if (!enabled) {
        colour = p.textDisabled;
    }
    drawGlyph(ImGui::GetWindowDrawList(), glyph, ImVec2(lo.x + size.x * 0.5f, lo.y + size.y * 0.5f), h * 0.24f, colour);
    return clicked;
}

} // namespace

void TransportStrip::seek(double seconds) { seeks_.want(seconds); }

void TransportStrip::reset() {
    seeks_.clear();
    scrubbing_ = false;
}

void TransportStrip::draw(const TransportHooks& host) {
    if (!store_->session.projectOpen() || !host.transport) {
        muted("Open a project to play it.");
        return;
    }
    // Send the newest wanted position once the last answer is in.
    if (const auto at = seeks_.next(seekCall_.valid() && seekCall_.pending())) {
        seekCall_ = client_->call(tool::sequencer_set_playhead, json{{"seconds", *at}});
    }
    const edit::TransportFacts facts = host.transport();
    const session::Gate seekGate = store_->availability.gate(tool::sequencer_set_playhead);
    const float h = ImGui::GetFrameHeight();
    ImGui::AlignTextToFramePadding();
    ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), (ImGui::GetWindowHeight() - h) * 0.5f));

    if (facts.playing) {
        if (glyphButton("pause", Glyph::Pause, "Pause (Space)", true, true) && host.pause) {
            host.pause();
        }
    } else if (glyphButton("play", Glyph::Play, "Play (Space)") && host.play) {
        host.play();
    }
    ImGui::SameLine(0.0f, 2.0f);
    if (glyphButton("stop", Glyph::Stop, "Stop and go back to the start") && host.stop) {
        host.stop();
    }
    ImGui::SameLine(0.0f, 2.0f);
    if (glyphButton("back", Glyph::StepBack, seekGate.enabled() ? "Back one frame" : seekGate.reason.c_str(), seekGate.enabled())) {
        seek(edit::stepTarget(facts.position, -1, facts.fps, facts.duration));
    }
    ImGui::SameLine(0.0f, 2.0f);
    if (glyphButton("forward", Glyph::StepForward, seekGate.enabled() ? "Forward one frame" : seekGate.reason.c_str(),
                    seekGate.enabled())) {
        seek(edit::stepTarget(facts.position, 1, facts.fps, facts.duration));
    }
    ImGui::SameLine(0.0f, 10.0f);
    {
        kit::MonoScope mono;
        const std::string text = edit::positionText({facts.playing, scrubbing_ ? scrubSeconds_ : facts.position, facts.duration});
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text.c_str());
    }
    ImGui::SameLine(0.0f, 10.0f);

    // Loop, rate and volume sit at the right; the scrub bar takes what is left.
    const float rightWidth = h * 1.2f + 10.0f + 62.0f + 10.0f + 90.0f + 8.0f;
    const float barWidth = std::max(60.0f, ImGui::GetContentRegionAvail().x - rightWidth);
    {
        const ImVec2 lo = ImGui::GetCursorScreenPos();
        ImGui::BeginDisabled(!seekGate.enabled() || facts.duration <= 0.0);
        ImGui::InvisibleButton("##scrub", ImVec2(barWidth, h));
        ImGui::EndDisabled();
        const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
        if (!seekGate.enabled() && hovered) {
            kit::gateTooltip(seekGate);
        } else if (facts.duration <= 0.0 && hovered) {
            tooltipUnformatted("This project has no stated length to scrub.");
        }
        if (ImGui::IsItemActive() && seekGate.enabled() && facts.duration > 0.0) {
            const double fraction = (static_cast<double>(ImGui::GetIO().MousePos.x) - lo.x) / std::max(1.0f, barWidth);
            scrubbing_ = true;
            scrubSeconds_ = edit::scrubSeconds(fraction, facts.duration);
            seek(scrubSeconds_);
        } else {
            scrubbing_ = false;
        }
        const Palette& p = palette();
        ImDrawList* list = ImGui::GetWindowDrawList();
        const float midY = lo.y + h * 0.5f;
        list->AddRectFilled(ImVec2(lo.x, midY - 2.0f), ImVec2(lo.x + barWidth, midY + 2.0f), p.control, 2.0f);
        const double at = scrubbing_ ? scrubSeconds_ : facts.position;
        const float x = lo.x + static_cast<float>(edit::scrubFraction(at, facts.duration)) * barWidth;
        list->AddRectFilled(ImVec2(lo.x, midY - 2.0f), ImVec2(x, midY + 2.0f), p.accentMuted, 2.0f);
        list->AddCircleFilled(ImVec2(x, midY), 5.0f, p.playhead);
    }
    ImGui::SameLine(0.0f, 10.0f);
    if (glyphButton("loop", Glyph::Loop, facts.loop ? "Looping: playing the piece over and over" : "Loop the piece", true,
                    facts.loop) && host.setLoop) {
        host.setLoop(!facts.loop);
    }
    ImGui::SameLine(0.0f, 10.0f);
    ImGui::SetNextItemWidth(62.0f);
    if (kit::beginCombo("##rate", edit::rateLabel(facts.rate).c_str())) {
        for (const double rate : edit::kRates) {
            if (ImGui::Selectable(edit::rateLabel(rate).c_str(), std::abs(rate - facts.rate) < 1e-6) && host.setRate) {
                host.setRate(rate);
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        tooltipUnformatted("Playback speed");
    }
    ImGui::SameLine(0.0f, 10.0f);
    float volume = facts.volume;
    ImGui::SetNextItemWidth(90.0f);
    if (ImGui::SliderFloat("##volume", &volume, 0.0f, 1.0f, "vol %.2f") && host.setVolume) {
        host.setVolume(volume);
    }
    if (ImGui::IsItemHovered()) {
        tooltipUnformatted("Playback volume");
    }
}

} // namespace avgen::ui::workspace
