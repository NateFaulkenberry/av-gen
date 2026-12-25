#pragma once

// The Edit workspace's Audio tab (ADR-2427; plan Phase E, E-7).
//
//   Main track  file, length, tempo (detected or yours)                       [Import main track...] [Import stem...]
//   Meters      bass .. treble, level, peak, tempo, beat   (audio.get_analysis, 10 Hz)
//   Contacts    their sounds on or off, and how far down                      (ADR-3241)
//   Stems       label/key | role | gain dB | offset s | feeds | status | remove
//   Feeds       what drives the beat, hits, levels and the history trails: the mix, a stem, or a role
//   Tempo       your override (BPM) and the marked beat (anchor), or the detected tempo
//
// Every write is ONE history entry (document_edit.hpp): a drag commits on release through a `GestureTransaction`, Esc
// cancels, a refusal leaves the value as it was and says why in one line. A control whose tool is gated by a show, the
// writer or the session is drawn disabled with the catalogue's reason (`liveShowWhy`) in its tooltip.
//
// What the Session cannot do yet and the tab says so: the per-stem level meters (`signal.list` carries them, but the
// tab polls only `audio.get_analysis`), and a stem's file replaced in place.

#include "ui/edit/audio_logic.hpp"
#include "ui/edit/document_edit.hpp"
#include "ui/edit/field_edit.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/workspace/edit_tab_env.hpp"

#include <array>
#include <chrono>
#include <optional>
#include <string>

namespace avgen::ui::workspace {

class AudioTab {
public:
    using Clock = std::chrono::steady_clock;
    explicit AudioTab(TabEnv env);

    void draw(Clock::time_point now);
    // Another project opened: drop every answer.
    void reset();

    [[nodiscard]] std::size_t stemRows() const { return stems_.size(); }
    [[nodiscard]] std::uint64_t meterPolls() const { return meterPolls_; }

private:
    void readAll(Clock::time_point now);
    void pollMeters(Clock::time_point now);
    void drawMain(Clock::time_point now);
    void drawMeters(Clock::time_point now);
    void drawContactSounds(Clock::time_point now);
    void drawStems(Clock::time_point now);
    void drawFeeds(Clock::time_point now);
    void drawTempo(Clock::time_point now);
    void importStem(const std::string& path, Clock::time_point now);
    void importMain(const std::string& path, Clock::time_point now);
    void patch(const std::string& label, nlohmann::json ops, Clock::time_point now);
    bool numberField(const std::string& id, const char* format, double current, double speed, double lo, double hi, float width, bool enabled,
                     const session::Gate& gate, Clock::time_point now, double& committed);

    TabEnv env_;
    edit::DocumentEditor editor_;
    edit::FieldEdit fields_;
    LineNote note_;

    Parsed<std::vector<edit::StemRow>> stemsParsed_;
    Parsed<edit::MainTrack> mainParsed_;
    Parsed<edit::AudioDocument> docParsed_;
    std::vector<edit::StemRow> stems_;
    edit::MainTrack main_;
    edit::AudioDocument doc_;
    bool docKnown_ = false;

    // meters
    kit::PollGate meterGate_;
    session::CallHandle meterCall_;
    edit::Meters target_;
    edit::Meters shown_;
    Clock::time_point lastFrame_{};
    std::uint64_t meterPolls_ = 0;

    // pending file picks (the dialog answers on a later frame)
    std::optional<std::string> pickedStem_;
    std::optional<std::string> pickedMain_;
    bool picking_ = false;
};

} // namespace avgen::ui::workspace
