#include "ui/workspace/transport_strip.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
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

// One of the strip's marks; true when it was pressed.
bool mark(const char* id, const char* glyph, const char* tip, const session::Gate& gate = session::Gate::ok(), bool lit = false) {
    const float side = kit::metrics().pageButton;
    return kit::iconButton(id, glyph, tip, gate, lit ? palette().accent : palette().text, ImVec2(side, side));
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
    const float h = kit::metrics().pageButton;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kit::metrics().framePadX, (h - kit::metrics().fontUi) * 0.5f));
    ImGui::SetCursorPosY(std::max(0.0f, (ImGui::GetWindowHeight() - h) * 0.5f));

    if (facts.playing) {
        if (mark("##pause", kit::icon::kPause, "Pause (Space)", session::Gate::ok(), true) && host.pause) {
            host.pause();
        }
    } else if (mark("##play", kit::icon::kPlay, "Play (Space)") && host.play) {
        host.play();
    }
    ImGui::SameLine(0.0f, 2.0f);
    if (mark("##stop", kit::icon::kStop, "Stop and go back to the start") && host.stop) {
        host.stop();
    }
    ImGui::SameLine(0.0f, 2.0f);
    if (mark("##back", kit::icon::kStepBack, "Back one frame", seekGate)) {
        seek(edit::stepTarget(facts.position, -1, facts.fps, facts.duration));
    }
    ImGui::SameLine(0.0f, 2.0f);
    if (mark("##forward", kit::icon::kStepForward, "Forward one frame", seekGate)) {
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
    const float rateWide = kit::comboWidth({"0.25x"});
    const float rightWidth = 14.0f + h + 6.0f + rateWide + 10.0f + 20.0f + 86.0f;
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
        list->AddRectFilled(ImVec2(lo.x, midY - 2.0f), ImVec2(lo.x + barWidth, midY + 2.0f), p.track, 2.0f);
        const double at = scrubbing_ ? scrubSeconds_ : facts.position;
        const float x = lo.x + static_cast<float>(edit::scrubFraction(at, facts.duration)) * barWidth;
        list->AddRectFilled(ImVec2(lo.x, midY - 2.0f), ImVec2(x, midY + 2.0f), p.accent, 2.0f);
        list->AddCircleFilled(ImVec2(x, midY), 6.0f, p.playhead);
    }
    ImGui::SameLine(0.0f, 14.0f);
    if (mark("##loop", kit::icon::kLoop, facts.loop ? "Playing the piece over and over" : "Play the piece over and over", session::Gate::ok(), facts.loop) &&
        host.setLoop) {
        host.setLoop(!facts.loop);
    }
    ImGui::SameLine(0.0f, 6.0f);
    ImGui::SetNextItemWidth(rateWide);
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
    const Palette& p = palette();
    const ImVec2 sound = ImGui::GetCursorScreenPos();
    kit::markAt(ImGui::GetWindowDrawList(), ImVec2(sound.x + 8.0f, sound.y + h * 0.5f), volume > 0.0f ? kit::icon::kSound : kit::icon::kSoundOff, p.textMuted);
    ImGui::SetCursorScreenPos(ImVec2(sound.x + 20.0f, sound.y));
    const ImVec2 line = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(line.x, line.y + h * 0.5f - 2.0f), ImVec2(line.x + 86.0f, line.y + h * 0.5f + 2.0f), p.track, 2.0f);
    for (const ImGuiCol c : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_Border}) {
        ImGui::PushStyleColor(c, 0);
    }
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, p.accent);
    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, p.accent);
    ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kit::metrics().framePadX, (h - kit::metrics().fontUi) * 0.5f));
    ImGui::SetNextItemWidth(86.0f);
    if (ImGui::SliderFloat("##volume", &volume, 0.0f, 1.0f, "") && host.setVolume) {
        host.setVolume(volume);
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(6);
    if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
        ui::tooltip("Volume %.0f%%", static_cast<double>(volume) * 100.0);
    }
    ImGui::PopStyleVar();
}

} // namespace avgen::ui::workspace
