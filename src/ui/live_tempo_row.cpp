#include "ui/live_tempo_row.hpp"

#include "app/control_hub.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/controls.hpp"

#include <imgui.h>

namespace avgen::ui {

namespace {
TransportBar::FieldRect lastItem() {
    return {ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y};
}
} // namespace

void drawLiveTempo(app::Engine& engine, LiveTempoRects* rects, LiveTempoLook look) {
    const bool card = look == LiveTempoLook::Card;
    const bool live = engine.liveTempo();
    const bool clock = engine.clockDrivesLiveTempo();
    LiveTempoRects drawn;
    ImGui::PushID("live-tempo");
    if (card) {
        kit::fieldRow("Tempo", 92.0f);
    } else {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Tempo");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(92.0f);
    }
    ImGui::BeginDisabled(!live || clock);
    auto bpm = static_cast<float>(engine.tempo().bpm);
    if (ImGui::DragFloat("##bpm", &bpm, 0.1f, static_cast<float>(audio::kMinPlausibleBpm),
                         static_cast<float>(audio::kMaxPlausibleBpm), "%.1f bpm")) {
        engine.setTempoOverride(static_cast<double>(bpm));
    }
    drawn.tempo = lastItem();
    ImGui::SameLine();
    kit::button("Tap");
    drawn.tap = lastItem();
    if (ImGui::IsItemActivated()) { // on the way down: the moment is the tap
        engine.tapTempo();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!live);
    kit::button("Beat 1 now");
    drawn.beatOne = lastItem();
    if (ImGui::IsItemActivated()) {
        engine.beatOneNow();
    }
    ImGui::EndDisabled();
    if (live && !card) {
        ImGui::TextDisabled("%s", clock ? "from MIDI clock" : "from transport");
    }
    ImGui::PopID();
    if (rects != nullptr) {
        *rects = drawn;
    }
}

void drawTempoSource(app::Engine& engine, std::uint64_t clockMessages, TempoSourceRects* rects) {
    TempoSourceRects drawn;
    const auto messages = static_cast<unsigned long long>(clockMessages);
    if (engine.liveTempo()) { // ADR-3359: live there is nothing to choose; say what is driving
        ImGui::Text("tempo source: %s", engine.clockDrivesLiveTempo() ? "MIDI clock" : "transport");
        ImGui::SameLine();
        ImGui::TextDisabled("%.1f BPM, %llu clock msgs", engine.resolvedTempo().second, messages);
    } else {
        int tempo = engine.tempoSource() == app::TempoSource::MidiClock ? 1 : 0;
        static const char* tempoNames[] = {"analysis", "MIDI clock"};
        ImGui::SetNextItemWidth(110);
        if (kit::combo("tempo source", &tempo, tempoNames, 2)) {
            engine.setTempoSource(tempo == 1 ? app::TempoSource::MidiClock : app::TempoSource::Analysis);
        }
        drawn.source = lastItem();
        ImGui::SameLine();
        ImGui::TextDisabled("%s, %llu clock msgs", engine.midiClockActive() ? "MIDI clock active" : "analyzer tempo",
                            messages);
    }
    ImGui::BeginDisabled(engine.liveTempo());
    kit::check("MIDI Start and Stop control playback", &engine.control().map().midiTransport);
    drawn.transport = lastItem();
    ImGui::EndDisabled();
    if (rects != nullptr) {
        *rects = drawn;
    }
}

void drawClockDevice(app::Engine& engine, const std::function<void(const std::string&)>& changed,
                     TransportBar::FieldRect* rect) {
    app::ControlHub& hub = engine.control();
    const std::string chosen = hub.clockDevice();
    constexpr const char* kAutomatic = "The first device that sends it";
    std::string shown = chosen.empty() ? kAutomatic : "a device that is not here";
    for (const control::MidiDeviceSlot& d : hub.midiDevices()) {
        if (d.id == chosen) {
            shown = d.name;
        }
    }
    const auto choose = [&](const std::string& id) {
        hub.setClockDevice(id);
        if (changed) {
            changed(id);
        }
    };
    ImGui::SetNextItemWidth(260.0f);
    const bool open = kit::beginCombo("Clock from", shown.c_str());
    if (rect != nullptr) {
        *rect = lastItem();
    }
    if (!open) {
        return;
    }
    if (ImGui::Selectable(kAutomatic, chosen.empty())) {
        choose({});
    }
    for (const control::MidiDeviceSlot& d : hub.midiDevices()) {
        ImGui::PushID(d.id.c_str());
        if (ImGui::Selectable(d.name.c_str(), d.id == chosen)) {
            choose(d.id);
        }
        ImGui::PopID();
    }
    ImGui::EndCombo();
}

} // namespace avgen::ui
