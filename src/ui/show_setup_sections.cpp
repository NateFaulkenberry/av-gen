// Show setup's cards for what comes in: sound, MIDI, the tempo and OSC (ADR-1025, ADR-2426, ADR-3453). What goes out is in
// show_setup_picture.cpp. What they change is this machine's (devices, smoothing: the settings file) or the project's
// own input gain and sources.

#include "app/control_hub.hpp"
#include "audio/audio_input.hpp"
#include "control/midi.hpp"
#include "control/midi_source_choice.hpp"
#include "params/parameter.hpp"
#include "platform/window.hpp"
#include "sonic/notes.hpp"
#include "ui/control_panel.hpp"
#include "ui/feeds_row.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/level_meter.hpp"
#include "ui/kit/page.hpp"
#include "ui/live_tempo_row.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace avgen::ui {

namespace {

using kit::Tone;

// Over the last item, on or off, once the pointer has settled.
void tip(const std::string& words) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort)) {
        tooltipUnformatted(words.c_str());
    }
}

std::vector<app::ProjectionDisplay> connectedDisplays() {
    std::vector<app::ProjectionDisplay> out;
    for (const auto& d : platform::Window::displays()) {
        out.push_back({.index = d.index, .name = d.name, .width = d.width, .height = d.height, .primary = d.primary});
    }
    return out;
}

std::string kiloHertz(std::uint32_t rate) {
    return rate % 1000 == 0 ? fmt::format("{} kHz", rate / 1000) : fmt::format("{:.1f} kHz", rate / 1000.0);
}

// What the sound input is doing, for its card's heading.
kit::Heading soundState(const audio::AudioInput* input, bool receiving, const std::string& problem) {
    if (input != nullptr && !input->connected()) {
        return {.text = "Disconnected", .tone = Tone::Warning, .tooltip = input->deviceName()};
    }
    if (!problem.empty()) {
        return {.text = "Not heard", .tone = Tone::Warning, .tooltip = problem};
    }
    if (input == nullptr) {
        return {.text = "No input", .dot = 0};
    }
    return {.text = receiving ? "Receiving" : "No sound", .dot = receiving ? 1 : 0};
}

} // namespace

const kit::Meter& ControlPanel::inputMeter(const app::Engine& engine) {
    if (const int frame = ImGui::GetFrameCount(); frame != inputMeterFrame_) {
        inputMeterFrame_ = frame;
        if (engine.hasLiveInput()) {
            kit::stepDb(inputMeter_, engine.liveSonicStatus().audioLevelDb, static_cast<double>(ImGui::GetIO().DeltaTime));
        } else {
            inputMeter_ = kit::silentMeter(); // closing the input empties it at once
        }
    }
    return inputMeter_;
}


// ADR-2426 (F-8): the live devices rescanned every few seconds (audio off the frame, MIDI and displays on it).
void ControlPanel::refreshLiveDevices() {
    const double now = ImGui::GetTime();
    // ADR-1980: the audio rescan lands when it is ready, never on the frame that asked for it.
    if (liveAudioScan_.valid() && liveAudioScan_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        liveAudioDevices_ = liveAudioScan_.get();
    }
    if (now - liveLastScan_ > 3.0) {
        if (!liveAudioScan_.valid()) {
            liveAudioScan_ = std::async(std::launch::async, listAudioInputs);
        }
        liveDisplays_ = listDisplays ? listDisplays() : connectedDisplays();
        liveLastScan_ = now;
    }
}

// ADR-1521: the main mix's channels -- every one (as a stereo input always was), or one pair: a mixer's main out beside
// its stems.
void ControlPanel::drawMainMix(app::Engine& engine, std::uint32_t channels) {
    const auto& main = engine.inputMainChannels();
    const auto pairName = [](std::uint32_t c) { return fmt::format("Inputs {} and {}", c + 1, c + 2); };
    const bool paired = main.size() == 2 && main[1] == main[0] + 1;
    kit::fieldRow("Main mix");
    ImGui::BeginDisabled(channels == 0);
    if (kit::beginCombo("##main-mix", paired ? pairName(main[0]) : std::string("All channels"))) {
        if (ImGui::Selectable("All channels", !paired) && onLiveInputMain) {
            onLiveInputMain({});
        }
        for (std::uint32_t c = 0; c + 1 < channels; c += 2) {
            if (ImGui::Selectable(pairName(c).c_str(), paired && main[0] == c) && onLiveInputMain) {
                onLiveInputMain({c, c + 1});
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    tip("What the picture and the beat listen to. All channels is the average of every input, which reads quiet on a wide "
        "interface with one thing plugged in. Pick the pair your main mix arrives on.");
}

// ADR-1521: the open input's channels, and which of them are analysed on their own. A meter, a name, one channel or a
// stereo pair, the role (ADR-1630) and a trim, per channel.
void ControlPanel::drawLiveInputs(app::Engine& engine) {
    audio::AudioInput* input = engine.audioInput();
    if (input == nullptr) {
        return;
    }
    const std::uint32_t channels = input->channels();
    std::vector<audio::InputSource> sources = engine.inputSources();
    if (liveInputLabels_.size() != channels) {
        liveInputLabels_.assign(channels, {});
    }
    if (channelMeters_.size() != channels) {
        channelMeters_.assign(channels, {});
    }
    for (std::uint32_t c = 0; c < channels; ++c) { // also while the list is closed: it opens on what is heard
        const float peak = input->channelPeak(c);
        const float level = peak > 0.0f ? std::clamp((20.0f * std::log10(peak) + 60.0f) / 60.0f, 0.0f, 1.0f) : 0.0f;
        channelMeters_[c].step(static_cast<double>(level), static_cast<double>(ImGui::GetIO().DeltaTime), kit::kMeterFallPerSecond);
    }
    std::uint32_t used = 0;
    for (const auto& s : sources) {
        used += s.pair ? 2 : 1;
    }
    if (!kit::cardPart("channels", "Separate channels",
                       {.text = used == 0 ? std::string("None used") : fmt::format("{} of {} used", used, channels)})) {
        return;
    }
    bool changed = false;
    const float font = ImGui::GetFontSize();
    const float rowHeight = ImGui::GetFrameHeight() + 2.0f * ImGui::GetStyle().CellPadding.y;
    const float height = std::min(static_cast<float>(channels) + 1.0f, 9.5f) * rowHeight;
    if (ImGui::BeginTable("##live-inputs", 6, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY,
                          ImVec2(-1.0f, height))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("In");
        ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthFixed, 56.0f);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Stereo");
        ImGui::TableSetupColumn("Role", ImGuiTableColumnFlags_WidthFixed, font * 5.4f);
        ImGui::TableSetupColumn("Gain", ImGuiTableColumnFlags_WidthFixed, font * 5.0f);
        ImGui::PushStyleColor(ImGuiCol_TableHeaderBg, 0);
        ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
        ImGui::TableHeadersRow();
        ImGui::PopStyleColor(2);
        for (std::uint32_t c = 0; c < channels && !changed; ++c) { // a change moves the list: the rest is drawn next frame
            ImGui::PushID(static_cast<int>(c));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%u", c + 1);
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            kit::meter(static_cast<float>(channelMeters_[c].value));
            ImGui::TableNextColumn();
            changed = drawLiveInput(engine, sources, c, channels);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (changed && onLiveInputSources) {
        onLiveInputSources(sources);
    }
}

// One channel's name, stereo, role and gain. True when `sources` changed.
bool ControlPanel::drawLiveInput(app::Engine& engine, std::vector<audio::InputSource>& sources, std::uint32_t c,
                                 std::uint32_t channels) {
    const auto partner = std::find_if(sources.begin(), sources.end(),
                                      [&](const audio::InputSource& s) { return s.pair && s.channel + 1 == c; });
    if (partner != sources.end()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("With %u, %s", c, partner->label.c_str());
        return false;
    }
    const auto it =
        std::find_if(sources.begin(), sources.end(), [&](const audio::InputSource& s) { return s.channel == c; });
    bool on = it != sources.end();
    if (kit::check("##on", &on)) {
        if (on) {
            sources.push_back({.key = "", .label = "Input " + std::to_string(c + 1), .channel = c});
        } else {
            sources.erase(it);
        }
        return true;
    }
    tip("Hears this channel on its own, such as a drum bus or a bass, beside the main mix.");
    ImGui::SameLine();
    if (!on) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Not used");
        return false;
    }
    bool changed = false;
    auto& buffer = liveInputLabels_[c];
    if (std::string(buffer.data()) != it->label && !ImGui::IsAnyItemActive()) {
        std::snprintf(buffer.data(), buffer.size(), "%s", it->label.c_str());
    }
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputText("##label", buffer.data(), buffer.size());
    if (ImGui::IsItemDeactivatedAfterEdit() && buffer[0] != '\0') {
        it->label = buffer.data();
        changed = true;
    }
    tip("Its signals start with stem." + it->key + ". They keep that name when you rename it here, so what follows them goes "
        "on working.");
    ImGui::TableNextColumn();
    ImGui::BeginDisabled(c + 1 >= channels);
    const bool paired = kit::check("##pair", &it->pair);
    ImGui::EndDisabled();
    tip(fmt::format("Hears {} and {} together as one stereo sound.", c + 1, c + 2));
    if (paired) { // the partner channel cannot also be a source of its own
        std::erase_if(sources, [&](const audio::InputSource& s) { return s.channel == c + 1; });
        return true;
    }
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-1.0f);
    changed |= roleCombo("##role", it->role);
    tip("What this channel carries, so a scene can follow the drums without knowing which input they are on. The first "
        "channel of each role counts.");
    // ADR-1582: applied while dragging (no reset), saved when released.
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-1.0f);
    {
        kit::MonoScope mono;
        if (ImGui::DragFloat("##gain", &it->gainDb, 0.1f, analysis::kMinTrimDb, analysis::kMaxTrimDb, "%+.1f dB",
                             ImGuiSliderFlags_AlwaysClamp)) {
            engine.setInputSources(sources);
        }
    }
    changed |= ImGui::IsItemDeactivatedAfterEdit();
    tip("Lifts a quiet channel so its hits are heard, on top of the input gain. It does not make the picture bigger: a channel "
        "is read against its own loudness.");
    return changed;
}

void ControlPanel::drawLiveAudio(app::Engine& engine, bool locked) {
    const auto st = engine.liveSonicStatus();
    audio::AudioInput* input = engine.audioInput();
    if (kit::beginCard({.id = "Sound in", .title = "Sound in",
                        .state = soundState(input, st.audioReceiving, liveAudioProblem), .locked = locked})) {
        const std::string openName = input != nullptr ? input->deviceName() : std::string();
        // Each device with its channel count, so an interface with more than two inputs says so before it is opened.
        const auto label = [](const audio::AudioDeviceInfo& d) {
            return d.channels() > 0 ? fmt::format("{} ({} in)", d.name, d.channels()) : d.name;
        };
        std::string shown = openName.empty() ? std::string("None") : openName;
        for (const auto& d : liveAudioDevices_) {
            if (!openName.empty() && d.name == openName) {
                shown = label(d);
            }
        }
        kit::fieldRow("Input");
        if (kit::beginCombo("##live-audio", shown)) {
            if (ImGui::Selectable("None", openName.empty()) && onLiveAudioInput) {
                onLiveAudioInput(std::string());
            }
            for (std::size_t i = 0; i < liveAudioDevices_.size(); ++i) {
                const auto& d = liveAudioDevices_[i];
                ImGui::PushID(static_cast<int>(i));
                // By id (Core Audio's: two devices with similar names stay two), the name where there is none.
                if (ImGui::Selectable(label(d).c_str(), d.name == openName) && onLiveAudioInput) {
                    onLiveAudioInput(d.id.empty() ? d.name : d.id);
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        if (input != nullptr && !input->connected()) {
            kit::cardNote(Tone::Warning, openName + " is disconnected. It is used again when it comes back.");
        } else if (!liveAudioProblem.empty()) { // ADR-3444
            kit::cardNote(Tone::Warning, liveAudioProblem);
        }
        const kit::Meter& heard = inputMeter(engine);
        kit::fieldRow("Level");
        kit::meter(kit::dbBar(heard.value), fmt::format("{:.0f} dBFS", heard.number));
        if (auto* gain = engine.params().find("audio/inputGain")) {
            float db = 20.0f * std::log10(std::max(gain->baseComponent(0), 1e-4f));
            kit::fieldRow("Input gain");
            if (kit::slider("##input-gain", &db, -24.0f, 18.0f, "%+.1f dB")) {
                engine.setAuthoredBaseWithoutUndo(*gain, 0, std::clamp(std::pow(10.0f, db / 20.0f), 0.0f, 8.0f));
            }
            tip("Aim for the level to peak around -12 dBFS when you play hard.");
        }
        drawMainMix(engine, input != nullptr ? input->channels() : 0);
        float smoothing = engine.liveSonicSmoothing();
        kit::fieldRow("Smoothing");
        if (kit::slider("##smoothing", &smoothing, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_Logarithmic) && onLiveSmoothing) {
            onLiveSmoothing(smoothing);
        }
        tip("How fast the picture follows the sound: below 1 is snappier, above 1 is calmer. 1 is the project's own.");
        const bool live = engine.liveSonic() && input != nullptr;
        const bool song = engine.hasSong() || engine.runner() != nullptr;
        kit::textRow("Reacting to", live ? "Your live input" : song ? "The song" : "Nothing yet",
                     live || song ? Tone::Plain : Tone::Muted);
        drawLiveSignal(engine);
        drawLiveInputs(engine);
        if (feedsOffered(engine) && kit::cardPart("feeds", "What follows which sound")) { // ADR-1580/1581
            drawFeedRows(engine);
        }
    }
    kit::endCard();
}

void ControlPanel::drawLiveSignal(app::Engine& engine) {
    audio::AudioInput* input = engine.audioInput();
    if (input == nullptr) {
        kit::textRow("Signal", "None", Tone::Muted);
        return;
    }
    const auto s = input->stats();
    const std::uint64_t lost = s.droppedBlocks + s.gaps + s.overloads;
    kit::textRow("Signal", kiloHertz(input->sampleRate()) + (lost == 0   ? std::string(", no dropouts")
                                                             : lost == 1 ? std::string(", 1 dropout")
                                                                         : fmt::format(", {} dropouts", lost)));
    const auto* analysis = engine.channelAnalysis();
    std::string layout;
    for (const auto& d : liveAudioDevices_) { // an interface's banks, where the device says
        if ((d.id == input->deviceId() || d.name == input->deviceName()) && d.streamChannels.size() > 1) {
            std::uint32_t first = 1;
            for (const std::uint32_t n : d.streamChannels) {
                layout += fmt::format("{}{}-{}", layout.empty() ? "" : ", ", first, first + n - 1);
                first += n;
            }
        }
    }
    tip(fmt::format("Skipped because AV Gen fell behind: {}\nLost before it arrived: {}\nThe device ran late: {}\n"
                    "Time taken per block: {:.0f} us, at most {:.0f} us{}{}",
                    s.droppedBlocks, s.gaps, s.overloads, s.callbackMeanMicros, s.callbackMaxMicros,
                    analysis != nullptr ? fmt::format("\nTime per separate channel: {:.0f} us", analysis->hopMicros())
                                        : std::string(),
                    layout.empty() ? std::string() : "\nInput banks: " + layout));
}

void ControlPanel::drawLiveMidi(app::Engine& engine, bool locked) {
    const app::AppSettings* machine = settings.settings;
    const bool on = engine.liveSonic();
    auto& hub = engine.control();
    if (const double now = ImGui::GetTime(); now - midiLastScan_ > 3.0) {
        liveMidiDevices_ = listMidiDevices();
        midiLastScan_ = now;
    }
    const std::string filter =
        hub.chosenMidiFilter(engine.liveInputOn(), machine != nullptr ? &machine->live.midiInput : nullptr); // ADR-3419
    std::vector<std::string> devices;
    for (const auto& d : liveMidiDevices_) {
        devices.push_back(d.name);
    }
    const control::MidiInputBox box = control::midiInputBox(filter, devices);
    const auto heard = hub.heard(filter); // ADR-3419: the hub hears with live input on or off
    const auto status = hub.status();
    const std::string away =
        box.chosenAbsent && !hub.midiFilterIsStrict(filter) ? control::midiAbsentNotice(filter) : std::string();

    kit::Heading state;
    if (!status.midiOpen) {
        state = {.text = "Closed", .tone = Tone::Warning, .tooltip = status.midiError};
    } else if (heard.receiving) { // from another device too, while the chosen one is away
        state = {.text = "Receiving", .dot = 1, .tooltip = away};
    } else if (box.chosenAbsent) {
        state = {.text = "Not connected", .tone = Tone::Warning, .tooltip = away};
    } else {
        state = {.text = liveMidiDevices_.empty() ? "No device found" : "Nothing received", .dot = 0};
    }
    if (kit::beginCard({.id = "MIDI in", .title = "MIDI in", .state = state, .locked = locked})) {
        kit::fieldRow("Input");
        const auto now = static_cast<std::size_t>(std::max(box.current, 0));
        if (kit::beginCombo("##live-midi", now < box.items.size() ? box.items[now].label : std::string())) {
            for (std::size_t i = 0; i < box.items.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::Selectable(box.items[i].label.c_str(), static_cast<int>(i) == box.current)) {
                    const std::string chosen = box.items[i].filter;
                    hub.setShowMidi(std::nullopt); // ADR-3444: a pick made during a show is the person's own
                    hub.map().midiEnabled = true;
                    hub.map().midiFilter = chosen;
                    hub.applyIo();
                    if (onLiveMidiInput) {
                        onLiveMidiInput(chosen);
                    }
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        if (!status.midiOpen) {
            kit::cardNote(Tone::Warning, status.midiError.empty() ? std::string("MIDI is closed.")
                                                                  : "MIDI is closed: " + status.midiError);
        } else if (!away.empty()) {
            kit::cardNote(Tone::Warning, away);
        }
        const std::size_t n = status.midiOpen ? status.midiSources.size() : 0;
        kit::textRow("Connected", n == 0   ? std::string("None")
                                  : n == 1 ? std::string("1 device")
                                           : fmt::format("{} devices", n),
                     n == 0 ? Tone::Muted : Tone::Plain);
        if (heard.lastKey >= 0) {
            kit::textRow("Last note",
                         fmt::format("{}, velocity {:.0f}, channel {}", sonic::pitchName(static_cast<float>(heard.lastKey)),
                                     static_cast<double>(heard.lastVelocity) * 127.0, heard.lastChannel + 1));
            kit::textRow("Notes", on ? fmt::format("{} received, {} held", heard.notes, engine.liveSonicStatus().held)
                                     : fmt::format("{} received", heard.notes));
        } else {
            kit::textRow("Last note", "None", Tone::Muted);
            kit::textRow("Notes", "None", Tone::Muted);
        }
        if (!on && engine.hasSong()) { // ADR-3444: notes arrive, and the picture goes by the song
            kit::textRow("Reacting to", "The song");
        }
    }
    kit::endCard();
}

void ControlPanel::drawLiveTempoCard(app::Engine& engine, bool locked) {
    const char* from = !engine.liveTempo() ? "From the song" : engine.clockDrivesLiveTempo() ? "From MIDI clock" : "Set here";
    if (kit::beginCard({.id = "Tempo", .title = "Tempo", .state = {.text = from}, .locked = locked})) {
        drawLiveTempo(engine, nullptr, LiveTempoLook::Card); // ADR-3359
    }
    kit::endCard();
}

// ADR-2426 (F-8): the OSC receiver, for Show setup (the Control tab has the whole map).
void ControlPanel::drawLiveOsc(app::Engine& engine, bool locked) {
    auto& hub = engine.control();
    auto& map = hub.map();
    const auto status = hub.status();
    kit::Heading state{.text = "Off"};
    if (status.oscOpen) {
        state = {.text = fmt::format("Listening on port {}", status.oscPort), .dot = 1};
    } else if (!status.oscError.empty()) {
        state = {.text = "Not listening", .tone = Tone::Warning, .tooltip = status.oscError};
    } else if (!hub.liveOsc()) {
        state.text = "Off for this run";
    }
    if (kit::beginCard({.id = "OSC", .title = "OSC", .state = state, .startsOpen = false, .locked = locked})) {
        kit::fieldRow("Receive");
        bool ioChanged = kit::check("##osc-on", &map.oscEnabled);
        int port = map.oscPort;
        kit::fieldRow("Port", 96.0f);
        {
            kit::MonoScope mono;
            if (ImGui::InputInt("##osc-port", &port, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue)) {
                map.oscPort = static_cast<std::uint16_t>(std::clamp(port, 0, 65535));
                ioChanged = true;
            }
        }
        if (status.oscOpen) {
            kit::textRow("Open to", status.oscExposed ? "Every computer on the network" : "This computer",
                         status.oscExposed ? Tone::Warning : Tone::Plain);
            kit::textRow("Messages", fmt::format("{} received", status.osc.messages));
        } else if (!status.oscError.empty()) {
            kit::cardNote(Tone::Warning, status.oscError);
        }
        if (ioChanged) {
            hub.applyIo();
        }
    }
    kit::endCard();
}

} // namespace avgen::ui
