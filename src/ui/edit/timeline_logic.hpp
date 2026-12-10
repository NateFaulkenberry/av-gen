#pragma once

// The Timeline tab's logic half, ImGui-free (ADR-2428; plan Phase E, E-8).
//
// The tab shows the markers, shots and keys of the open project. The KEYS come from `sequencer.get_state {keys: true}`
// (ADR-2434): each track's keys (`keyDetails`: time, value and interpolation) in its own time base, which is the name a key is edited by, and which
// tracks the installed sequence owns (a key edit there would be replaced at the next install). The shots and markers
// still come from the project document (`document.get {project}`, `sequence`), because that is the one read that names
// each of them by the index a patch needs.
//
// Writes:
//   a key moved or deleted    `sequencer.move_key` / `sequencer.delete_key` (ADR-2408), one call, one entry
//   a marker, shot or key     `sequence.add_marker`, `sequence.add_shot`, `sequencer.add_keyframe`
//   a shot edited or removed, a marker removed   `document.patch {project}` on `sequence` (ADR-2397), each operation
//                             opened by a `test` of the name at that index, so a stale read is refused whole
//
// A key is named by its track (target and component) and its time in the track's own time base (ADR-2408).

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::edit {

struct KeyRow {
    double time = 0.0; // in the track's time base
    std::string value; // "0.42", "[1, 0.5, 0]"
    std::string interp;
};

struct TrackRow {
    std::size_t index = 0;
    std::string target;
    int component = -1;
    std::string timeBase = "seconds";
    bool enabled = true;
    bool ownedBySequence = false; // an installed sequence replaces this track's keys at the next install
    std::vector<KeyRow> keys;
};

struct ShotRow {
    std::size_t index = 0; // its place in `sequence.shots`
    std::string name;
    double start = 0.0;
    double duration = 0.0;
    std::string scene;
    [[nodiscard]] double end() const { return start + duration; }
};

struct MarkerRow {
    std::size_t index = 0; // its place in `sequence.markers`, beats included
    double time = 0.0;
    std::string name;
    std::string kind = "section";
};

struct TimelineView {
    bool haveDocument = false; // the sequence (shots and markers) was read
    bool haveTracks = false;   // the keys were read
    std::vector<MarkerRow> markers; // sections and cues, by time; beats are counted, not listed
    std::size_t beatMarkers = 0;
    std::vector<ShotRow> shots;
    std::vector<TrackRow> tracks;
    double duration = 0.0; // the longest of the shots, markers and keys, and `minimumDuration`
    std::size_t totalKeys() const;
};

// The shots and markers from `document.get {project}`'s result (`sequence`). `tracks` stays empty.
[[nodiscard]] TimelineView parseSequence(const nlohmann::json& documentGetResult, double minimumDuration = 0.0);
// The tracks and their key times from `sequencer.get_state {keys: true}`'s result, `ownedBySequence` marked. Only tracks
// that carry `keyDetails` are listed; a malformed track is skipped.
[[nodiscard]] std::vector<TrackRow> parseTracks(const nlohmann::json& sequencerStateResult);
// The two reads as one view: the longest of the shots, markers and key times (seconds tracks), and `minimumDuration`.
[[nodiscard]] TimelineView mergeTimeline(TimelineView sequence, std::vector<TrackRow> tracks, double minimumDuration = 0.0);

// The key's own address, for `sequencer.move_key` and `sequencer.delete_key`.
// What the track is called on screen: the parameter's readable label ("Fog density" for "scene/fogDensity") and its
// component when only one is driven ("Position [1]"). The raw path is what the calls carry, never what the tab shows.
[[nodiscard]] std::string trackName(const TrackRow& track);
[[nodiscard]] nlohmann::json keyAddress(const TrackRow& track, double time);
[[nodiscard]] nlohmann::json moveKeyArgs(const TrackRow& track, double time, double newTime);
[[nodiscard]] nlohmann::json deleteKeyArgs(const TrackRow& track, double time);
// Why a key cannot move to `newTime`, or empty: not finite or negative, onto another key (a move never replaces one).
[[nodiscard]] std::string moveRefusal(const TrackRow& track, double time, double newTime);
// Why the key cannot be deleted from the interface now, or empty (the engine refuses a track's only key).
[[nodiscard]] std::string deleteRefusal(const TrackRow& track);

// Shot and marker edits (patches on the `sequence` block). Each opens with a `test` of the name at the index.
[[nodiscard]] nlohmann::json shotFieldPatch(const ShotRow& shot, const std::string& field, const nlohmann::json& value);
[[nodiscard]] nlohmann::json removeShotPatch(const ShotRow& shot);
[[nodiscard]] nlohmann::json removeMarkerPatch(const MarkerRow& marker);
// The shot fields the tab edits: "name", "start", "duration" (a shot may not have zero or negative length).
[[nodiscard]] std::string shotFieldRefusal(const std::string& field, const nlohmann::json& value);

// The call arguments for the three "add" buttons.
[[nodiscard]] nlohmann::json addMarkerArgs(double time, const std::string& name, bool cue);
[[nodiscard]] nlohmann::json addShotArgs(double start, double duration, const std::string& name);
// A name for a marker or shot when the person left the box empty ("Marker 3", "Shot 2").
[[nodiscard]] std::string defaultMarkerName(const TimelineView& view, bool cue);
[[nodiscard]] std::string defaultShotName(const TimelineView& view);

// Where along a ruler of `width` a time falls (0..width), and back; zero with no length.
[[nodiscard]] double rulerX(double seconds, double duration, double width);
// Which ruler labels are drawn: a label is dropped when it would start before the last drawn one has ended (plus `gap`),
// so a hundred markers of one name read as lines with a few labels, not one band of overprinted text. `xs` are the label
// start positions in the order they are drawn (time order); `widths` their text widths.
[[nodiscard]] std::vector<bool> rulerLabelsShown(const std::vector<float>& xs, const std::vector<float>& widths, float gap);
[[nodiscard]] double rulerSeconds(double x, double duration, double width);

// "0:42.10" for seconds; "12.5 beats" for a beat-based key.
[[nodiscard]] std::string keyTimeText(double time, const std::string& timeBase);

} // namespace avgen::ui::edit
