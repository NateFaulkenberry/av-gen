#include "ui/transport_bar.hpp"

#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/widgets.hpp"

#include "app/transport.hpp"
#include "core/log.hpp"

#include <fmt/format.h>

#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <optional>
#include <string>

namespace avgen::ui {
namespace {

// One of the bar's marks; true when it was pressed. `lit`: what it stands for is on.
bool mark(const char* id, const char* glyph, const char* tip, ImU32 lit = 0) {
    const float side = kit::metrics().fieldHeight;
    return kit::iconButton(id, glyph, tip, session::Gate::ok(), lit != 0 ? lit : palette().text, ImVec2(side, side));
}

const char* const kRateNames[] = {"0.25x", "0.5x", "1x", "2x", "4x"};
constexpr double kRates[] = {0.25, 0.5, 1.0, 2.0, 4.0};

int rateIndex(double rate) {
    int best = 2;
    double bestDelta = 1e9;
    for (int i = 0; i < 5; ++i) {
        const double delta = std::abs(kRates[i] - rate);
        if (delta < bestDelta) {
            bestDelta = delta;
            best = i;
        }
    }
    return best;
}

} // namespace

std::string TransportBar::format(const app::TransportSnapshot& snapshot, double seconds) const {
    switch (format_) {
    case TimeFormat::Timecode:
        return app::formatTimecode(seconds, snapshot.frameRate);
    case TimeFormat::Frames: {
        char buffer[32];
        const double fps = snapshot.frameRate.fps();
        std::snprintf(buffer, sizeof(buffer), "%lld",
                      static_cast<long long>(fps > 0.0 ? std::floor(seconds * fps + 1e-9) : 0.0));
        return buffer;
    }
    case TimeFormat::Bars: {
        std::string bars =
            app::formatBarsBeats(seconds, snapshot.tempoBpm, snapshot.beatsPerBar, snapshot.barOriginSeconds);
        // Falls back rather than showing nothing: a piece with no analyzed tempo still has a time,
        // and an empty readout looks like a broken panel rather than an absent tempo.
        return bars.empty() ? app::formatClockTime(seconds) : bars;
    }
    case TimeFormat::Clock:
        break;
    }
    return app::formatClockTime(seconds);
}

void TransportBar::drawTransportButtons(app::Engine& engine, const app::TransportSnapshot& snapshot) {
    const bool playing = snapshot.playing();
    const auto next = [] { ImGui::SameLine(0.0f, 2.0f); };
    if (mark("##start", kit::icon::kToStart, "Return to start (Return)")) {
        engine.seekSeconds(engine.transport().playStartSeconds());
    }
    next();
    if (mark("##rew", kit::icon::kRewind, "Back one beat (Shift+Left)")) {
        engine.stepBeats(-1);
    }
    next();
    if (mark("##stepback", kit::icon::kStepBack, "Back one frame (Left)")) {
        engine.stepFrames(-1);
    }
    next();
    if (mark("##play", playing ? kit::icon::kPause : kit::icon::kPlay, playing ? "Pause (Space)" : "Play (Space)",
             playing ? palette().success : 0)) {
        engine.togglePlay();
    }
    next();
    if (mark("##stop", kit::icon::kStop, "Stop and return to the start")) {
        engine.stop();
    }
    next();
    if (mark("##stepfwd", kit::icon::kStepForward, "Forward one frame (Right)")) {
        engine.stepFrames(1);
    }
    next();
    if (mark("##ffwd", kit::icon::kFastForward, "Forward one beat (Shift+Right)")) {
        engine.stepBeats(1);
    }
    next();
    if (mark("##end", kit::icon::kToEnd, "Go to the end")) {
        engine.seekSeconds(engine.transport().playEndSeconds());
    }
}

void TransportBar::drawTimeDisplay(app::Engine& engine, const app::TransportSnapshot& snapshot) {
    // Clickable, cycling through the four ways of reading the same second. The position and the
    // duration always read the same way as each other, because a position in frames beside a
    // duration in minutes is two numbers that cannot be compared.
    const std::string position = format(snapshot, snapshot.positionSeconds);
    const std::string duration = format(snapshot, snapshot.durationSeconds);
    const std::string label = position + " / " + duration;
    {
        const kit::MonoScope mono;
        const float h = kit::metrics().fieldHeight;
        const float width = ImGui::CalcTextSize(label.c_str()).x + 8.0f;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##time", ImVec2(width, h))) {
            format_ = static_cast<TimeFormat>((static_cast<int>(format_) + 1) % 4);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::GetWindowDrawList()->AddRectFilled(at, ImVec2(at.x + width, at.y + h), palette().hover, kit::metrics().radiusFrame);
        }
        kit::textAt(ImGui::GetWindowDrawList(), at.x + 4.0f, at.y + h * 0.5f, label, palette().text);
    }
    if (ImGui::IsItemHovered()) {
        tooltip("%s. Click to change: seconds, timecode, frames, bars",
                snapshot.durationSeconds > 0.0 ? "Position and length" : "Position (this project has no stated length)");
    }
    static_cast<void>(engine);
}

void TransportBar::drawLoopControls(app::Engine& engine, const app::TransportSnapshot& snapshot) {
    app::Transport& transport = engine.transport();
    if (mark("##loop", kit::icon::kLoop, snapshot.loop.enabled ? "Playing the range over and over (L)" : "Play the range over and over (L)",
             snapshot.loop.enabled ? palette().accent : 0)) {
        transport.setLoopEnabled(!snapshot.loop.enabled);
        if (transport.loop().enabled && !transport.loop().usable() && snapshot.durationSeconds > 0.0) {
            // Turning the loop on with no range set would light a button that does nothing. A first
            // range over the whole piece is the one that is never wrong.
            transport.setLoop(app::TransportLoop{true, 0.0, snapshot.durationSeconds});
        }
    }
    if (!snapshot.loop.enabled) {
        return;
    }
    auto start = static_cast<float>(snapshot.loop.startSeconds);
    auto end = static_cast<float>(snapshot.loop.endSeconds);
    ImGui::SameLine(0.0f, 6.0f);
    const bool movedStart = kit::number("##loopstart", &start, 0.0f, 1e6f, "%.2f s", 74.0f, 0.05f);
    ImGui::SameLine(0.0f, 6.0f);
    kit::words("to");
    ImGui::SameLine(0.0f, 6.0f);
    const bool movedEnd = kit::number("##loopend", &end, 0.0f, 1e6f, "%.2f s", 74.0f, 0.05f);
    if (movedStart || movedEnd) {
        transport.setLoop(app::TransportLoop{true, static_cast<double>(start), static_cast<double>(end)});
    }
}

void TransportBar::draw(app::Engine& engine, bool compact) {
    const app::TransportSnapshot snapshot = engine.transport().snapshot();

    drawTransportButtons(engine, snapshot);
    ImGui::SameLine(0.0f, 10.0f);
    drawTimeDisplay(engine, snapshot);

    if (compact) {
        return;
    }

    ImGui::SameLine(0.0f, 10.0f);
    drawLoopControls(engine, snapshot);

    ImGui::SameLine(0.0f, 10.0f);
    ImGui::SetNextItemWidth(kit::comboWidth(kRateNames));
    int rate = rateIndex(snapshot.rate);
    if (kit::combo("##rate", &rate, kRateNames, IM_ARRAYSIZE(kRateNames))) {
        engine.transport().setRate(kRates[rate]);
    }
    if (ImGui::IsItemHovered()) {
        // Said plainly rather than hidden: `AudioPlayer` has no rate control, and a device left
        // running at 1x under a 2x transport drifts a second out every second. Silence is the honest
        // answer, and the user has to be told which one they are getting.
        tooltip("Playback speed.\nAudio plays at 1x only; at any other speed it is silent "
                          "and the picture runs alone.\nOffline renders are not affected.");
    }

    ImGui::SameLine(0.0f, 10.0f);
    kit::words(fmt::format("{:.6g} fps", snapshot.frameRate.fps()));
    if (ImGui::IsItemHovered()) {
        tooltip("The project's frame rate: what a frame step moves by and what timecode "
                          "counts in. Set it in Render.");
    }
    drawTempo(engine, snapshot);
    if (snapshot.rate != 1.0 && engine.hasAudio()) {
        ImGui::SameLine(0.0f, 10.0f);
        kit::words(fmt::format("No sound at {}", kRateNames[rate]), palette().warning);
    }
}

// Tempo, where it came from, and the way to change it (ADR-394).
//
// It lives here, where the tempo readout already was, rather than in a panel of its own: a tempo is
// not a reusable engine concept needing first-class UI, and a "Tempo" panel would be the kind of
// feature-specific surface this project has deleted before.
//
// The source is shown next to the number because a tempo an artist cannot account for is one they
// cannot trust -- 128 from the file's TBPM and 128 from the analyzer are not the same claim. The
// field and format that supplied it are one hover away rather than on the bar, because they are
// diagnostics; the Sequencer's audio-clip view carries the same detail in full.
void TransportBar::drawTempo(app::Engine& engine, const app::TransportSnapshot& snapshot) {
    const audio::AudioTempo tempo = engine.tempo();
    if (!tempo.available && !engine.embeddedTempo().available) {
        return;
    }
    ImGui::SameLine(0.0f, 10.0f);

    // Editable in place. An artist who can see a tempo must be able to change it; a number they can
    // only read is the defect, not the feature.
    auto bpm = static_cast<float>(tempo.bpm);
    ImGui::SetNextItemWidth(92.0f);
    const bool clockDrives = engine.clockDrivesLiveTempo(); // ADR-3359: then there is nothing to set
    const bool overridden = tempo.source == audio::TempoProvenance::UserOverride;
    if (!overridden) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    }
    ImGui::BeginDisabled(clockDrives);
    const bool changed = ImGui::DragFloat("##tempo", &bpm, 0.1f, static_cast<float>(audio::kMinPlausibleBpm),
                                          static_cast<float>(audio::kMaxPlausibleBpm), "%.2f bpm");
    tempoField_ = {ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x,
                   ImGui::GetItemRectMax().y};
    ImGui::EndDisabled();
    if (!overridden) {
        ImGui::PopStyleColor();
    }
    if (changed) {
        engine.setTempoOverride(static_cast<double>(bpm));
    }

    std::string detail = fmt::format("Tempo: {:.2f} bpm\nSource: {}", tempo.bpm,
                                     audio::tempoProvenanceName(tempo.source));
    if (tempo.source == audio::TempoProvenance::EmbeddedMetadata) {
        detail += fmt::format("\nFormat: {}\nField: {}", tempo.metadataFormat, tempo.metadataKey);
    }
    if (overridden && engine.embeddedTempo().available) {
        // The file's claim is not thrown away when the artist overrides it, and saying so is what
        // stops the override looking like the file was misread.
        detail += fmt::format("\n\nThe file says {:.2f} bpm ({} {}).", engine.embeddedTempo().bpm,
                              engine.embeddedTempo().metadataFormat, engine.embeddedTempo().metadataKey);
    }
    detail += "\n\nDrag to set the project tempo.";
    if (overridden) {
        detail += "\nRight-click to clear it and return to the file or the analyzer.";
    }
    // What a BPM does not give you, said where somebody might assume otherwise.
    detail += "\n\nA tempo gives seconds per beat. The beat grid (phase, downbeat, bars) "
              "comes from analysis, unless a beat is marked (Mark beat).";
    if (ImGui::IsItemHovered()) {
        // `tooltip` is `IM_FMTARGS(1)` -- printf-style -- and `detail` carries
        // `tempo.metadataFormat` and `tempo.metadataKey`, which are read out of the audio file's
        // own ID3 frames. So the format string was being chosen by the file: an `.mp3` with `%n`
        // in a frame id reaches `vsnprintf` as a conversion. The first instance in this tree whose
        // format string an outside document could pick, and the reason `-Werror=format` is on.
        tooltipUnformatted(detail.c_str());
    }
    if (overridden && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
        engine.clearTempoOverride();
    }

    // A one-word origin beside the number, so the provenance is readable without a hover.
    ImGui::SameLine(0.0f, 4.0f);
    switch (tempo.source) {
    case audio::TempoProvenance::UserOverride:
        kit::words("set", palette().accent);
        break;
    case audio::TempoProvenance::EmbeddedMetadata:
        kit::words("file");
        break;
    case audio::TempoProvenance::ExternalClock:
        kit::words("midi");
        break;
    case audio::TempoProvenance::Detected:
        kit::words("analysis");
        break;
    case audio::TempoProvenance::TransportDefault: // nothing typed: the number needs no origin
    case audio::TempoProvenance::None:
        break;
    }

    // ADR-1783: the manual beat clock. One marked beat plus the tempo above is the file's beat clock. The button marks
    // the playhead as beat 1 of a bar; marked, it shows where, a click re-marks and a right-click clears.
    ImGui::SameLine(0.0f, 8.0f);
    if (engine.liveTempo()) { // ADR-3359: live the button says where beat 1 is, now
        kit::button("Beat 1 now##beatmark");
        beatButton_ = {ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x,
                       ImGui::GetItemRectMax().y};
        if (ImGui::IsItemActivated()) {
            engine.beatOneNow();
        }
        return;
    }
    const std::optional<double> anchor = engine.beatAnchor();
    const std::string label = anchor ? fmt::format("Beat 1 at {:.2f} s##beatmark", *anchor) : std::string("Mark beat##beatmark");
    if (kit::button(label.c_str(), {.ink = anchor ? palette().accent : 0})) {
        engine.setBeatAnchor(snapshot.positionSeconds);
    }
    beatButton_ = {ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x,
                   ImGui::GetItemRectMax().y};
    if (ImGui::IsItemHovered()) {
        tooltipUnformatted(anchor ? "The manual beat clock: beats every 60 / bpm seconds through this marked beat, "
                                    "which is beat 1 of a bar. It overrides the analysed grid; a running MIDI clock "
                                    "still wins.\n\n"
                                    "Click to mark the playhead instead. Right-click to clear the mark."
                                  : "Mark the playhead as beat 1 of a bar. With the tempo, that makes a manual beat\n"
                                    "clock that replaces the analysed grid (for a track the analysis gets wrong).\n"
                                    "Pause on a downbeat, then click. With no tempo set, the one shown is kept.");
    }
    if (anchor && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
        engine.clearBeatAnchor();
    }
}

} // namespace avgen::ui
