// The Analysis panel (ControlPanel's): what the song is doing now, as numbers and pictures, and what a live project's
// sonic character reads from it.

#include "ui/control_panel.hpp"

#include "app/engine.hpp"
#include "sonic/sonic_runtime.hpp"
#include "ui/help_panel.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/plot_look.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <implot.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace avgen::ui {

namespace {

struct RowValue {
    const char* name;
    float value;
};

constexpr std::size_t kBandHistory = 240;
constexpr std::array<const char*, 5> kBandNames{"Bass", "Low mid", "Mid", "High mid", "Treble"};

// A card with one plot in it: no legend, no menus, the height of the others beside it.
template <typename Draw>
void plotCard(const char* title, std::string state, float height, ImPlotFlags flags, const Draw& draw) {
    if (kit::beginCard({.id = title, .title = title, .state = {.text = std::move(state)}})) {
        const kit::PlotLook look;
        if (ImPlot::BeginPlot((std::string("##") + title).c_str(), ImVec2(-1.0f, height), ImPlotFlags_NoTitle | ImPlotFlags_NoMenus | flags)) {
            draw();
            ImPlot::EndPlot();
        }
    }
    kit::endCard();
}

} // namespace

void ControlPanel::drawAnalysis(app::Engine& engine) {
    const auto& frame = engine.latestFrame();
    const bool have = engine.hasFrame();

    // Band history ring
    for (std::size_t b = 0; b < 5; ++b) {
        if (bandHistory_[b].size() != kBandHistory) {
            bandHistory_[b].assign(kBandHistory, 0.0f);
        }
        bandHistory_[b][bandHistoryHead_] = have && b < frame.bandCount ? frame.bands[b] : 0.0f;
    }
    bandHistoryHead_ = (bandHistoryHead_ + 1) % kBandHistory;
    onsetFlash_ = have && frame.onset ? 1.0f : onsetFlash_ * 0.85f;

    const float wide = ImGui::GetContentRegionAvail().x;
    const int across = wide >= 900.0f ? 3 : wide >= 560.0f ? 2 : 1;
    static constexpr float kShares[] = {0.8f, 1.0f, 1.0f};
    const auto lastSeconds = [&] {
        plotCard("Last seconds", {}, 148.0f, ImPlotFlags_None, [&] {
            ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_Horizontal);
            ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations, ImPlotAxisFlags_Lock | ImPlotAxisFlags_NoTickLabels);
            ImPlot::SetupAxesLimits(0, static_cast<double>(kBandHistory), 0.0, 1.05, ImPlotCond_Always);
            plotY_.resize(kBandHistory);
            for (std::size_t b = 0; b < 5; ++b) {
                for (std::size_t i = 0; i < kBandHistory; ++i) {
                    plotY_[i] = bandHistory_[b][(bandHistoryHead_ + i) % kBandHistory];
                }
                ImPlot::PlotLine(kBandNames[b], plotY_.data(), static_cast<int>(kBandHistory));
            }
        });
    };
    if (kit::beginColumns("now", std::span(kShares, static_cast<std::size_t>(across)))) {
        if (kit::beginCard({.id = "Now", .title = "Now", .state = {.text = have ? "" : "Nothing playing"}})) {
            const RowValue rows[] = {{"Loudness", frame.rms}, {"Peak", frame.peak}, {"Change", frame.flux}, {"Onset", frame.onsetStrength}};
            for (const RowValue& r : rows) {
                const float v = have ? r.value : 0.0f;
                (void)kit::fieldRow(r.name);
                const bool hit = std::string_view(r.name) == "Onset" && onsetFlash_ > 0.3f; // a hit lights it up for a moment
                kit::meter(v, fmt::format("{:.3f}", v), hit ? kit::toneColour(kit::Tone::Warning) : 0);
            }
            kit::textRow("Brightness", have ? fmt::format("{:.0f} Hz", frame.centroidHz) : "0 Hz");
        }
        kit::endCard();
        if (across > 1) {
            kit::nextColumn();
        }
        if (kit::beginCard({.id = "Bands", .title = "Bands", .state = {.text = "Bass to treble"}})) {
            for (std::size_t b = 0; b < kBandNames.size(); ++b) {
                const float v = have && b < frame.bandCount ? frame.bands[b] : 0.0f;
                (void)kit::fieldRow(kBandNames[b]);
                kit::meter(v, fmt::format("{:.2f}", v));
            }
        }
        kit::endCard();
        if (across > 2) {
            kit::nextColumn();
        }
        if (across != 2) {
            lastSeconds();
        }
        kit::endColumns();
    }
    if (across == 2) { // the whole width, and no hole under "Now"
        lastSeconds();
    }

    plotCard("Spectrum", "20 Hz to 20 kHz", 160.0f, ImPlotFlags_NoLegend, [&] {
        ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_None, ImPlotAxisFlags_Lock | ImPlotAxisFlags_NoTickLabels);
        ImPlot::SetupAxisScale(ImAxis_X1, ImPlotScale_Log10);
        const auto& cfg = engine.analyzerConfig();
        const double nyquist = cfg.sampleRate / 2.0;
        ImPlot::SetupAxesLimits(20.0, nyquist, 0.0, 1.0, ImPlotCond_Always);
        if (have && !frame.spectrum.empty()) {
            const std::size_t bins = frame.spectrum.size();
            plotX_.resize(bins);
            plotY_.resize(bins);
            for (std::size_t i = 0; i < bins; ++i) {
                plotX_[i] = static_cast<float>(i) * static_cast<float>(cfg.sampleRate) / static_cast<float>(cfg.windowSize);
                plotY_[i] = frame.spectrum[i];
            }
            ImPlot::PlotShaded("spectrum", plotX_.data() + 1, plotY_.data() + 1, static_cast<int>(bins - 1), 0.0);
            ImPlot::PlotLine("spectrum", plotX_.data() + 1, plotY_.data() + 1, static_cast<int>(bins - 1));
        }
    });

    drawSonic(engine);

    // A window of the decoded file around the play-head.
    plotCard("Waveform", "0.2 s", 120.0f, ImPlotFlags_NoLegend, [&] {
        ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations, ImPlotAxisFlags_Lock | ImPlotAxisFlags_NoTickLabels);
        constexpr int kPoints = 1024;
        ImPlot::SetupAxesLimits(0, kPoints, -1.0, 1.0, ImPlotCond_Always);
        if (auto file = engine.audioFile()) {
            const auto mono = file->mono();
            const double centre = engine.positionSeconds() * file->sampleRate();
            const double span = file->sampleRate() * 0.2; // 200 ms window
            waveform_.resize(kPoints);
            for (int i = 0; i < kPoints; ++i) {
                const double t = centre - span * 0.5 + span * static_cast<double>(i) / kPoints;
                const auto idx = static_cast<long long>(t);
                waveform_[static_cast<std::size_t>(i)] =
                    idx >= 0 && idx < static_cast<long long>(mono.size()) ? mono[static_cast<std::size_t>(idx)] : 0.0f;
            }
            ImPlot::PlotLine("wave", waveform_.data(), kPoints);
        }
    });
}

// ADR-1020 (brief §24): the Sonic Character's medium tier as bars (the slow tier as a tick on each), the musical context
// in numbers, and the interpreter's visual signals. Shown only when the project has a `sonic` block; everything here is
// also on the bus and in `--sonic-trace`.
void ControlPanel::drawSonic(app::Engine& engine) {
    const sonic::SonicSetup* setup = engine.activeSonicSetup();
    if (setup == nullptr) {
        return;
    }
    if (!kit::beginCard({.id = "Sound character", .title = "Sound character"})) {
        kit::endCard();
        return;
    }
    const sonic::SonicRuntime& rt = engine.sonicRuntime();
    const bool heard = engine.isPlaying() || engine.liveSonic(); // stopped, the meters fall to empty
    const auto bar = [&](const char* label, float medium, float slow, bool instant = false) {
        (void)kit::fieldRow(kit::readableLabel(label, label));
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float length = ImGui::CalcItemWidth() - kit::metrics().numberField - kit::metrics().itemSpacingX;
        float shown = std::clamp(medium, 0.0f, 1.0f);
        float number = medium;
        if (!instant) { // ADR-3445
            kit::Meter& m = sonicMeters_[label];
            m.step(heard ? shown : 0.0f, static_cast<double>(ImGui::GetIO().DeltaTime), kit::kMeterFallPerSecond);
            shown = static_cast<float>(m.value);
            number = static_cast<float>(m.number);
        }
        kit::meter(shown, fmt::format("{:.2f}", number));
        if (!instant) { // where it usually is
            const float middle = at.y + ImGui::GetFrameHeight() * 0.5f;
            const float x = at.x + std::clamp(slow, 0.0f, 1.0f) * std::max(16.0f, length);
            ImGui::GetWindowDrawList()->AddLine(ImVec2(x, middle - 7.0f), ImVec2(x, middle + 7.0f), ImGui::GetColorU32(palette().warning), 2.0f);
            kit::rowTip("The bar: how it is now. The mark: how it has been for a while.");
        }
    };
    for (std::size_t i = 0; i < sonic::kDimensionCount; ++i) {
        bar(sonic::dimensionName(static_cast<sonic::Dimension>(i)), rt.medium()[i], rt.slow()[i]);
    }
    if (kit::cardPart("The sound itself", "The sound itself")) {
        const sonic::TimbreFeatures& t = rt.timbre();
        kit::textRow("Loudness", fmt::format("{:.0f} dB", t.loudnessDb));
        kit::textRow("Pitch", fmt::format("{:.0f} Hz", t.f0Hz));
        kit::textRow("In tune", fmt::format("{:.2f}", t.harmonicity));
        kit::textRow("Bell-like", fmt::format("{:.2f}", t.inharmonicity));
        kit::textRow("Noise", fmt::format("{:.3f}", t.flatness));
        kit::textRow("Roughness", fmt::format("{:.3f}", t.dissonance));
        kit::textRow("Highest part", fmt::format("{:.0f} Hz", t.rolloffHz));
    }
    if (kit::cardPart("The notes", "The notes", {.text = engine.liveSonic() ? std::string("Live MIDI") : fmt::format("{} in the song", setup->notes.notes.size())}, true)) {
        const sonic::MusicalContext& c = rt.context();
        kit::textRow("Sounding", std::to_string(c.active));
        kit::textRow("Pitch", sonic::pitchName(c.pitch));
        kit::textRow("Range", fmt::format("{:.0f} half tones", c.range));
        kit::textRow("How hard", fmt::format("{:.2f}", c.velocity));
        kit::textRow("How many", fmt::format("{:.1f} /s", c.density));
        kit::textRow("Rhythm", fmt::format("{:.1f} /s, {:.2f} regular", c.rhythm, c.regularity));
        kit::textRow("Steps", fmt::format("{:.1f} half tones, going {:+.2f}", c.motion, c.direction));
        kit::textRow("Length", fmt::format("{:.2f} s, {:.2f} joined", c.duration, c.legato));
        kit::textRow("Chord", fmt::format("{:.2f}", c.chord));
        kit::textRow("Tension", fmt::format("{:.2f}", c.tension));
        kit::textRow("Repeats", fmt::format("{:.2f}", c.repetition));
        kit::textRow("Phrase", fmt::format("{:.2f}", c.phrase));
    }
    // The interpreter's outputs, whatever the project named them.
    const signals::SignalBus& bus = engine.signals();
    bool first = true;
    bool open = true;
    for (std::size_t i = 0; i < bus.size(); ++i) {
        const auto id = static_cast<signals::SignalId>(i);
        const std::string& name = bus.info(id).name;
        if (!name.starts_with("visual.")) {
            continue;
        }
        if (std::exchange(first, false)) {
            open = kit::cardPart("What it gives the picture", "What it gives the picture", {}, true);
        }
        if (open) {
            bar(name.c_str() + 7, bus.value(id), bus.value(id), bus.info(id).isEvent); // a pulse stays a pulse
        }
    }
    kit::endCard();
}

} // namespace avgen::ui
