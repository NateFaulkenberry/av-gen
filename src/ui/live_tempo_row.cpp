#include "ui/live_tempo_row.hpp"

#include "app/control_hub.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/controls.hpp"

#include <fmt/format.h>
#include <imgui.h>

namespace avgen::ui {

namespace {
TransportBar::FieldRect lastItem() {
    return {ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y};
}
} // namespace

void drawLiveTempo(app::Engine& engine, LiveTempoRects* rects, LiveTempoLook look) {
    const bool live = engine.liveTempo();
    const bool clock = engine.clockDrivesLiveTempo();
    LiveTempoRects drawn;
    ImGui::PushID("live-tempo");
    const kit::ButtonLook button{.size = look == LiveTempoLook::Wide ? kit::ButtonSize::Page : kit::ButtonSize::Row};
    const float buttons = kit::buttonSize("Tap", button).x + kit::buttonSize("Beat 1 now", button).x + 2.0f * ImGui::GetStyle().ItemSpacing.x;
    (void)kit::fieldRow("Tempo", look == LiveTempoLook::Wide ? -buttons : 92.0f);
    ImGui::BeginDisabled(!live || clock);
    auto bpm = static_cast<float>(engine.tempo().bpm);
    {
        const kit::MonoScope mono;
        if (ImGui::DragFloat("##bpm", &bpm, 0.1f, static_cast<float>(audio::kMinPlausibleBpm),
                             static_cast<float>(audio::kMaxPlausibleBpm), "%.1f bpm")) {
            engine.setTempoOverride(static_cast<double>(bpm));
        }
    }
    drawn.tempo = lastItem();
    ImGui::SameLine();
    kit::button("Tap", button);
    drawn.tap = lastItem();
    if (ImGui::IsItemActivated()) { // on the way down: the moment is the tap
        engine.tapTempo();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!live);
    kit::button("Beat 1 now", button);
    drawn.beatOne = lastItem();
    if (ImGui::IsItemActivated()) {
        engine.beatOneNow();
    }
    ImGui::EndDisabled();
    ImGui::PopID();
    if (rects != nullptr) {
        *rects = drawn;
    }
}

const char* liveTempoFrom(const app::Engine& engine) {
    return !engine.liveTempo() ? "From the song" : engine.clockDrivesLiveTempo() ? "From MIDI clock" : "Set here";
}

void drawTempoSource(app::Engine& engine, std::uint64_t clockMessages, TempoSourceRects* rects) {
    TempoSourceRects drawn;
    const auto messages = static_cast<unsigned long long>(clockMessages);
    if (engine.liveTempo()) { // ADR-3359: live there is nothing to choose; say what is driving
        kit::textRow("Comes from", fmt::format("{}, {:.1f} bpm", engine.clockDrivesLiveTempo() ? "MIDI clock" : "The transport", engine.resolvedTempo().second));
    } else {
        int tempo = engine.tempoSource() == app::TempoSource::MidiClock ? 1 : 0;
        static const char* const tempoNames[] = {"The song", "MIDI clock"};
        (void)kit::fieldRow("Comes from");
        if (kit::combo("##tempo-source", &tempo, tempoNames, 2)) {
            engine.setTempoSource(tempo == 1 ? app::TempoSource::MidiClock : app::TempoSource::Analysis);
        }
        drawn.source = lastItem();
    }
    kit::textRow("MIDI clock", messages == 0                ? std::string("Nothing came in")
                               : engine.midiClockActive() ? std::to_string(messages) + " ticks, running"
                                                            : std::to_string(messages) + " ticks",
                 kit::Tone::Muted);
    ImGui::BeginDisabled(engine.liveTempo());
    (void)kit::fieldRow("Start, Stop");
    kit::check("Play and stop here##transport", &engine.control().map().midiTransport);
    kit::rowTip("MIDI Start and Stop play and stop the project");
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
    (void)kit::fieldRow("Clock from");
    const bool open = kit::beginCombo("##clock-from", shown);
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
