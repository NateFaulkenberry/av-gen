// ADR-1025: the Live panel -- the smallest useful surface for playing AV Gen with a MIDI keyboard and a synth
// (brief 01-brief-live.md PART 13). Debug-level on purpose: pickers, two receiving lights, enable, the live
// antialiasing setting (ADR-1024's, the same one Settings shows), sensitivity and smoothing, and the measured
// latencies. Everything it changes is either this machine's (devices, smoothing, AA: the settings file) or the
// project's existing `audio/inputGain` parameter.

#include "ui/control_panel.hpp"

#include "audio/audio_input.hpp"
#include "control/midi.hpp"
#include "params/parameter.hpp"
#include "platform/window.hpp"
#include "sonic/notes.hpp"
#include "ui/feeds_row.hpp"
#include "ui/style.hpp"
#include "ui/studio/perform_monitor.hpp"
#include "ui/theme.hpp"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace avgen::ui {

namespace {

// The width that leaves a right-hand label room to be read in full: the label's own width plus ImGui's gap
// between a frame and its label, and a few pixels so the last glyph is not against the edge. A fixed
// negative width cut "Anti-aliasing" to "Anti-aliasin" at the default font.
float widthBesideLabel(const char* label) {
    return -(ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().ItemInnerSpacing.x + 4.0f);
}

// SameLine, but only when the next item -- a frame `itemWidth` wide with `label` to its right -- fits in what is
// left of the line; otherwise it starts the next line, so a narrow panel wraps a row rather than clipping it.
void sameLineIfFits(float itemWidth, const char* label) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float text = label != nullptr ? ImGui::CalcTextSize(label, nullptr, true).x : 0.0f;
    const float labelWidth = text > 0.0f ? text + style.ItemInnerSpacing.x : 0.0f;
    // The cursor is at the start of the next line now; that line's start plus what is available is the right edge.
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + itemWidth + labelWidth <= right) {
        ImGui::SameLine();
    }
}

void light(bool on, const char* label) {
    const float h = ImGui::GetTextLineHeight();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImU32 colour = on ? IM_COL32(90, 230, 120, 255) : IM_COL32(90, 90, 90, 255);
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + h * 0.5f, at.y + h * 0.55f), h * 0.35f, colour);
    ImGui::Dummy(ImVec2(h, h));
    ImGui::SameLine();
    if (on) {
        ImGui::TextUnformatted(label);
    } else {
        ImGui::TextDisabled("%s", label);
    }
}

std::vector<app::ProjectionDisplay> connectedDisplays() {
    std::vector<app::ProjectionDisplay> out;
    for (const auto& d : platform::Window::displays()) {
        out.push_back({.index = d.index, .name = d.name, .width = d.width, .height = d.height, .primary = d.primary});
    }
    return out;
}

} // namespace

// ADR-1521: the open input's channels, and which of them are analysed as sources (stem.<key>.*). A routing surface,
// not a mixer: a meter, a label, mono or a linked pair, and the role (ADR-1630), per channel.
void ControlPanel::drawLiveInputs(app::Engine& engine) {
    audio::AudioInput* input = engine.audioInput();
    if (input == nullptr) {
        return;
    }
    const std::uint32_t channels = input->channels();
    std::vector<audio::InputSource> sources = engine.inputSources();
    if (!input->connected()) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().error);
        ImGui::TextWrapped("Disconnected: %s. Waiting for it to come back -- its sources read 0, and nothing else "
                           "is opened in its place.",
                           input->deviceName().c_str());
        ImGui::PopStyleColor();
    }
    if (channels <= 2 && sources.empty()) {
        if (ImGui::SmallButton("Analyse channels separately...")) {
            sources.push_back({.key = "", .label = "Input 1", .channel = 0});
            if (onLiveInputSources) {
                onLiveInputSources(sources);
            }
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Analyse an input channel on its own as stem.<key>.* -- a drum bus, a bass DI -- beside the "
                    "main mix. Off, the input is one mix, as it has always been.");
        }
        return;
    }
    // The device's stream layout, where the HAL gives it (an interface's analog and ADAT banks).
    for (const auto& d : liveAudioDevices_) {
        if ((d.id == input->deviceId() || d.name == input->deviceName()) && d.streamChannels.size() > 1) {
            std::string layout;
            std::uint32_t first = 1;
            for (const std::uint32_t n : d.streamChannels) {
                layout += (layout.empty() ? "" : ", ") + std::to_string(first) + "-" + std::to_string(first + n - 1);
                first += n;
            }
            ImGui::TextDisabled("%u channels in %zu streams: %s", channels, d.streamChannels.size(), layout.c_str());
        }
    }
    // The main mix: every channel (as a stereo input always was), or one pair -- a mixer's main out beside its stems.
    {
        std::vector<std::string> options{"All channels"};
        int current = 0;
        const auto& main = engine.inputMainChannels();
        for (std::uint32_t c = 0; c + 1 < channels; c += 2) {
            options.push_back(std::to_string(c + 1) + "/" + std::to_string(c + 2));
            if (main.size() == 2 && main[0] == c && main[1] == c + 1) {
                current = static_cast<int>(options.size()) - 1;
            }
        }
        std::vector<const char*> names;
        for (const auto& o : options) {
            names.push_back(o.c_str());
        }
        ImGui::SetNextItemWidth(widthBesideLabel("Main mix"));
        if (ImGui::Combo("Main mix", &current, names.data(), static_cast<int>(names.size())) && onLiveInputMain) {
            onLiveInputMain(current == 0 ? std::vector<std::uint32_t>{}
                                         : std::vector<std::uint32_t>{static_cast<std::uint32_t>(2 * (current - 1)),
                                                                      static_cast<std::uint32_t>(2 * (current - 1) + 1)});
        }
        if (ImGui::IsItemHovered()) {
            tooltip("What audio.* -- and the Sonic layer and the beat -- listen to. All channels averages every input, "
                    "as a stereo input always did; on a wide interface with one source plugged in that reads quiet. "
                    "Pick the pair your main mix arrives on.");
        }
    }
    if (liveInputLabels_.size() != channels) {
        liveInputLabels_.assign(channels, {});
    }
    bool changed = false;
    const auto sourceOn = [&](std::uint32_t c) {
        return std::find_if(sources.begin(), sources.end(), [&](const audio::InputSource& s) { return s.channel == c; });
    };
    const ImGuiTableFlags flags = ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
    const float rowHeight = ImGui::GetFrameHeightWithSpacing();
    const float height = std::min(static_cast<float>(channels) + 1.5f, 10.5f) * rowHeight;
    if (ImGui::BeginTable("##live-inputs", 6, flags, ImVec2(-1.0f, height))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("In");
        ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthFixed, 56.0f);
        ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Pair");
        ImGui::TableSetupColumn("Role", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 4.2f); // ADR-1630
        ImGui::TableSetupColumn("Gain", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 3.6f);
        ImGui::TableHeadersRow();
        for (std::uint32_t c = 0; c < channels; ++c) {
            ImGui::PushID(static_cast<int>(c));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%u", c + 1);
            ImGui::TableNextColumn();
            const float peak = input->channelPeak(c);
            const float meter = peak > 0.0f ? std::clamp((20.0f * std::log10(peak) + 60.0f) / 60.0f, 0.0f, 1.0f) : 0.0f;
            ImGui::ProgressBar(meter, ImVec2(-1.0f, ImGui::GetTextLineHeight() * 0.7f), "");
            ImGui::TableNextColumn();
            const auto partner = std::find_if(sources.begin(), sources.end(), [&](const audio::InputSource& s) {
                return s.pair && s.channel + 1 == c;
            });
            if (partner != sources.end()) {
                ImGui::TextDisabled("with %u: %s", c, partner->label.c_str());
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
                ImGui::PopID();
                continue;
            }
            auto it = sourceOn(c);
            bool on = it != sources.end();
            if (ImGui::Checkbox("##on", &on)) {
                if (on) {
                    sources.push_back({.key = "", .label = "Input " + std::to_string(c + 1), .channel = c});
                } else {
                    sources.erase(it);
                }
                changed = true;
                ImGui::PopID();
                break; // the list changed under the iterators: draw the rest next frame
            }
            if (on) {
                ImGui::SameLine();
                auto& buffer = liveInputLabels_[c];
                if (!ImGui::IsItemActive() && std::string(buffer.data()) != it->label && !ImGui::IsAnyItemActive()) {
                    std::snprintf(buffer.data(), buffer.size(), "%s", it->label.c_str());
                }
                ImGui::SetNextItemWidth(-1.0f);
                ImGui::InputText("##label", buffer.data(), buffer.size());
                if (ImGui::IsItemHovered()) {
                    tooltip("Signals: stem.%s.level, .onset, .rms, .bass ... The label is free; the key stays when "
                            "it changes, so routes keep working.",
                            it->key.c_str());
                }
                if (ImGui::IsItemDeactivatedAfterEdit() && buffer[0] != '\0') {
                    it->label = buffer.data();
                    changed = true;
                }
                ImGui::TableNextColumn();
                ImGui::BeginDisabled(c + 1 >= channels);
                if (ImGui::Checkbox("##pair", &it->pair)) {
                    // The partner channel cannot also be a source of its own.
                    std::erase_if(sources, [&](const audio::InputSource& s) { return s.channel == c + 1; });
                    changed = true;
                }
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered()) {
                    tooltip("Analyse %u and %u together as one stereo source: their mono sum, and its width. For two "
                            "independent channels, use two rows instead.",
                            c + 1, c + 2);
                }
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-1.0f);
                changed |= roleCombo("##role", it->role); // ADR-1630
                if (ImGui::IsItemHovered()) {
                    tooltip("What this input carries. Every role publishes the same onsets, levels and register "
                            "(stem.%s.*); role.<role>.* follows the first active source of each role, so a scene can "
                            "name the drums without knowing the key.",
                            it->key.c_str());
                }
                // ADR-1582: the source's trim. Applied while dragging (no reset), saved when released.
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-1.0f);
                if (ImGui::DragFloat("##gain", &it->gainDb, 0.1f, analysis::kMinTrimDb, analysis::kMaxTrimDb, "%+.1f dB",
                                     ImGuiSliderFlags_AlwaysClamp)) {
                    engine.setInputSources(sources);
                }
                if (ImGui::IsItemHovered()) {
                    tooltip("Trim before this source's analysis, on top of Input gain. It lifts a quiet channel over the "
                            "gate and into the onset, drum and beat detectors; it does not make the picture bigger "
                            "(the levels read against the source's own loudness). Ctrl-click to type; 0 is none.");
                }
                changed |= ImGui::IsItemDeactivatedAfterEdit();
                if (changed) {
                    ImGui::PopID();
                    break;
                }
            } else {
                ImGui::SameLine();
                ImGui::TextDisabled("not analysed");
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    const auto st = input->stats();
    std::size_t live = 0;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        live += engine.inputSourceActive(i) ? 1 : 0;
    }
    ImGui::TextDisabled("%zu source(s), %zu with audio; dropped %llu, gaps %llu, overloads %llu", sources.size(), live,
                        static_cast<unsigned long long>(st.droppedBlocks), static_cast<unsigned long long>(st.gaps),
                        static_cast<unsigned long long>(st.overloads));
    if (ImGui::IsItemHovered()) {
        const auto* analysis = engine.channelAnalysis();
        tooltip("Dropped: blocks the analysis fell too far behind to take (it resumes cleanly). Gaps: input the "
                "device produced that never arrived. Overloads: the device's own IO deadline missed.\n"
                "Callback %.1f us mean, %.1f us max. Analysis %.1f us per source per hop.",
                st.callbackMeanMicros, st.callbackMaxMicros, analysis != nullptr ? analysis->hopMicros() : 0.0);
    }
    drawFeedsRow(engine); // ADR-1580/1581
    if (changed && onLiveInputSources) {
        onLiveInputSources(sources);
    }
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
            liveAudioScan_ = std::async(std::launch::async, [] { return audio::listCaptureDevices(); });
        }
        liveMidiDevices_ = control::listMidiInputs();
        liveDisplays_ = connectedDisplays();
        liveLastScan_ = now;
    }
}

// ADR-2426 (F-8): the Live panel's sections, one by one, so Show setup hosts them in place. `drawLive` is these in order,
// with the scenes, the response and the cost lines between them.

void ControlPanel::drawLiveProjection(app::Engine& engine) {
    [[maybe_unused]] app::AppSettings* machine = settings.settings;
    [[maybe_unused]] const bool on = engine.liveSonic();
    [[maybe_unused]] const auto st = engine.liveSonicStatus();
    // ---- projection (ADR-1026): first, because it is the one thing done in front of an audience ----
    {
        const bool active = projection.active;
        const ImU32 base = active ? palette().error : palette().accent;
        ImGui::PushStyleColor(ImGuiCol_Button, base);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, mixColour(base, IM_COL32(255, 255, 255, 255), 0.15f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, mixColour(base, IM_COL32(0, 0, 0, 255), 0.15f));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, 255));
        const char* label = !active ? "Start projection" : "Stop projection";
        if (ImGui::Button(label, liveCompact ? ImVec2(0.0f, 0.0f) : ImVec2(-1, ImGui::GetFrameHeight() * 1.6f))) {
            if (active && onStopProjection) {
                onStopProjection();
            } else if (!active && onStartProjection) {
                onStartProjection();
            }
        }
        ImGui::PopStyleColor(4);
        if (ImGui::IsItemHovered()) {
            tooltip("Opens a clean window with just the picture of this project -- no panels -- for a projector or a "
                    "second screen. Esc in the projection window, closing it, or Stop ends it. To project a live "
                    "scene, pick it under Scene, below, first.");
        }
        if (machine != nullptr) {
            auto& pj = machine->projection;
            bool changed = false;
            const app::ProjectionDisplayChoice choice = app::chooseProjectionDisplay(liveDisplays_, pj.display);
            // The display: Automatic, every connected display, and the remembered one if it is missing.
            std::vector<std::string> labels;
            const app::ProjectionDisplayChoice automatic = app::chooseProjectionDisplay(liveDisplays_, {});
            labels.push_back(automatic.name.empty() ? std::string("Automatic")
                                                    : "Automatic (" + automatic.name + ")");
            int current = 0;
            for (std::size_t i = 0; i < liveDisplays_.size(); ++i) {
                const auto& d = liveDisplays_[i];
                labels.push_back(d.name + "  " + std::to_string(d.width) + "x" + std::to_string(d.height) +
                                 (d.primary ? "  (this screen)" : ""));
                if (!pj.display.empty() && d.name == pj.display) {
                    current = static_cast<int>(i) + 1;
                }
            }
            const bool missing = !pj.display.empty() && current == 0;
            if (missing) {
                labels.push_back(pj.display + "  (not connected)");
                current = static_cast<int>(labels.size()) - 1;
            }
            std::vector<const char*> names;
            for (const auto& l : labels) {
                names.push_back(l.c_str());
            }
            ImGui::SetNextItemWidth(widthBesideLabel("Display"));
            if (ImGui::Combo("Display", &current, names.data(), static_cast<int>(names.size()))) {
                if (current == 0) {
                    pj.display.clear();
                    pj.fullscreen.reset(); // automatic: fullscreen exactly when it is not this screen
                    changed = true;
                } else if (current <= static_cast<int>(liveDisplays_.size())) {
                    const auto& d = liveDisplays_[static_cast<std::size_t>(current - 1)];
                    pj.display = d.name;
                    pj.fullscreen = !d.primary; // a projector fills; this screen gets a window
                    changed = true;
                }
            }
            if (ImGui::IsItemHovered()) {
                tooltip("Where the projection opens. Automatic is the first display that is not this screen, or "
                        "this screen when there is only one. Remembered on this Mac, by name.");
            }
            bool fullscreen = app::projectionFullscreen(pj, choice);
            if (ImGui::Checkbox("Fullscreen", &fullscreen)) {
                pj.fullscreen = fullscreen;
                changed = true;
            }
            ImGui::SameLine();
            {
                static const char* sizes[] = {"Auto size", "1920 x 1080", "1280 x 720", "960 x 540"};
                static const std::uint32_t widths[] = {0, 1920, 1280, 960};
                static const std::uint32_t heights[] = {0, 1080, 720, 540};
                int size = 0;
                for (int i = 1; i < 4; ++i) {
                    if (pj.windowWidth == widths[i] && pj.windowHeight == heights[i]) {
                        size = i;
                    }
                }
                ImGui::BeginDisabled(fullscreen);
                ImGui::SetNextItemWidth(120);
                if (ImGui::Combo("##projection-size", &size, sizes, 4)) {
                    pj.windowWidth = widths[size];
                    pj.windowHeight = heights[size];
                    changed = true;
                }
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    tooltip("The window's size when not fullscreen, in points. Automatic: the display's size on another display, "
                            "half of it on this screen. Fullscreen always fills the display.");
                }
            }
            ImGui::SameLine();
            {
                static const char* scalings[] = {"Fit", "Fill", "Stretch"};
                int scaling = static_cast<int>(pj.scaling);
                ImGui::SetNextItemWidth(-1);
                if (ImGui::Combo("##projection-scaling", &scaling, scalings, 3)) {
                    pj.scaling = static_cast<app::ProjectionScaling>(scaling);
                    changed = true;
                }
                if (ImGui::IsItemHovered()) {
                    tooltip("When the screen's shape is not the picture's. Fit: the whole picture, black bars. Fill: "
                            "the screen full, the picture's edges cut. Stretch: distorted to fill. For a picture "
                            "that fills a 16:9 projector exactly, put the canvas in Output Frame mode.");
                }
            }
            if (missing) {
                ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "%s is not connected: projecting on %s",
                                   pj.display.c_str(), choice.name.empty() ? "the default display" : choice.name.c_str());
            }
            if (changed && onProjectionSettingsChanged) {
                onProjectionSettingsChanged();
            }
        }
        if (!projection.status.empty()) {
            ImGui::TextWrapped("%s", projection.status.c_str());
        }
    }
}

void ControlPanel::drawLiveQuality(app::Engine& engine) {
    [[maybe_unused]] app::AppSettings* machine = settings.settings;
    [[maybe_unused]] const bool on = engine.liveSonic();
    [[maybe_unused]] const auto st = engine.liveSonicStatus();
    // ---- live quality (ADR-1087): what the frame is doing to hold the target, and the two choices ----
    if (liveQuality.available) {
        const auto& q = liveQuality;
        if (!liveCompact) {
            ImGui::TextDisabled("LIVE QUALITY");
        }
        if (machine != nullptr) {
            // The choice and its order are Perform's monitor's too (ui/studio/perform_monitor.hpp).
            static const char* levels[studio::kRungChoices] = {studio::rungChoiceLabel(0), studio::rungChoiceLabel(1),
                                                               studio::rungChoiceLabel(2), studio::rungChoiceLabel(3),
                                                               studio::rungChoiceLabel(4), studio::rungChoiceLabel(5)};
            int current = static_cast<int>(studio::rungChoiceIndex(machine->liveQualityPinned));
            ImGui::BeginDisabled(q.qualityFromCommandLine);
            ImGui::SetNextItemWidth(120);
            if (ImGui::Combo("Quality", &current, levels, 6)) {
                machine->liveQualityPinned = studio::rungFromChoice(static_cast<std::size_t>(current));
                if (onLiveQualityChanged) {
                    onLiveQualityChanged();
                }
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                tooltip(q.qualityFromCommandLine
                            ? "Set on the command line for this run (--live-quality or --adaptive-scale)."
                            : "Auto lowers the picture's quality step by step when the GPU cannot hold the target, and "
                              "raises it again once the frame has fitted comfortably for a while. Ultra .. Emergency "
                              "hold that level whatever it costs. Never affects a render.");
            }
            sameLineIfFits(90.0f, "Target");
            char target[32];
            std::snprintf(target, sizeof(target), "%d fps", machine->liveTargetFps);
            ImGui::BeginDisabled(q.targetFromCommandLine);
            ImGui::SetNextItemWidth(90);
            if (ImGui::BeginCombo("Target", target)) {
                for (const int fps : app::kLiveTargetChoices) {
                    char label[16];
                    std::snprintf(label, sizeof(label), "%d fps", fps);
                    if (ImGui::Selectable(label, fps == machine->liveTargetFps)) {
                        machine->liveTargetFps = fps;
                        if (onLiveQualityChanged) {
                            onLiveQualityChanged();
                        }
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                tooltip(q.targetFromCommandLine
                            ? "Set on the command line for this run (--live-target)."
                            : "The frame rate the live picture is held to. The GPU budget is that frame minus 12%% "
                              "headroom. Your choice, not the display's refresh rate: 60 on a 120 Hz screen is fine.");
            }
            // ADR-1107: next to Target, because it is about how the target is held.
            sameLineIfFits(ImGui::GetFrameHeight(), "Cap at target");
            if (ImGui::Checkbox("Cap at target", &machine->liveFrameCap) && settings.onChanged) {
                settings.onChanged();
            }
            if (ImGui::IsItemHovered()) {
                tooltip("Present frames at the target rate, on a whole number of the display's refreshes (60 on a "
                        "120 Hz screen: every second refresh), rather than as fast as the GPU allows. A steady 60 "
                        "looks smoother than frames alternating 9 and 25 ms. Off: as fast as possible. Never "
                        "affects a render (ADR-1107).\n\nWith the cap on, Auto goes by missed frames rather than the "
                        "GPU time: the GPU slows its clock into the idle part of each frame, so its time reads close "
                        "to the budget at any level. Frames missing their deadline lower the level; a few seconds "
                        "with none tries the level above, and keeps it only if it holds (ADR-1362).");
            }
        }
        ImGui::Text("Now: %s%s  scale %.2f  %ux%u into %ux%u", q.level.c_str(), q.automatic ? " (auto)" : "",
                    static_cast<double>(q.renderScale), q.internalWidth, q.internalHeight, q.outputWidth,
                    q.outputHeight);
        if (ImGui::IsItemHovered()) {
            tooltipUnformatted(("This project gives up " + q.strategy +
                     (q.strategyStated ? std::string(" (live.qualityStrategy in the project file).")
                                       : std::string(" (the default; a project can say otherwise with live.qualityStrategy)."))
                     + " Quality changes this session: " + std::to_string(q.transitions) + ".").c_str());
        }
        // ADR-1362: capped, the GPU time is clock-scaled (it fills the idle part of the frame), so it is shown but not
        // flagged; the frames that missed their deadline are what Auto acts on, and what is flagged.
        const bool gpuOver = !q.paced && q.gpuMs > q.budgetMs;
        if (q.gpuMs >= 0.0) {
            ImGui::TextColored(gpuOver ? ImVec4(1.0f, 0.6f, 0.3f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_Text),
                               "GPU %.1f ms of %.1f ms budget", q.gpuMs, q.budgetMs);
        } else {
            ImGui::Text("GPU -- of %.1f ms budget", q.budgetMs);
        }
        if (q.paced && ImGui::IsItemHovered()) {
            tooltip("Capped at the target, the GPU clocks down into the idle part of each frame, so this reads close "
                    "to the budget whether or not the level has room. Auto goes by missed frames instead (ADR-1362).");
        }
        if (q.paced) {
            ImGui::SameLine();
            ImGui::TextColored(q.recentMisses > 0 ? ImVec4(1.0f, 0.6f, 0.3f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_Text),
                               "  missed %d", q.recentMisses);
            if (ImGui::IsItemHovered()) {
                tooltip("Frames in the last few seconds at this level that took a display refresh longer than the "
                        "target allows (ADR-1362).");
            }
        }
        ImGui::SameLine();
        ImGui::Text("  CPU %.1f ms", q.cpuMs >= 0.0 ? q.cpuMs : 0.0);
        // ADR-1600: the drop reason.
        if (!q.lastDrop.empty()) {
            ImGui::TextWrapped("Last drop: %s", q.lastDrop.c_str());
            if (ImGui::IsItemHovered()) {
                tooltipUnformatted(("Why Auto last lowered the level (" + std::to_string(q.drops) +
                         " drop(s) this session): the frames that missed their deadline in the window that decided "
                         "it, and the GPU pass whose median grew the most at the level it left -- its recent frames "
                         "against the level's earlier ones. \"No pass grew\" means the misses were not the GPU's "
                         "content (ADR-1600).").c_str());
            }
        }
        // ---- ADR-1099..1103: the project's choices, and every lever as the frame uses it ----
        {
            static const char* profiles[] = {"Quality", "Balanced", "Performance"};
            int profile = q.profile == "BALANCED" ? 1 : q.profile == "PERFORMANCE" ? 2 : 0;
            ImGui::SetNextItemWidth(120);
            if (ImGui::Combo("Profile", &profile, profiles, 3) && onSetLiveProfile) {
                onSetLiveProfile(profile);
            }
            if (ImGui::IsItemHovered()) {
                tooltip("The ceiling the live levels work under, saved with the project. Quality: the picture as set.\n"
                        "Balanced: small and far things stop casting shadows and far particles stop, fog at half\n"
                        "resolution at most. Performance: also 85%% resolution, quarter fog, two shadow cascades,\n"
                        "half the motion-blur and depth-of-field taps, fewer particles, coarser detail sooner.\n"
                        "Heroes are never reduced by these.");
            }
            sameLineIfFits(110.0f, "Lowest");
            static const char* minimums[] = {"Ultra", "High", "Medium", "Low", "Emergency"};
            int minimum = 4;
            for (int k = 0; k < 5; ++k) {
                if (q.minimumLevel == minimums[k]) {
                    minimum = k;
                }
            }
            ImGui::SetNextItemWidth(110);
            if (ImGui::Combo("Lowest", &minimum, minimums, 5) && onSetLiveMinimum) {
                onSetLiveMinimum(minimum);
            }
            if (ImGui::IsItemHovered()) {
                tooltip("The lowest level Auto may go to, saved with the project. If the frame is still over the\n"
                        "budget there, the panel says LIVE TARGET UNSUSTAINABLE instead of going lower.");
            }
            if (onSaveLiveProfile) {
                sameLineIfFits(ImGui::CalcTextSize("Save live profile").x + ImGui::GetStyle().FramePadding.x * 2.0f,
                               nullptr);
                if (ImGui::Button("Save live profile")) {
                    onSaveLiveProfile();
                }
                if (ImGui::IsItemHovered()) {
                    tooltip("Writes this target, profile, lowest level and the project's strategy into the project's\n"
                            "live settings, so the project opens with them. The scene itself is not changed.");
                }
            }
            if (q.unsustainable && q.paced) {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.3f, 1.0f),
                                   "LIVE TARGET UNSUSTAINABLE: at the lowest level (%s) and still missing frames.",
                                   q.minimumLevel.c_str());
            } else if (q.unsustainable) {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.3f, 1.0f),
                                   "LIVE TARGET UNSUSTAINABLE: at the lowest level (%s) and still %.1f ms over %.1f ms.",
                                   q.minimumLevel.c_str(), q.gpuMs, q.budgetMs);
            }
            if (!q.priority.empty()) {
                ImGui::TextDisabled("Gives up, in order: %s", q.priority.c_str());
            }
            if (!q.overrides.empty()) {
                ImGui::TextDisabled("Optimize limits in this project: %s", q.overrides.c_str());
            }
            if (ImGui::TreeNode("Levers now")) {
                const auto& s = q.quality;
                ImGui::Text("Resolution %.0f%%", static_cast<double>(s.renderScale) * 100.0);
                ImGui::Text("Fog %.0f%% resolution, %.0f%% steps", static_cast<double>(s.volumeResolutionScale) * 100.0,
                            static_cast<double>(s.volumeStepScale) * 100.0);
                ImGui::Text("Shadows %u cascades, %u px maps, %s; small casters under %.0f px skipped", s.cascadeCount,
                            s.shadowResolution, s.softShadows ? "soft" : "plain", static_cast<double>(s.shadowCasterMinPixels));
                // ADR-1165
                ImGui::Text("Raymarched SDF shadows at %s of the map", s.sdfShadowScale <= 1   ? "the resolution"
                                                                       : s.sdfShadowScale == 2 ? "half"
                                                                                               : "a quarter");
                ImGui::Text("Motion blur %s, depth of field %s, effect taps %.0f%%", s.motionBlur ? "on" : "off",
                            s.depthOfField ? "on" : "off", static_cast<double>(s.postEffectQuality) * 100.0);
                ImGui::Text("Detail: LOD bias %.2f, draw distance %.0f%%", static_cast<double>(s.lodBias),
                            static_cast<double>(s.drawDistanceScale) * 100.0);
                ImGui::Text("Particles %.0f%%, far emitters %s", static_cast<double>(s.particleSpawnScale) * 100.0,
                            s.particleCullDistance > 0.0f ? (std::to_string(static_cast<int>(s.particleCullDistance)) + " m").c_str()
                                                          : "kept");
                if (q.reverts > 0) {
                    ImGui::TextDisabled("%llu raise(s) undone because the frames after them did not hold",
                                        static_cast<unsigned long long>(q.reverts));
                }
                ImGui::TreePop();
            }
        }
        // The CPU is diagnosed, never acted on (§8): no level of quality makes the main thread faster.
        if (q.cpuOverFrame) {
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f),
                               "The CPU alone (%.1f ms) is longer than a %.0f fps frame: lowering quality cannot reach it.",
                               q.cpuMs, q.targetFps);
        } else if (q.atBottomOver) {
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), q.paced ? "At the lowest quality and still missing frames."
                                                                        : "At the lowest quality and still over the budget.");
        }
        ImGui::Separator();
    }

    ImGui::TextDisabled("LIVE SONIC INPUT");
    bool enabled = on;
    if (ImGui::Checkbox("Enabled", &enabled)) {
        if (auto r = engine.setLiveSonic(enabled); !r) {
            status_ = r.error().message;
        }
    }
    if (ImGui::IsItemHovered()) {
        tooltip("MIDI notes and the audio input drive the Sonic Character (sonic.*, timbre.*) and the musical "
                "context (notes.*) in place of the project's MIDI file and audio. Off: nothing live runs.");
    }
}

void ControlPanel::drawLiveAudio(app::Engine& engine) {
    [[maybe_unused]] app::AppSettings* machine = settings.settings;
    [[maybe_unused]] const bool on = engine.liveSonic();
    [[maybe_unused]] const auto st = engine.liveSonicStatus();
    // ---- audio ----
    {
        std::vector<const char*> names;
        names.push_back("(none)");
        int current = 0;
        const std::string openName = engine.audioInput() != nullptr ? engine.audioInput()->deviceName() : std::string();
        // Each device with its channel count, so an interface with more than two inputs says so before it is opened.
        std::vector<std::string> labels;
        labels.reserve(liveAudioDevices_.size());
        for (const auto& d : liveAudioDevices_) {
            labels.push_back(d.channels() > 0 ? d.name + "  (" + std::to_string(d.channels()) + " in)" : d.name);
        }
        for (std::size_t i = 0; i < liveAudioDevices_.size(); ++i) {
            names.push_back(labels[i].c_str());
            if (!openName.empty() && liveAudioDevices_[i].name == openName) {
                current = static_cast<int>(i) + 1;
            }
        }
        // An open input the list does not hold (disconnected, or the benchmark's synthetic one) is still what is open.
        if (!openName.empty() && current == 0) {
            names.push_back(openName.c_str());
            current = static_cast<int>(names.size()) - 1;
        }
        ImGui::TextUnformatted("Audio input");
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##live-audio", &current, names.data(), static_cast<int>(names.size())) && onLiveAudioInput) {
            // By id (Core Audio's UID: two devices with similar names stay two), the name where there is none.
            if (current == 0) {
                onLiveAudioInput(std::string());
            } else if (static_cast<std::size_t>(current - 1) < liveAudioDevices_.size()) {
                const auto& chosen = liveAudioDevices_[static_cast<std::size_t>(current - 1)];
                onLiveAudioInput(chosen.id.empty() ? chosen.name : chosen.id);
            }
        }
        light(st.audioReceiving, st.audioReceiving ? "Audio receiving" : "Audio: no signal");
        ImGui::SameLine();
        const float level = std::clamp((st.audioLevelDb + 60.0f) / 60.0f, 0.0f, 1.0f);
        char text[32];
        std::snprintf(text, sizeof text, "%.0f dBFS", static_cast<double>(std::max(st.audioLevelDb, -120.0f)));
        ImGui::ProgressBar(on ? level : 0.0f, ImVec2(-1, 0), text);
        if (engine.audioInput() != nullptr) {
            ImGui::TextDisabled("%s, %u Hz", openName.c_str(), engine.audioInput()->sampleRate());
            drawLiveInputs(engine);
        } else if (engine.runner() != nullptr) {
            ImGui::TextDisabled("no input device: listening to the playing audio file");
        } else {
            ImGui::TextDisabled("choose the input your synth is connected to");
        }
        if (auto* gain = engine.params().find("audio/inputGain")) {
            // The input gain, shown in dB: the Sonic Character reads levels on fixed dB ranges, so a quiet interface
            // channel reads as a quiet sound to it until it is brought up here. The response levels
            // read against the music's own loudness (ADR-1510) and need it only to clear the gate.
            const float linear = std::max(gain->baseComponent(0), 1e-4f);
            float db = 20.0f * std::log10(linear);
            ImGui::SetNextItemWidth(widthBesideLabel("Input gain"));
            if (ImGui::SliderFloat("Input gain", &db, -24.0f, 18.0f, "%+.1f dB")) {
                engine.setAuthoredBaseWithoutUndo(*gain, 0, std::clamp(std::pow(10.0f, db / 20.0f), 0.0f, 8.0f));
            }
            if (ImGui::IsItemHovered()) {
                tooltip("The input gain before analysis (audio/inputGain). Aim for the level meter to peak "
                        "around -12 dBFS when you play hard: the Sonic Character reads fixed levels. "
                        "The Response levels follow the music's own loudness, so they only need it above -60 dBFS.");
            }
        }
    }
}

void ControlPanel::drawLiveMidi(app::Engine& engine) {
    [[maybe_unused]] app::AppSettings* machine = settings.settings;
    [[maybe_unused]] const bool on = engine.liveSonic();
    [[maybe_unused]] const auto st = engine.liveSonicStatus();
    // ---- MIDI ----
    {
        auto& hub = engine.control();
        const std::string filter = hub.map().midiFilter.empty() ? "*" : hub.map().midiFilter;
        std::vector<const char*> names;
        names.push_back("All MIDI inputs");
        int current = 0;
        for (std::size_t i = 0; i < liveMidiDevices_.size(); ++i) {
            names.push_back(liveMidiDevices_[i].name.c_str());
            if (filter != "*" && liveMidiDevices_[i].name == filter) {
                current = static_cast<int>(i) + 1;
            }
        }
        ImGui::TextUnformatted("MIDI input");
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##live-midi", &current, names.data(), static_cast<int>(names.size()))) {
            const std::string chosen =
                current == 0 ? std::string("*") : liveMidiDevices_[static_cast<std::size_t>(current - 1)].name;
            hub.map().midiEnabled = true;
            hub.map().midiFilter = chosen;
            hub.applyIo();
            if (onLiveMidiInput) {
                onLiveMidiInput(chosen);
            }
        }
        light(st.midiReceiving, st.midiReceiving ? "MIDI receiving" : "MIDI: nothing received");
        ImGui::SameLine();
        if (st.lastKey >= 0) {
            ImGui::TextDisabled("last %s vel %.2f ch %d   held %d   notes %llu",
                                sonic::pitchName(static_cast<float>(st.lastKey)).c_str(),
                                static_cast<double>(st.lastVelocity), st.lastChannel + 1, st.held,
                                static_cast<unsigned long long>(st.notes));
        } else {
            ImGui::TextDisabled("no notes yet");
        }
        const auto hubStatus = hub.status();
        if (!hubStatus.midiOpen) {
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "MIDI closed%s%s",
                               hubStatus.midiError.empty() ? "" : ": ", hubStatus.midiError.c_str());
        } else if (liveMidiDevices_.empty()) {
            ImGui::TextDisabled("no MIDI device found: plug the keyboard in (it connects on arrival)");
        } else {
            ImGui::TextDisabled("%zu source(s) connected", hubStatus.midiSources.size());
        }
    }
}

void ControlPanel::drawLiveFeel(app::Engine& engine) {
    [[maybe_unused]] app::AppSettings* machine = settings.settings;
    [[maybe_unused]] const bool on = engine.liveSonic();
    [[maybe_unused]] const auto st = engine.liveSonicStatus();
    // ---- feel and picture ----
    {
        float smoothing = engine.liveSonicSmoothing();
        ImGui::SetNextItemWidth(widthBesideLabel("Smoothing"));
        if (ImGui::SliderFloat("Smoothing", &smoothing, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_Logarithmic) &&
            onLiveSmoothing) {
            onLiveSmoothing(smoothing);
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Scales how fast the Sonic Character follows the sound: below 1 snappier, above 1 calmer. "
                    "1 is the project's own tuning.");
        }
        if (machine != nullptr) {
            const char* modes[] = {"Off", "FXAA"};
            int mode = machine->liveAntialias ? 1 : 0;
            ImGui::SetNextItemWidth(widthBesideLabel("Anti-aliasing"));
            if (ImGui::Combo("Anti-aliasing", &mode, modes, 2)) {
                machine->liveAntialias = mode == 1;
                if (settings.onChanged) {
                    settings.onChanged();
                }
            }
            if (ImGui::IsItemHovered()) {
                tooltip("The live viewport's edge antialiasing (ADR-1024), the same setting as Settings > "
                        "Rendering. Settings also has \"Lowest scale\", which keeps thin geometry intact.");
            }
        }
    }
}

void ControlPanel::drawLive(app::Engine& engine) {
    if (engine.mode() != app::EngineMode::Live) {
        ImGui::TextDisabled("Live input is for the live editor.");
        return;
    }
    refreshLiveDevices();
    [[maybe_unused]] app::AppSettings* machine = settings.settings;
    const bool on = engine.liveSonic();
    const auto st = engine.liveSonicStatus();

    // ---- projection (ADR-1026): first, because it is the one thing done in front of an audience ----
    drawLiveProjection(engine);
    ImGui::Separator();

    // ---- live quality (ADR-1087): what the frame is doing to hold the target, and the two choices ----
    drawLiveQuality(engine);
    ImGui::Separator();

    // ---- ADR-1063: the scenes, stepped through while playing ----
    if (!liveScenes.empty() && onLiveScene) {
        ImGui::TextUnformatted("Scene");
        if (ImGui::ArrowButton("##scene-prev", ImGuiDir_Left)) {
            onLiveScene(liveSceneCurrent < 0 ? static_cast<int>(liveScenes.size()) - 1
                                             : (liveSceneCurrent + static_cast<int>(liveScenes.size()) - 1) %
                                                   static_cast<int>(liveScenes.size()));
        }
        ImGui::SameLine();
        std::vector<const char*> names;
        for (const std::string& n : liveScenes) {
            names.push_back(n.c_str());
        }
        int current = liveSceneCurrent;
        ImGui::SetNextItemWidth(-ImGui::GetFrameHeight() - ImGui::GetStyle().ItemSpacing.x);
        const char* preview = current >= 0 ? names[static_cast<std::size_t>(current)] : "(not a live scene)";
        if (ImGui::BeginCombo("##scene", preview, ImGuiComboFlags_HeightLargest)) {
            // ADR-1341: every live scene, under its family's heading (Sonic Garden, Astral Forge, Sonic VFX, ...).
            const std::string* family = nullptr;
            for (int i = 0; i < static_cast<int>(names.size()); ++i) {
                const auto at = static_cast<std::size_t>(i);
                if (at < liveSceneFamilies.size() && (family == nullptr || *family != liveSceneFamilies[at])) {
                    family = &liveSceneFamilies[at];
                    ImGui::SeparatorText(family->c_str());
                }
                ImGui::PushID(i);
                if (ImGui::Selectable(names[at], i == current)) {
                    onLiveScene(i);
                }
                if (i == current && ImGui::IsWindowAppearing()) {
                    ImGui::SetScrollHereY();
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::ArrowButton("##scene-next", ImGuiDir_Right)) {
            onLiveScene(liveSceneCurrent < 0 ? 0 : (liveSceneCurrent + 1) % static_cast<int>(liveScenes.size()));
        }
        ImGui::TextDisabled("PageUp / PageDown, or a MIDI program change (program n = scene n)");
        ImGui::Separator();
    }

    // ---- audio ----
    drawLiveAudio(engine);
    ImGui::Separator();

    // ---- ADR-1062: the response (how the world answers), not an audio-engineering panel ----
    if (engine.params().find("sonic/response/sensitivity") != nullptr) {
        ImGui::TextUnformatted("Response");
        const auto slider = [&](const char* path, const char* label, float lo, float hi, const char* format,
                                ImGuiSliderFlags flags, const char* help) {
            auto* p = engine.params().find(path);
            if (p == nullptr) {
                return;
            }
            float v = p->baseComponent(0);
            ImGui::SetNextItemWidth(widthBesideLabel(label));
            if (ImGui::SliderFloat(label, &v, lo, hi, format, flags)) {
                engine.setAuthoredBaseWithoutUndo(*p, 0, std::clamp(v, lo, hi));
            }
            if (ImGui::IsItemHovered()) {
                tooltip("%s", help);
            }
        };
        slider("sonic/response/sensitivity", "Sensitivity", 0.0f, 1.0f, "%.2f", 0,
               "How readily the world answers: lowers the floor quiet sounds must clear and lifts small values, "
               "without pushing loud ones past full. The levels are read against the music's own recent loudness, "
               "so at 0.5 the body of a track sits mid-range and a breakdown reads low. Moves both Transients and "
               "Sustain.");
        slider("sonic/response/transient", "Transients", 0.0f, 1.0f, "%.2f", 0,
               "How strongly attacks move the world: the hit signals and MIDI notes. 0 turns every hit off.");
        slider("sonic/response/sustain", "Sustain", 0.0f, 1.0f, "%.2f", 0,
               "How strongly held sound moves the world: bass, level, sustained energy. 0 turns them off.");
        slider("sonic/response/attack", "Attack", 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_Logarithmic,
               "How quickly a response appears (a multiplier on every attack time).");
        slider("sonic/response/release", "Release", 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_Logarithmic,
               "How long a response lingers: the feel. A multiplier on every release and decay time.");
        // ADR-1530: no hit meters here. A drum source's kick / snare / hat are its own signals: which input is the drums is
        // the Inputs table's per-source Role (ADR-1630).
        if (ImGui::Button("Reset response")) {
            for (const char* path : {"sonic/response/sensitivity", "sonic/response/transient", "sonic/response/sustain",
                                     "sonic/response/attack", "sonic/response/release"}) {
                if (auto* p = engine.params().find(path)) {
                    engine.resetAuthoredToDefaultWithoutUndo(*p);
                }
            }
        }
        ImGui::Separator();
    }

    // ---- MIDI ----
    drawLiveMidi(engine);
    ImGui::Separator();

    // ---- feel and picture ----
    drawLiveFeel(engine);
    ImGui::Separator();

    // ---- what it costs and how late it is ----
    if (on) {
        ImGui::TextDisabled("MIDI -> frame %.1f ms   audio analysis -> frame %.1f ms", st.midiToFrameMs,
                            st.snapshotToFrameMs);
        ImGui::TextDisabled("timbre %.0f us/frame on the analysis thread   %llu frames   %llu dropped",
                            st.timbreMicros, static_cast<unsigned long long>(st.audioFrames),
                            static_cast<unsigned long long>(st.audioDropped));
    } else {
        ImGui::TextDisabled("Enable to play. The Analysis panel's Sonic section shows the character live.");
    }
}

} // namespace avgen::ui
