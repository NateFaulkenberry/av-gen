#include "core/interaction_latency.hpp"
#include "ui/sequence_panel.hpp"

#include "ui/shortcuts.hpp"
#include "ui/feeds_row.hpp"
#include "ui/kit/icons.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/treatment_editor_logic.hpp"
#include "ui/ui_logic.hpp"

#include <chrono>

#include "analysis/analysis_track.hpp"
#include "analysis/span_profile.hpp"
#include "analysis/structure.hpp"
#include "core/log.hpp"
#include "app/edit_capture.hpp"
#include "app/edit_system.hpp"
#include "app/song_director.hpp"
#include "scene/composition.hpp"
#include "seq/layer_sink.hpp"
#include "seq/lyrics.hpp"
#include "seq/section_performance.hpp"
#include "seq/song_structure.hpp"
#include "song/from_analysis.hpp"
#include "song/section_cue.hpp"
#include "ui/edit/document_edit.hpp"
#include "ui/contact_lane.hpp"
#include "ui/session/availability.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <glm/trigonometric.hpp> // degrees/radians for the drift control

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <limits>
#include <utility>

namespace avgen::ui {
namespace {

std::string clock(double seconds) {
    if (seconds < 0.0) {
        seconds = 0.0;
    }
    const int minutes = static_cast<int>(seconds / 60.0);
    const double rest = seconds - minutes * 60.0;
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%d:%05.2f", minutes, rest);
    return buffer;
}

// Lane geometry. A lane is a row of the strip; everything in it shares one time axis.
//
// The heights themselves live in `ui_logic.hpp` as `kStrip*` and are assembled by `stripLanesFor`,
// where a test can reach them -- the ruler and marker are still here because only the drawing uses
// them, and only from this file.
constexpr float kRulerHeight = 22.0f;
constexpr float kMarkerHeight = 16.0f;
// How far inside an edge still grabs it. Seven rather than five: five points is a comfortable
// target with a mouse and a fiddly one on a trackpad, and `blockZoneAt` shrinks it on a narrow
// block anyway, so the generous number costs nothing where it would have hurt.
constexpr float kEdgeGrab = 7.0f;
// The header column down the left (the brief's section 12). Wide enough for an actor's id and the
// visibility dot beside it, and no wider: every point here is a point of music not shown.
constexpr float kGutterWidth = 112.0f;
// The playhead's handle.
constexpr float kPlayheadHalfWidth = 6.0f;
constexpr float kPlayheadHandleHeight = 13.0f;
// The shortest a block may be trimmed to. A block of zero length cannot be grabbed again, so a
// trim that reached zero would be a delete with no way back -- and this panel has no undo.
// `snapMode_` is stored as an int and `ui::arrowNudge` reads it as one (ADR-357). These pin the two
// spellings together: the pure helper cannot include the sequencer to find out what 2 means, so the
// place that can is the place that checks.
static_assert(static_cast<int>(seq::SnapMode::Off) == 0);
static_assert(static_cast<int>(seq::SnapMode::Frames) == 1);
static_assert(static_cast<int>(seq::SnapMode::Beats) == 2);
static_assert(static_cast<int>(seq::SnapMode::Markers) == 3);
constexpr double kMinBlockSeconds = 0.25;
// `splitSection`'s own minimum, named here so the menu's enabled test and the operation agree.
constexpr double kMinSectionSeconds = 0.25;
constexpr const char* kStripContextId = "strip-context";
// How much of the panel is kept back for the inspector under the strip, so that compressing the
// lanes to fit never squeezes the thing they are inspected in down to nothing.
constexpr float kStripBottomReserve = 46.0f + 12.0f; // + the lane-zoom grip under the lanes
// What the toolbar's second column needs before it is worth putting beside the buttons rather than
// under them. Two combos, two sliders and two buttons at their set widths, plus the spacing between
// them and the labels to their right -- measured from the row rather than guessed, and deliberately
// a little generous so the column is never drawn touching the panel's edge.
constexpr float kStripControlsWidth = 960.0f;
// A selected audio clip's outline. Amber rather than the shared accent: the waveform is drawn in the
// same blue family the accent belongs to, so the accent vanished into it.
constexpr ImU32 kClipSelected = IM_COL32(255, 196, 64, 255);
// The drag handle under the lanes. Tall enough to hit without aiming, short enough that it is not a
// lane of its own -- and its height is reserved out of the strip, so adding it did not push the
// shots lane back below the fold it was rescued from.
constexpr float kLaneZoomGripHeight = 12.0f;
constexpr float kTimeScrollbarHeight = 11.0f;
// In points, not in fraction: at high zoom a proportional thumb shrinks below the size of the
// pointer that has to grab it, and the floor has to mean the same thing on a long piece as a short.
constexpr float kTimeScrollbarMinThumb = 24.0f;
// One wheel notch moves this fraction of the visible span, so a notch covers the same distance on
// screen whatever the zoom -- which is what a pan gesture means, unlike a fixed number of seconds.
constexpr double kWheelPanFraction = 0.12;
// How much a point of vertical drag is worth. 1/160th means the full range is a drag of about 560
// points, which is a deliberate, controllable gesture rather than a flick.
constexpr float kLaneZoomPerPoint = 1.0f / 160.0f;
constexpr float kLaneZoomMin = 0.5f;
constexpr float kLaneZoomMax = 4.0f;
// How far the clock has to move in one frame before it counts as a seek rather than as playback.
// Several frames at 30 fps, so a stutter is never read as a jump.
constexpr double kSeekJumpSeconds = 0.25;
// Where in the view a seeked-to position lands, as a fraction from the left. An eighth in, so the
// moment before it is visible too.
constexpr double kSeekLead = 0.125;
// The floor the lanes compress to. Two thirds still reads as lanes; below that the panel's own
// scrollbar is the better answer, because a lane a few points high is a line rather than a lane.
constexpr float kMinLaneScale = 0.66f;
// ADR-2901: the track viewport never shrinks below this many rows (or every row, when there are fewer).
constexpr float kMinTrackRowsInView = 3.0f;
// Group rows: the indent per level of nesting, in the header column, and the fold arrow's half size.
constexpr float kGroupIndent = 12.0f;
constexpr float kFoldArrow = 4.0f;
// A row drag starts after this many points of travel; nearer the viewport's edge than this, it scrolls.
constexpr float kRowDragThreshold = 4.0f;
constexpr float kRowDragEdge = 18.0f;
constexpr float kRowScrollbarWidth = 6.0f;

// A shot's resting colour. Alternating, so a cut between two shots on the same scene is visible as
// a cut rather than as a join.
//
// The selected and hovered variants are *not* here any more: `ui::interactionFill` owns those for
// the whole application, which is what makes a selected shot, a selected list row and a selected
// tab the same colour. This function's only remaining job is the alternation.
ImU32 shotColour(int index) {
    const Palette& p = palette();
    return mixColour(p.lane, p.raised, index % 2 == 0 ? 0.85f : 0.55f);
}

const char* kSnapNames[] = {"Off", "Frames", "Beats", "Markers"};
const char* kSectionSnapNames[] = {"free", "beat", "bar"};

// One colour per section function, so the shape of a song is readable without reading any of it.
// Warm for the payoffs, cool for the passages, grey for "the detector did not claim anything".
// Coloured by the type's CATEGORY rather than by the detector's function, because the lane now shows
// the film's sections and a custom type has no detector function to colour by. Five categories
// instead of thirteen functions is also the more useful grouping at a glance: what a passage is FOR
// reads faster than which label the analyzer reached for.
ImU32 sectionColour(avgen::song::SectionCategory c, bool selected, bool hovered) {
    const avgen::ui::Palette& pal = avgen::ui::palette();
    ImU32 base = pal.panel;
    switch (c) {
    case avgen::song::SectionCategory::Structural: base = pal.accent; break;
    case avgen::song::SectionCategory::Energy:     base = pal.warning; break;
    case avgen::song::SectionCategory::Texture:    base = pal.processing; break;
    case avgen::song::SectionCategory::Cinematic:  base = pal.success; break;
    case avgen::song::SectionCategory::Custom:     base = pal.accentMuted; break;
    }
    return avgen::ui::interactionFill(base, hovered, selected, false);
}

} // namespace

void SequencePanel::draw(app::Engine& engine) {
    // Before anything is drawn, so a finished analysis is on screen in the frame it finished in
    // rather than the one after.
    pollStructureAnalysis(engine);
    // The one automatic trigger: audio arrived, the option is on, and this piece has no structure
    // of its own yet. A project that was saved with a structure is *not* re-analyzed on open --
    // that is the whole point of caching it -- and re-running is an explicit button.
    if (analyzeOnImport_ && work_ == nullptr && engine.track() != nullptr &&
        engine.audioRevision() != structureRevision_ &&
        engine.sequence().sectionTimeline.sections.empty()) {
        startStructureAnalysis(engine, false);
    }
    // A menu item cannot open another popup from inside the first one's body, so it leaves a flag
    // and the request is honoured here, at the top of the frame, before anything is submitted.
    // Before the toolbar, because the toolbar is where that popup's `BeginPopup` lives and a popup
    // opened after its Begin has been submitted does not appear until the frame after.
    if (std::exchange(openAudioClips_, false)) {
        ImGui::OpenPopup("audio-clips");
    }
    drawToolbar(engine);
    ImGui::Separator();
    drawTrackFilter(engine);
    if (!engine.sequence().actors.empty()) {
        drawLayoutControls(engine);
    }
    drawStrip(engine);
    // Under the lanes and above the vertical grip: the scrollbar belongs to the horizontal axis the
    // lanes sit on, and the grip belongs to their height. Two edges, two handles, each at the edge
    // it moves.
    drawTimeScrollbar(lastDuration_, lastSpan_);
    drawLaneZoomGrip();
    drawStripStatus(engine);
    ImGui::Separator();
    drawInspector(engine);
    installIfDirty(engine);
}

// ---- the toolbar -------------------------------------------------------------------------------

void SequencePanel::drawToolbar(app::Engine& engine) {
    seq::Sequence& piece = engine.sequence();

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 4.0f));
    // The toolbar is two columns of two rows each, and both columns read the same way: a line of
    // text that says what you are looking at, then the row of controls that act on it. The right
    // column is built below, after the left one has been drawn and its width is therefore known.
    const float toolbarTop = ImGui::GetCursorPosY();
    float leftEdge = 0.0f;
    const auto widen = [&leftEdge]() {
        leftEdge = std::max(leftEdge, ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x +
                                          ImGui::GetScrollX());
    };
    ImGui::PushItemWidth(160);
    std::strncpy(nameBuffer_, piece.name.c_str(), sizeof(nameBuffer_) - 1);
    nameBuffer_[sizeof(nameBuffer_) - 1] = '\0';
    if (ImGui::InputText("##name", nameBuffer_, sizeof(nameBuffer_))) {
        piece.name = nameBuffer_;
    }
    ImGui::PopItemWidth();
    ImGui::SameLine();
    ImGui::TextDisabled("%s | %zu shot(s), %zu actor(s), %zu cue(s)", clock(piece.duration()).c_str(),
                        piece.shots.size(), piece.actors.size(), piece.overlays.size());
    widen();

    if (ImGui::Button("Add Shot")) {
        // A new shot starts where the piece currently ends, so shots never overlap by accident --
        // which validate() would refuse anyway, loudly, on the next install.
        const double start = piece.shots.empty() ? 0.0 : piece.shots.back().endSeconds();
        seq::Shot shot;
        shot.name = fmt::format("shot {}", piece.shots.size() + 1);
        shot.startSeconds = start;
        shot.durationSeconds = 8.0;
        if (!piece.shots.empty()) {
            shot.scene = piece.shots.back().scene;
        } else if (!piece.scenes.empty()) {
            shot.scene = piece.scenes.front().id;
        }
        // A camera by default, because a shot that inherits one is invisible in the strip's
        // camera lane and reads as a shot that does nothing.
        app::FocalTarget subject;
        subject.radius = 10.0f;
        if (!piece.actors.empty()) {
            subject.position = piece.actors.front().positionAt(start);
            subject.name = piece.actors.front().id;
        }
        shot.camera = seq::cameraFromPreset(seq::CameraPreset::Wide, subject);
        if (!piece.actors.empty()) {
            shot.camera.lookAtActor = piece.actors.front().id;
        }
        piece.shots.push_back(std::move(shot));
        selection_ = Selection::Shot;
        selected_ = static_cast<int>(piece.shots.size()) - 1;
        touch();
    }
    ImGui::SameLine();
    if (ImGui::Button("Add Lyric")) {
        const double at = engine.timelineClock().seconds;
        seq::OverlayCue cue;
        cue.id = fmt::format("cue{:03}", piece.overlays.size() + 1);
        cue.content = "LYRIC";
        cue.style = "lyric";
        cue.startSeconds = at;
        cue.endSeconds = at + 3.0;
        cue.anchor = glm::vec2(0.5f, 0.16f);
        cue.preset = seq::OverlayPreset::FadeInOut;
        cue.order = 10;
        piece.overlays.push_back(std::move(cue));
        selection_ = Selection::Overlay;
        selected_ = static_cast<int>(piece.overlays.size()) - 1;
        touch();
    }
    ImGui::SameLine();
    if (ImGui::Button("Add Actor")) {
        ImGui::OpenPopup("add-actor");
    }
    if (ImGui::IsItemHovered()) {
        tooltip("Take over a node in the scene: its transform becomes keyframes and, if it\n"
                          "carries a rig, its animation states become cues.");
    }
    if (ImGui::BeginPopup("add-actor")) {
        // Every node the scene has, so the one thing an actor needs -- a node that exists -- cannot
        // be got wrong by typing.
        scene::Composition* composition = engine.composition();
        if (composition == nullptr) {
            ImGui::TextDisabled("The current scene is not a composition.");
        } else {
            ImGui::TextUnformatted("Drive which node?");
            for (const auto& nodePtr : composition->nodes()) {
                const scene::CompositionNode* n = nodePtr.get();
                if (n == nullptr) {
                    continue;
                }
                const bool taken = std::any_of(piece.actors.begin(), piece.actors.end(),
                                               [&](const seq::Actor& a) { return a.nodeName() == n->name; });
                ImGui::BeginDisabled(taken);
                const std::string label =
                    n->rigs.empty() ? n->name : fmt::format("{}  (rig)", n->name);
                if (ImGui::Selectable(label.c_str())) {
                    seq::Actor actor;
                    actor.id = n->name;
                    actor.node = n->name;
                    // One key where the node already stands, so the actor starts by changing
                    // nothing -- an actor that teleported its node to the origin on creation would
                    // be a feature nobody used twice.
                    actor.keys.push_back(seq::ActorKey{.timeSeconds = 0.0,
                                                       .position = n->transform.position});
                    if (!n->rigs.empty() && n->rigs.front() < engine.scene().rigs.size()) {
                        const auto& states = engine.scene().rigs[n->rigs.front()].player.states();
                        if (!states.empty()) {
                            actor.clips.push_back(seq::ClipCue{.timeSeconds = 0.0,
                                                               .clip = states.front().name});
                        }
                    }
                    piece.actors.push_back(std::move(actor));
                    selection_ = Selection::Actor;
                    selected_ = static_cast<int>(piece.actors.size()) - 1;
                    touch();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndDisabled();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Add Border")) {
        seq::OverlayCue cue;
        cue.id = "border";
        cue.kind = seq::OverlayKind::Shape;
        cue.content = "rectangle";
        cue.startSeconds = 0.0;
        cue.endSeconds = std::max(piece.duration(), 1.0);
        cue.order = -10; // under the lyrics: spec 26 wants the ordering explicit
        cue.anchor = glm::vec2(0.5f, 0.5f);
        cue.color = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f); // no fill; the stroke is the frame
        cue.extra = nlohmann::json{{"size", nlohmann::json::array({1.70, 0.94})},
                                   {"strokeWidth", 0.004},
                                   {"strokeColor", nlohmann::json::array({1.0, 1.0, 1.0, 0.45})}};
        piece.overlays.push_back(std::move(cue));
        touch();
    }
    ImGui::SameLine();
    const bool busy = work_ != nullptr;
    ImGui::BeginDisabled(engine.track() == nullptr || busy);
    if (ImGui::Button(busy ? "Analyzing..." : "Analyze Song")) {
        // Re-running merges rather than replacing: `seq::reanalyze` puts back what a person moved
        // or named and reports it (ADR-215). Pressing this twice is safe, which is the property
        // that makes it worth having a button at all.
        startStructureAnalysis(engine, !piece.sectionTimeline.sections.empty());
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        tooltip("Find the song's sections and lay them on the timeline, and draw its beats.\n"
                          "Runs in the background. Anything you have edited is kept.\n"
                          "Needs audio.");
    }

    ImGui::SameLine();
    if (ImGui::Button("Import Audio...")) {
        ImGui::OpenPopup("import-audio");
    }
    if (ImGui::IsItemHovered()) {
        tooltip("Bring a song in. Also on the File menu, and on O.");
    }

    ImGui::SameLine();
    if (ImGui::Button("Audio...")) {
        ImGui::OpenPopup("audio-clips");
    }
    if (ImGui::IsItemHovered()) {
        tooltip("The files this piece is made of. Several are allowed: they are mixed into "
                          "one, and the strip shows where each one starts.");
    }
    ImGui::SameLine();
    if (ImGui::Button("Import Lyrics...")) {
        if (onImportLyrics) {
            onImportLyrics();
        } else {
            ImGui::OpenPopup("import-lyrics");
        }
    }
    widen();

    // ---- the second column ---------------------------------------------------------------------
    //
    // The strip's own controls -- snap, the two zooms, Fit, Rebuild -- used to sit *under* the
    // strip, and the note at `drawStripControls` records why they were moved there: they cost two
    // rows above a panel that had none to spare, and the shots lane fell below the fold.
    //
    // Beside the buttons they cost **no rows at all**, because the left column is already two rows
    // tall and the space to its right was empty. So the strip gains back the two rows it lost under
    // it as well, and the original complaint is answered more completely than moving them down
    // answered it.
    //
    // The fallback matters: on a narrow window the column will not fit, and a control row that runs
    // off the right edge is worse than one on its own line. Below the width it needs, the block goes
    // back under the buttons -- still above the strip, still two rows, simply stacked.
    const float afterLeft = ImGui::GetCursorPosY();
    const float columnX = leftEdge + ImGui::GetStyle().ItemSpacing.x * 4.0f;
    if (ImGui::GetWindowContentRegionMax().x - columnX >= kStripControlsWidth) {
        ImGui::SetCursorPos(ImVec2(columnX, toolbarTop));
        drawStripControls(engine);
        ImGui::SetCursorPosY(std::max(afterLeft, ImGui::GetCursorPosY()));
    } else {
        drawStripControls(engine);
    }
    ImGui::PopStyleVar();
    if (ImGui::BeginPopup("import-audio")) {
        drawImportPopup(engine);
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopup("audio-clips")) {
        ImGui::SetNextItemWidth(460.0f);
        drawAudioClips(engine);
        drawStems(engine);
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopup("import-lyrics")) {
        ImGui::TextUnformatted("LRC, SRT or WebVTT");
        char buffer[512];
        std::strncpy(buffer, lyricPath_.c_str(), sizeof(buffer) - 1);
        buffer[sizeof(buffer) - 1] = '\0';
        ImGui::SetNextItemWidth(420);
        if (ImGui::InputText("path", buffer, sizeof(buffer))) {
            lyricPath_ = buffer;
        }
        if (ImGui::Button("Import")) {
            importLyrics(engine, lyricPath_);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

}

// ---- the view's own controls, under the strip (the brief's section 22) ------------------------
//
// These were above the strip, and that is what made the sequencer unusable at the size the editor
// opens at. Measured with `--ui-script strip` on a 1440x900 window: **190 points of toolbar above
// a 272-point panel**, leaving 82 points for a 195-point strip -- the ruler, the sections and the
// waveform fitted and the shots lane did not, so the one gesture the panel exists for could not be
// performed until somebody dragged the divider.
//
// Snap, zoom and the bake's report are all things you consult *about* the strip rather than things
// you reach for before touching it, so they belong under it. The buttons that make something -- add
// a shot, import a song -- stay above, where a toolbar belongs. That is roughly where a timeline's
// zoom control sits in every editor this borrows from anyway.
void SequencePanel::drawStripControls(app::Engine& engine) {
    // Where this block starts, remembered because the second row has to start there too. A new
    // ImGui line begins at the window's own left edge, not at wherever the previous line began, so
    // a two-row block placed in a second column comes apart on its second row unless it is told.
    const float columnX = ImGui::GetCursorPosX();

    // The text row first, then the controls -- the same shape as the column beside it. Aligned to a
    // frame's padding so that this row is as tall as the left column's, whose first row contains an
    // input field; without it the two columns' second rows sit at different heights.
    const seq::InstallReport& report = engine.sequenceReport();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%d track(s), %d key(s), %d layer(s)", report.trackCount, report.keyCount,
                        report.layersRealised);

    // The row wraps rather than running off the side. At 1000 points wide it used to end in a
    // "Catch playhead" button drawn half outside the window: clipped, and unreachable, because a
    // docked panel has no horizontal scrollbar to scroll it back into view. Each step asks whether
    // the next control fits before committing to the same line.
    ImGui::SetCursorPosX(columnX);
    ImGui::SetNextItemWidth(110);
    ImGui::Combo("snap", &snapMode_, kSnapNames, IM_ARRAYSIZE(kSnapNames));
    sameLineOrWrap(labelledItemWidth(90.0f, "sections"), columnX);
    ImGui::SetNextItemWidth(90);
    ImGui::Combo("sections", &sectionSnap_, kSectionSnapNames, IM_ARRAYSIZE(kSectionSnapNames));
    if (ImGui::IsItemHovered()) {
        tooltip("What a section boundary snaps to while you drag it.\n"
                          "`free` keeps whatever you land on, to the millisecond.\n"
                          "A snapped boundary takes the beat's own time, not a rounded one.");
    }
    sameLineOrWrap(labelledItemWidth(110.0f, "horizontal zoom"), columnX);
    ImGui::SetNextItemWidth(110);
    ImGui::SliderFloat("horizontal zoom", &zoom_, 0.25f, 8.0f, "%.2fx");
    if (ImGui::IsItemHovered()) {
        tooltip("How much of the piece fits across the strip.");
    }
    sameLineOrWrap(labelledItemWidth(110.0f, "vertical zoom"), columnX);
    ImGui::SetNextItemWidth(110);
    // Scales every lane together rather than one of them, so the strip keeps its proportions and a
    // taller waveform does not come at the cost of the lanes beside it.
    ImGui::SliderFloat("vertical zoom", &laneZoom_, 0.5f, 4.0f, "%.2fx");
    if (ImGui::IsItemHovered()) {
        tooltip("How tall the lanes are. Useful for reading the waveform, or for fitting\n"
                          "a long cast on screen at once.");
    }
    sameLineOrWrap(buttonWidth("Fit"), columnX);
    if (ImGui::Button("Fit")) {
        zoom_ = 1.0f;
        laneZoom_ = 1.0f;
        view_ = 0.0;
    }
    sameLineOrWrap(buttonWidth("Rebuild"), columnX);
    if (ImGui::Button("Rebuild")) {
        dirty_ = true;
    }
    if (ImGui::IsItemHovered()) {
        tooltip("Bake the sequence onto the timeline again.\n"
                          "Happens on its own after an edit; this is for after a scene change.");
    }
    sameLineOrWrap(buttonWidth("Catch playhead"), columnX);
    // A toggle drawn as a pressed button rather than a checkbox, because it is a mode the strip is
    // in and the strip's behaviour changes while it is on -- and because it sits in a row of
    // buttons, where a checkbox reads as a setting rather than a state.
    {
        const bool on = catchPlayhead_;
        if (on) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        }
        if (ImGui::Button("Catch playhead")) {
            catchPlayhead_ = !catchPlayhead_;
            // Turning it on catches up immediately rather than waiting for the playhead to next
            // reach the edge: the request is "follow it", and a mode that visibly does nothing for
            // the next twenty seconds reads as broken.
            if (catchPlayhead_) {
                catchUpNow_ = true;
            }
        }
        if (on) {
            ImGui::PopStyleColor();
        }
    }
    if (ImGui::IsItemHovered()) {
        tooltip("Keep the playhead on screen while it plays, and zoom about it rather than about the left edge.\n\n"
                "The view pages when the playhead reaches the right-hand edge instead of scrolling every frame.");
    }

}

// The horizontal scrollbar under the lanes.
//
// Until now the only way to move along the piece was a right-drag inside the strip, which is a
// gesture you have to know about -- there was no *visible* indication that the strip was a window
// onto something longer, let alone where in it you were. A scrollbar answers both questions
// without being asked.
//
// Driven by `view_` and the visible span rather than by ImGui's own scroll state, because the
// horizontal axis here is time and its extent is the piece's duration, not a content width ImGui
// could measure. The thumb's length is therefore the fraction of the piece on screen, which is the
// same number `zoom_` sets, and the two stay consistent for free.
//
// Returns the new leftmost second.
void SequencePanel::drawTimeScrollbar(double duration, double span) {
    const float width = std::max(ImGui::GetContentRegionAvail().x, 40.0f);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("time-scrollbar", ImVec2(width, kTimeScrollbarHeight));
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();

    const double maxView = std::max(0.0, duration - span);
    // A piece that fits entirely on screen has nowhere to scroll, and a full-width thumb that
    // cannot move is a control that lies about being one. Drawn as a flat rule instead.
    const bool scrollable = maxView > 1e-6 && duration > 0.0;

    const Palette& pal = palette();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float trackY = origin.y + kTimeScrollbarHeight * 0.5f;
    draw->AddLine(ImVec2(origin.x, trackY), ImVec2(origin.x + width, trackY), pal.border, 1.0f);
    if (!scrollable) {
        return;
    }

    const float frac = static_cast<float>(std::min(1.0, span / duration));
    // A thumb that vanishes at high zoom cannot be grabbed, so it has a floor in points rather than
    // in fraction -- the floor has to mean the same thing on a long piece as on a short one.
    const float thumbW = std::max(width * frac, kTimeScrollbarMinThumb);
    const float travel = width - thumbW;
    const float thumbX = origin.x + travel * static_cast<float>(view_ / maxView);

    if (active) {
        // Grabbed anywhere on the thumb, the thumb keeps its offset under the pointer; grabbed on
        // the track, it jumps to the pointer and then drags. Without the offset a grab always
        // snapped the thumb's left edge to the cursor, which moves the view before the drag starts.
        const float mouseX = ImGui::GetIO().MousePos.x;
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            scrollGrab_ = (mouseX >= thumbX && mouseX <= thumbX + thumbW) ? mouseX - thumbX
                                                                         : thumbW * 0.5f;
        }
        const float wanted = std::clamp(mouseX - scrollGrab_ - origin.x, 0.0f, std::max(travel, 1.0f));
        view_ = std::clamp(static_cast<double>(wanted / std::max(travel, 1.0f)) * maxView, 0.0, maxView);
    }

    const ImU32 tint = active ? pal.accent : (hovered ? pal.borderStrong : pal.border);
    draw->AddRectFilled(ImVec2(thumbX, origin.y + 2.0f),
                        ImVec2(thumbX + thumbW, origin.y + kTimeScrollbarHeight - 2.0f), tint,
                        (kTimeScrollbarHeight - 4.0f) * 0.5f);
    if (hovered || active) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    }
}

// The grip under the lanes: drag it to make them taller.
//
// The slider in the toolbar sets the same number and stays, because a slider is how you get to a
// value you can name. This is how you get to the one that looks right, and it is where the hand
// already is -- at the bottom edge of the thing being resized, which is where every other resize
// handle in every other editor lives.
//
// Down is taller, matching the direction of the edge being pulled. The rate is per point of drag
// rather than per frame, so the result is the same whether the drag took six frames or sixty.
void SequencePanel::drawLaneZoomGrip() {
    const float width = std::max(ImGui::GetContentRegionAvail().x, 40.0f);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("lane-zoom-grip", ImVec2(width, kLaneZoomGripHeight));
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    if (hovered || active) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
    }
    if (active) {
        const float dy = ImGui::GetIO().MouseDelta.y;
        if (dy != 0.0f) {
            laneZoom_ = std::clamp(laneZoom_ + dy * kLaneZoomPerPoint, kLaneZoomMin, kLaneZoomMax);
        }
    }

    // Three short rules rather than a bar: a filled bar across the whole panel reads as a divider
    // between two things, and this is a handle on one of them.
    const Palette& pal = palette();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImU32 tint = active ? pal.accent : (hovered ? pal.borderStrong : pal.border);
    const float midY = origin.y + kLaneZoomGripHeight * 0.5f;
    const float midX = origin.x + width * 0.5f;
    for (int i = -1; i <= 1; ++i) {
        const float y = midY + static_cast<float>(i) * 3.0f;
        draw->AddLine(ImVec2(midX - 18.0f, y), ImVec2(midX + 18.0f, y), tint, 1.0f);
    }
    if (hovered || active) {
        tooltip("Drag down for taller lanes, up for shorter. (%.2fx)",
                          static_cast<double>(laneZoom_));
    }
}

// What the panel has to say for itself: a bake that bound to nothing, an analysis still running, the
// last thing that went wrong. Drawn *under* the strip rather than in the toolbar, because all three
// are transient and a toolbar that changes height as they come and go moves the strip under the
// pointer.
void SequencePanel::drawStripStatus(app::Engine& engine) {
    const seq::InstallReport& report = engine.sequenceReport();
    if (!report.unresolved.empty()) {
        // The one failure that must never be left to the log: a track that binds to nothing
        // evaluates perfectly and changes nothing, forever (ADR-075).
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%zu target(s) name nothing in this scene",
                           report.unresolved.size());
        if (ImGui::IsItemHovered()) {
            std::string all;
            for (const std::string& target : report.unresolved) {
                all += target + "\n";
            }
            tooltip("%s", all.c_str());
        }
    }
    if (work_ != nullptr) {
        // The honest progress report job_system.hpp asks for: the stage, because the detector does
        // not report a fraction of itself and a bar invented here would be indistinguishable from
        // a real one.
        app::JobStatus job;
        const bool known = jobs != nullptr && workJob_ != 0 && jobs->status(workJob_, job);
        ImGui::TextColored(ImVec4(0.6f, 0.82f, 0.95f, 1.0f), "analyzing the song%s%s",
                           known && !job.stageName.empty() ? ": " : "...",
                           known && !job.stageName.empty() ? job.stageName.c_str() : "");
    }
    if (!status_.empty()) {
        ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.45f, 1.0f), "%s", status_.c_str());
    }
}

void SequencePanel::drawImportPopup(app::Engine& engine) {
    ImGui::TextUnformatted("Import audio");
    ImGui::Separator();
    ImGui::Checkbox("Analyze song structure", &analyzeOnImport_);
    if (ImGui::IsItemHovered()) {
        tooltip("Find the sections -- intro, verse, chorus -- and lay them on the\n"
                          "timeline, where you can move and rename them.");
    }
    // **Two systems, and they are not a chain.** Analysis above feeds the Song Director -- sections,
    // shot intents, cameras -- and needs nothing else to produce a first film. What follows is the
    // *performer* side: character actions from the same section boundaries, going to the entity
    // action system and never to a camera.
    //
    // They used to sit together with the second one called "Generate initial Director sequence"
    // (the historical label, kept here only to explain the change),
    // which made a disabled checkbox about characters read as a blocked camera workflow. The
    // separator and the heading are the fix: the Song Director path is complete above this line.
    ImGui::Separator();
    ImGui::TextDisabled("Performers (optional -- not needed for Song Mode)");

    const std::size_t performerRows = engine.sequence().sectionPerformance.entries.size();
    ImGui::BeginDisabled(performerRows == 0);
    ImGui::Checkbox("Generate performer actions", &generateOnImport_);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (performerRows == 0) {
            tooltip(
                "Makes characters move, pose and react on section boundaries.\n\n"
                "This project has no performer rules yet, so there is nothing to generate. Rules say what a kind of "
                "section should make happen (\"on a Drop, the alien reacts\") and live in the project's "
                "`sectionPerformance`.\n\nSong Mode does not use these.");
        } else {
            tooltip("Makes characters move, pose and react on section boundaries, using\n"
                              "this project's %zu rule(s). Sections whose kind the rules do not\n"
                              "name are skipped, and the panel says which.\n\n"
                              "Independent of Song Mode, which directs cameras rather than cast.",
                              performerRows);
        }
    }
    ImGui::Separator();
    if (ImGui::Button("Choose file...")) {
        if (onOpenAudio) {
            onOpenAudio();
        } else {
            status_ = "no file dialog available";
        }
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", engine.hasAudio()
                                  ? engine.audioPath().filename().string().c_str()
                                  : "nothing loaded (you can also drop a file on the window)");
}

// ---- the strip ---------------------------------------------------------------------------------

void SequencePanel::drawStrip(app::Engine& engine) {
    seq::Sequence& piece = engine.sequence();
    const double duration = std::max({piece.duration(), engine.durationSeconds(), 1.0});
    const Palette& pal = palette();

    const float total = std::max(ImGui::GetContentRegionAvail().x, 160.0f);
    const bool hasAudio = engine.audioFile() != nullptr;
    // One description of where the lanes are, for the height, the drawing and the hit test alike.
    // They were three separate calculations, and when two of them disagreed a click meant to scrub
    // the music moved the music instead (ADR-103); the arithmetic is in `ui_logic.hpp` so it can be
    // checked without a window, and `tests/unit/test_ui_logic.cpp` checks it. The header column is
    // in there for the same reason: it moves where the time axis starts, and both sides ask.
    // ADR-2900: the track area's rows are the groups and actors in tree order, a folded group's children left out.
    refreshItems(engine);
    refreshRows(engine);
    // ADR-2970: the folded groups' overview lanes, built when the sequence, the groups or the length changed (and only
    // once something is folded: an open group draws no overview). ADR-3050: a section is folded until opened.
    const bool sectionsFolded =
        (!items_.paramKeys.empty() || !items_.routeKeys.empty()) &&
        engine.timelineView().open.size() < static_cast<std::size_t>((items_.paramKeys.empty() ? 0 : 1) +
                                                                     (items_.routeKeys.empty() ? 0 : 1));
    if (!engine.timelineCollapsed().empty() || sectionsFolded) {
        const seq::TimelineItemsView itemsView = items_.view();
        activity_.refresh(seq::GroupActivity::Key{engine.sequenceRevision(), engine.timelineGroupsRevision(),
                                             engine.revisions().project, piece.actors.size(),
                                             piece.actors.empty() ? std::string{} : piece.actors.front().id,
                                             piece.actors.empty() ? std::string{} : piece.actors.back().id, duration,
                                             piece.duration()},
                          piece.actors, engine.timelineGroups(), engine.timeline().tracks(), &itemsView);
    }
    activityShown_.clear();
    StripLanes lanes = stripLanesFor(hasAudio, !piece.sectionTimeline.sections.empty(),
                                     rows_.size(), !piece.overlays.empty(), laneZoom_);
    // A narrow panel loses the headers rather than losing the music: below about four hundred
    // points a header column costs more of the time axis than the names are worth.
    lanes.gutter = total >= 400.0f ? kGutterWidth : 0.0f;
    // ADR-3010: the track rows are as tall as the density (and a track's own height) says, times the vertical zoom.
    // The offsets are kept between frames and rebuilt only when the rows, the heights or the zoom move.
    const TrackDensity rowDensity = density(engine);
    {
        const OffsetsKey k{rows_.builds(), engine.timelineViewRevision(), rowDensity, laneZoom_};
        if (!offsetsValid_ || !(k == offsetsKey_)) {
            rowOffsetsFor(rows_.rows(), rowDensity, engine.timelineView().trackDensity, laneZoom_, lanes.gap,
                          rowOffsets_);
            offsetsKey_ = k;
            offsetsValid_ = true;
            ++rowOffsetBuilds_;
        }
        lanes.rowOffsets = rowOffsets_;
    }

    // ---- the strip fits the panel, or it is not a strip ---------------------------------------
    //
    // Found by `--ui-script strip`, which is exactly what a scripted arm is for. On a 1440x900
    // window with the default layout, a piece with audio, sections, five shots and two actors laid
    // out a 195-point strip into 82 points of visible panel: the ruler, the section lane and the
    // waveform fitted, and **the shots lane did not**. The arm's press on a shot landed on clipped
    // geometry, ImGui reported the strip as not hovered, and nothing happened -- which is precisely
    // what a person dragging a shot at the default window size would have experienced.
    //
    // The panel scrolls, so the lanes were reachable; they were simply not *there* until somebody
    // discovered that the sequencer needed its divider dragged before it could be used. A tool
    // whose main surface is below the fold at the size it opens at is not finished.
    //
    // So the lanes compress to fit what there is, down to a floor. Below the floor the panel's own
    // scrollbar takes over again, because a two-point lane is not a smaller lane, it is a line.
    // Everything stays proportional, and `StripLanes` still answers for the geometry -- the heights
    // it is given are simply smaller, so the drawing and the hit testing agree as they always did.
    //
    // ADR-2901: the track rows no longer make the strip as tall as the cast. They have a viewport of their own under
    // the ruler and the fixed lanes, and scroll inside it; the strip compresses only when the fixed lanes and a few
    // rows do not fit.
    const float available = ImGui::GetContentRegionAvail().y - kStripBottomReserve;
    float rowPitchNow = densityHeight(rowDensity) * laneZoom_ + lanes.gap;
    const auto fewRows = [&lanes, &rowPitchNow] {
        return std::min(lanes.rowsHeight(), kMinTrackRowsInView * rowPitchNow);
    };
    if (const float wanted = lanes.actorsTop() + fewRows(); wanted > available && available > 0.0f) {
        const float scale = std::max(available / wanted, kMinLaneScale);
        lanes.rulerHeight *= scale;
        lanes.markerHeight *= scale;
        lanes.laneHeight *= scale;
        lanes.audioLaneHeight *= scale;
        lanes.sectionLaneHeight *= scale;
        lanes.contactLaneHeight *= scale;
        // The rows compress with the lanes: a scaled copy, made only while the panel is this short.
        scaledOffsets_.resize(rowOffsets_.size());
        for (std::size_t i = 0; i < rowOffsets_.size(); ++i) {
            scaledOffsets_[i] = rowOffsets_[i] * scale;
        }
        lanes.rowOffsets = scaledOffsets_;
        rowPitchNow *= scale;
    }
    // A panel too short for even the fixed lanes still shows a few rows (and scrolls, as it did before).
    lanes.trackView = std::max(available - lanes.actorsTop(), fewRows());
    // ADR-3012: a revealed track scrolls into view, once, the frame after its groups opened.
    if (!revealActor_.empty()) {
        if (const int at = rows_.rowOf(seq::GroupMember::actor(revealActor_)); at >= 0) {
            const auto i = static_cast<std::size_t>(at);
            const float top = lanes.rowOffset(i);
            const float bottom = top + lanes.rowHeight(i);
            if (top < rowScroll_) {
                rowScroll_ = top;
            } else if (bottom > rowScroll_ + lanes.tracksHeight()) {
                rowScroll_ = bottom - lanes.tracksHeight();
            }
        }
        revealActor_.clear();
    }
    rowScroll_ = std::clamp(rowScroll_, 0.0f, lanes.maxRowScroll());
    lanes.rowScroll = rowScroll_;
    const float height = lanes.height();
    const float width = std::max(total - lanes.gutter, 80.0f);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float axisX = origin.x + lanes.gutter;
    ImGui::InvisibleButton("strip", ImVec2(total, height),
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    const bool hovered = ImGui::IsItemHovered();
    // ADR-2901: the wheel over the track rows scrolls the rows when there are more than fit, and not the panel under
    // them. Shift+wheel stays the sideways scroll it was.
    {
        const ImGuiIO& io = ImGui::GetIO();
        const float overY = io.MousePos.y - origin.y;
        if (hovered && !io.KeyShift && lanes.maxRowScroll() > 0.0f && overY >= lanes.actorsTop() &&
            overY < lanes.tracksBottom()) {
            ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
            if (io.MouseWheel != 0.0f) {
                rowScroll_ = std::clamp(rowScroll_ - io.MouseWheel * 3.0f * lanes.rowPitch(), 0.0f, lanes.maxRowScroll());
                lanes.rowScroll = rowScroll_;
            }
        }
    }
    ImDrawList* draw = ImGui::GetWindowDrawList();

    // Time axis. `view_` is the leftmost second; `zoom_` how many screens the piece takes.
    const double span = duration / static_cast<double>(std::max(zoom_, 0.01f));

    // ---- a zoom keeps the playhead where it is, when catch is on ---------------------------------
    //
    // The toolbar's sliders run before this, so by the time the axis is computed the zoom has
    // already changed and `lastSpan_` still holds the one the current `view_` was chosen for. That
    // is exactly the pair `viewAfterZoom` needs, and taking it here rather than beside the slider
    // means the grip under the lanes and any future zoom gesture get the same behaviour without
    // each having to remember to ask for it.
    //
    // Only when catch is on. Zooming about the left edge is the right default for somebody reading
    // a whole piece; zooming about the playhead is what you want when you are following it.
    if (catchPlayhead_ && lastSpan_ > 0.0 && std::abs(span - lastSpan_) > 1e-9) {
        view_ = viewAfterZoom(view_, lastSpan_, span, engine.timelineClock().seconds, duration);
    }
    lastSpan_ = span;
    lastDuration_ = duration;

    // ---- the view follows a seek ---------------------------------------------------------------
    //
    // Return sends the playhead to 0:00. Zoomed in at 2:14 that used to leave the strip exactly
    // where it was, showing two minutes of timeline with no playhead anywhere in it, and the only
    // way back was to drag -- so the one key whose whole job is "go to the start" did not take you
    // there.
    //
    // A *seek*, not playback. Time advancing by about a frame is the transport doing its job and
    // must not drag the strip around under a pointer that is mid-edit; time jumping is somebody
    // asking to be somewhere else. `kSeekJumpSeconds` is a generous several frames, so a stutter or
    // a slow frame is never mistaken for a seek.
    //
    // And only when the playhead is *off screen*. A seek to somewhere already visible leaves the
    // view alone, because scrolling under a person who can already see where they landed is motion
    // for its own sake.
    //
    // Zoom is untouched by all of this -- the request was to follow the playhead, not to reframe.
    {
        const double now = engine.timelineClock().seconds;
        const bool seeked = std::abs(now - lastClock_) > kSeekJumpSeconds;
        lastClock_ = now;
        if (seeked && (now < view_ || now > view_ + span)) {
            // Landed a little in from the left edge rather than hard against it, so what comes
            // immediately before the new position is visible too -- which is what you want after
            // seeking to a section boundary or a cut.
            view_ = now - span * kSeekLead;
        } else if (catchPlayhead_ || catchUpNow_) {
            // Logic's catch: follow while it *plays*, which the rule above deliberately does not,
            // and page rather than centre. `caughtView` returns the view unchanged for most of a
            // screen, so this is a comparison and an assignment on the frames where nothing moves.
            view_ = caughtView(view_, span, now, duration);
        }
        catchUpNow_ = false;
    }

    view_ = std::clamp(view_, 0.0, std::max(0.0, duration - span));
    const auto toX = [&](double seconds) {
        return axisX + static_cast<float>((seconds - view_) / span) * width;
    };
    const auto toTime = [&](float x) {
        return view_ + static_cast<double>((x - axisX) / width) * span;
    };
    const float axisRight = axisX + width;

    draw->AddRectFilled(origin, ImVec2(origin.x + total, origin.y + height), pal.ground, 4.0f);

    stripRect_ = StripRect{.x = origin.x,
                           .y = origin.y,
                           .width = total,
                           .height = height,
                           .gutter = lanes.gutter,
                           .shotsTop = lanes.shotsTop(),
                           .rulerHeight = kRulerHeight,
                           .hovered = hovered,
                           .visibleHeight = std::min(height, ImGui::GetWindowPos().y +
                                                                 ImGui::GetWindowSize().y - origin.y),
                           .toolbarHeight = origin.y - (ImGui::GetWindowPos().y - ImGui::GetScrollY()),
                           .viewSeconds = view_,
                           .spanSeconds = span};
    trackArea_ = TrackArea{.y = origin.y + lanes.actorsTop(),
                           .height = lanes.tracksHeight(),
                           .scroll = lanes.rowScroll,
                           .maxScroll = lanes.maxRowScroll(),
                           .rows = rows_.size()};

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const float localX = mouse.x - origin.x;
    const float localY = mouse.y - origin.y;
    const StripLane hoverLane = hovered ? lanes.at(localY) : StripLane::None;
    const bool overGutter = hovered && lanes.inGutter(localX);
    const bool overAxis = hovered && !overGutter;
    const double mouseTime = toTime(mouse.x);

    // Hit-tested once, while the lanes are drawn, and then used three times: for the hover
    // treatment, for the cursor, and for what a right-click's menu is about. They were three
    // separate tests, which is the shape ADR-103 records as having produced a click that scrubbed
    // and moved the audio at the same time.
    ImGuiMouseCursor wantCursor = ImGuiMouseCursor_Arrow;
    int hoverBlock = -1;    // index within whichever lane the pointer is over
    int hoverActorRow = -1; // which actor lane, when the pointer is over one

    // ---- lane backgrounds and the header column (the brief's section 12) ------------------------
    //
    // Structure rather than borders. Each lane gets a surface a shade off the strip's own and the
    // gaps between them stay the ground colour, so the rows separate without a grid drawn over the
    // music. A border per lane was tried and it reads as a spreadsheet.
    const auto laneBackground = [&](float top, float h, bool emphasised) {
        draw->AddRectFilled(ImVec2(axisX, origin.y + top), ImVec2(axisRight, origin.y + top + h),
                            emphasised ? mixColour(pal.lane, pal.panel, 0.45f) : pal.lane, 2.0f);
    };
    // The header itself. `accentLine` marks the lane the selection is in, which is the one piece of
    // state a header carries that the lane cannot show on its own when it happens to be empty.
    const auto laneHeader = [&](float top, float h, const char* label, bool active) {
        if (lanes.gutter <= 0.0f) {
            return std::pair<ImVec2, ImVec2>{ImVec2(0, 0), ImVec2(0, 0)};
        }
        const ImVec2 a(origin.x, origin.y + top);
        const ImVec2 b(origin.x + lanes.gutter - 1.0f, origin.y + top + h);
        const bool over = hovered && overGutter && localY >= top && localY < top + h;
        draw->AddRectFilled(a, b, interactionFill(pal.panel, over, active, false), 2.0f);
        if (active) {
            // A three-point bar rather than a fill: the header's job is to name the lane, and a
            // header that lights up as strongly as a selected clip competes with the clip.
            draw->AddRectFilled(a, ImVec2(a.x + 3.0f, b.y), pal.accent, 1.0f);
        }
        draw->PushClipRect(ImVec2(a.x + 7.0f, a.y), ImVec2(b.x - 4.0f, b.y), true);
        draw->AddText(ImVec2(a.x + 9.0f, a.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
                      active ? pal.text : pal.textMuted, label);
        draw->PopClipRect();
        return std::pair<ImVec2, ImVec2>{a, b};
    };

    // ---- the ruler (the brief's section 11) -----------------------------------------------------
    //
    // Two tick sizes, because one is a row of scratches. The major ticks carry the labels and run
    // the full height of the strip as a hairline, so a boundary can be read against them; the minor
    // ticks live in the ruler only. Which two is `rulerTicks`, over a 1-2-5 ladder, so the labels
    // never collide and the minors never close into a grey band -- both of which the single fixed
    // ladder here before did at the ends of its zoom range.
    draw->AddRectFilled(ImVec2(axisX, origin.y), ImVec2(axisRight, origin.y + kRulerHeight + kMarkerHeight),
                        mixColour(pal.ground, pal.panel, 0.7f), 0.0f);
    const RulerTicks ticks = rulerTicks(span, width);
    if (ticks.minor > 0.0) {
        for (double t = std::floor(view_ / ticks.minor) * ticks.minor; t <= view_ + span; t += ticks.minor) {
            const float x = toX(t);
            if (x < axisX || x > axisRight) {
                continue;
            }
            draw->AddLine(ImVec2(x, origin.y + kRulerHeight - 4.0f), ImVec2(x, origin.y + kRulerHeight),
                          pal.border);
        }
    }
    for (double t = std::floor(view_ / ticks.major) * ticks.major; t <= view_ + span; t += ticks.major) {
        const float x = toX(t);
        if (x < axisX - 1.0f || x > axisRight) {
            continue;
        }
        draw->AddLine(ImVec2(x, origin.y + kRulerHeight - 8.0f), ImVec2(x, origin.y + kRulerHeight),
                      pal.textMuted);
        // The hairline through the lanes, faint enough to read a clip over.
        draw->AddLine(ImVec2(x, origin.y + lanes.lanesTop()), ImVec2(x, origin.y + height),
                      mixColour(pal.ground, pal.border, 0.45f));
        char label[24];
        // Sub-second divisions get a decimal, because "0:03" three times running is not a ruler.
        if (ticks.major < 1.0) {
            std::snprintf(label, sizeof(label), "%d:%05.2f", static_cast<int>(t / 60.0),
                          std::fmod(t, 60.0));
        } else {
            std::snprintf(label, sizeof(label), "%d:%02d", static_cast<int>(t / 60.0),
                          static_cast<int>(std::fmod(t, 60.0)));
        }
        draw->AddText(ImVec2(x + 4.0f, origin.y + 3.0f), pal.textMuted, label);
    }
    if (lanes.gutter > 0.0f) {
        // The ruler's own header names the unit, so nobody has to infer it from the labels.
        draw->AddRectFilled(origin, ImVec2(origin.x + lanes.gutter - 1.0f, origin.y + kRulerHeight + kMarkerHeight),
                            pal.panel, 2.0f);
        draw->AddText(ImVec2(origin.x + 9.0f, origin.y + 3.0f), pal.textMuted, "min:sec");
    }

    // ---- beats and markers (spec 19, 20) ----
    const float markerTop = origin.y + kRulerHeight;
    const std::vector<double>& beatTimes = beats(engine);
    if (!beatTimes.empty()) {
        // Only draw beats when they are far enough apart to read as beats rather than as a fill.
        const double firstGap = beatTimes.size() > 1 ? beatTimes[1] - beatTimes[0] : 1.0;
        if (firstGap / span * static_cast<double>(width) >= 3.0) {
            for (const double beat : beatTimes) {
                const float x = toX(beat);
                if (x < axisX || x > axisRight) {
                    continue;
                }
                draw->AddLine(ImVec2(x, markerTop + kMarkerHeight - 5.0f),
                              ImVec2(x, markerTop + kMarkerHeight), mixColour(pal.lane, pal.accent, 0.5f));
            }
        }
    }
    for (const seq::Marker& marker : piece.markers) {
        if (marker.kind != seq::MarkerKind::Section && marker.kind != seq::MarkerKind::Cue) {
            continue;
        }
        // Section markers are derived from the structure, and when the structure has a lane of its
        // own that lane already draws every one of them with a name and a boundary line. Drawing
        // both is the same information twice, in two places, with the labels overlapping.
        if (marker.kind == seq::MarkerKind::Section && lanes.hasSections) {
            continue;
        }
        const float x = toX(marker.timeSeconds);
        if (x < axisX - 40.0f || x > axisRight) {
            continue;
        }
        const ImU32 colour = marker.kind == seq::MarkerKind::Section ? pal.success : pal.warning;
        draw->AddLine(ImVec2(x, markerTop), ImVec2(x, origin.y + height), colour);
        draw->AddText(ImVec2(x + 3.0f, markerTop), colour, marker.name.c_str());
    }

    // ---- the section lane (ADR-216) ----
    //
    // The song's own shape, directly under the ruler. Each section is a block; the line between two
    // blocks is the boundary and is what a drag grabs. A boundary is drawn as a full-height line
    // through the whole strip because that is what it is for: seeing whether a cut lands on one.
    // ADR-247: the FILM's sections, not the detector's report.
    //
    // This lane edited `piece.structure` until now -- the analysis -- while everything downstream
    // cut from `piece.sectionTimeline`. So dragging a boundary here moved a number nothing read:
    // the lane looked authoritative and was decorative. The two models are deliberately separate
    // (a detection is evidence, a timeline is what a person decided), and the lane belongs to the
    // one a person is deciding in.
    const auto& sections = piece.sectionTimeline.sections;
    if (!sections.empty()) {
        const float top = origin.y + lanes.sectionsTop();
        const float bottom = top + lanes.sectionLaneHeight;
        laneBackground(lanes.sectionsTop(), lanes.sectionLaneHeight, false);
        laneHeader(lanes.sectionsTop(), lanes.sectionLaneHeight, "Sections",
                   selection_ == Selection::Section);
        for (std::size_t i = 0; i < sections.size(); ++i) {
            const song::Section& section = sections[i];
            ImVec2 a(toX(section.startSeconds), top);
            ImVec2 b(toX(section.endSeconds), bottom);
            if (b.x < axisX || a.x > axisRight) {
                continue;
            }
            a.x = std::max(a.x, axisX);
            b.x = std::min(b.x, axisRight);
            const bool isSelected = selection_ == Selection::Section && selected_ == static_cast<int>(i);
            const bool isHovered = hoverLane == StripLane::Sections && overAxis && mouse.x >= a.x &&
                                   mouse.x <= b.x;
            if (isHovered) {
                hoverBlock = static_cast<int>(i);
            }
            const song::SectionType* type = piece.shotLanguage.type(section.type);
            draw->AddRectFilled(
                a, b,
                sectionColour(type != nullptr ? type->category : song::SectionCategory::Custom,
                              isSelected, isHovered),
                2.0f);
            if (section.authored || section.edited != song::SectionField::None) {
                // A person's section is marked, because whether the analyzer or a person decided a
                // boundary is the single most useful thing to know before pressing Analyze again.
                draw->AddRect(ImVec2(a.x + 1.0f, a.y + 1.0f), ImVec2(b.x - 1.0f, b.y - 1.0f),
                              pal.warning, 2.0f);
            }
            if (b.x - a.x > 26.0f) {
                draw->PushClipRect(a, ImVec2(b.x - 3.0f, b.y), true);
                draw->AddText(ImVec2(a.x + 5.0f, a.y + 3.0f), pal.text,
                              piece.shotLanguage.displayName(section).c_str());
                draw->PopClipRect();
            }
        }
        // The boundaries, over the blocks and down the whole strip.
        for (std::size_t i = 1; i < sections.size(); ++i) {
            const float x = toX(sections[i].startSeconds);
            if (x < axisX || x > axisRight) {
                continue;
            }
            const bool dragging = drag_ == Drag::SectionBoundary && dragIndex_ == static_cast<int>(i);
            const bool nearPointer = overAxis && hoverLane == StripLane::Sections &&
                                     std::fabs(mouse.x - x) <= kEdgeGrab;
            if (nearPointer) {
                // A boundary is the one thing in this lane that resizes, and it beats the block
                // underneath it for the cursor as well as for the click.
                wantCursor = ImGuiMouseCursor_ResizeEW;
            }
            draw->AddLine(ImVec2(x, top), ImVec2(x, origin.y + height),
                          dragging || nearPointer ? pal.warning : pal.borderStrong,
                          dragging || nearPointer ? 2.0f : 1.0f);
        }
    }

    // ---- the audio lane ----
    //
    // First, above the shots, because the song is what everything below it is cut to: a shot
    // boundary that does not land on anything in the waveform is the thing an author most needs to
    // be able to see, and it is only visible when the two are adjacent.
    //
    // **A clip is a box and its waveform is drawn inside it.** That is what an audio clip looks like
    // in every tool that has one, and both of the ways this was got wrong came from separating them:
    // clips drawn as blocks *on* a full-width waveform stole the click that scrubs, and clips moved
    // to a lane of their own left the waveform floating above the box it belongs to.
    float laneY = origin.y + lanes.audioTop();
    if (hasAudio) {
        const audio::WaveformSummary& wave = waveform(engine);
        laneBackground(lanes.audioTop(), lanes.audioLaneHeight, false);
        laneHeader(lanes.audioTop(), lanes.audioLaneHeight, "Audio", audioSelected_ >= 0);
        const float mid = laneY + lanes.audioLaneHeight * 0.5f;
        const float halfHeight = lanes.audioLaneHeight * 0.5f - 3.0f;
        const double perPixel = span / static_cast<double>(width);

        for (std::size_t i = 0; i < engine.audioClips().size(); ++i) {
            const audio::AudioClip& clip = engine.audioClips()[i];
            const double end = audio::clipEndSeconds(clip, engine.clipSource(clip.file).get());
            const ImVec2 lo(std::max(toX(clip.startSeconds), axisX), laneY);
            const ImVec2 hi(std::min(toX(end), axisRight), laneY + lanes.audioLaneHeight);
            if (hi.x <= lo.x) {
                continue;
            }
            const bool chosen = isChosen(Selection::Clip, static_cast<int>(i));
            const bool over = hoverLane == StripLane::Audio && overAxis && mouse.x >= lo.x &&
                              mouse.x <= hi.x;
            if (over) {
                hoverBlock = static_cast<int>(i);
            }
            // The clip's body is not draggable (see the interaction block below), so it gets the
            // hover *lift* that says "this one is under the pointer" and none of the grip treatment
            // the shots get. Showing a resize edge on something that cannot be resized is the
            // clearest possible way to lie about an affordance.
            const ImU32 body = clip.enabled ? mixColour(pal.lane, pal.accentMuted, 0.42f)
                                            : mixColour(pal.lane, pal.panel, 0.5f);
            draw->AddRectFilled(lo, hi, interactionFill(body, over, chosen, false), 3.0f);

            // The waveform, inside the box and clipped to it.
            draw->PushClipRect(lo, hi, true);
            const ImU32 ink = clip.enabled ? mixColour(pal.accent, pal.text, 0.25f)
                                           : pal.textDisabled;
            for (int px = static_cast<int>(lo.x); px <= static_cast<int>(hi.x); ++px) {
                const double from = toTime(static_cast<float>(px));
                const auto [low, high] = wave.peak(from, from + perPixel);
                if (low == 0.0f && high == 0.0f) {
                    continue;
                }
                const float x = static_cast<float>(px) + 0.5f;
                // Clamped rather than scaled by the peak: a waveform whose height depends on the
                // loudest moment in view changes shape as you scroll, which makes it useless for
                // finding a moment again.
                const float top = mid - std::min(high, 1.0f) * halfHeight;
                const float bottom = mid - std::max(low, -1.0f) * halfHeight;
                draw->AddLine(ImVec2(x, top), ImVec2(x, std::max(bottom, top + 1.0f)), ink);
            }
            draw->AddLine(ImVec2(lo.x, mid), ImVec2(hi.x, mid), mixColour(pal.lane, pal.text, 0.18f));
            const std::string clipLabel = clip.name.empty() ? clip.file.filename().string() : clip.name;
            draw->AddText(ImVec2(lo.x + 5.0f, lo.y + 2.0f),
                          clip.enabled ? pal.text : pal.textDisabled, clipLabel.c_str());
            if (!clip.enabled) {
                draw->AddText(ImVec2(lo.x + 5.0f, lo.y + 2.0f + ImGui::GetTextLineHeight()),
                              pal.textDisabled, "muted");
            }
            draw->PopClipRect();

            if (chosen) {
                // **Yellow, and thicker.** The shared `interactionOutline` accent is a blue that
                // reads well against the shot lane's blues and disappears against the waveform,
                // which is the same blue family -- a selected clip was indistinguishable from an
                // unselected one. This is the one lane whose content is a picture rather than a
                // label, so its selection has to be a colour the picture does not contain.
                draw->AddRect(lo, hi, kClipSelected, 3.0f, 0, 2.5f);
            } else if (const ImU32 outline = interactionOutline(over, false, false); outline != 0) {
                draw->AddRect(lo, hi, outline, 3.0f, 0, 1.0f);
            } else {
                draw->AddRect(lo, hi, pal.border, 3.0f);
            }
        }
    }
    laneY = origin.y + lanes.shotsTop();

    // ---- shots (spec 29) ----
    //
    // The one lane whose blocks move and resize, so it is the one lane that has to *say* so. The
    // grips are drawn only under the pointer: two vertical pips on every shot edge at rest would be
    // a picket fence, and the affordance is needed at the moment somebody reaches for it.
    laneBackground(lanes.shotsTop(), lanes.laneHeight, true);
    laneHeader(lanes.shotsTop(), lanes.laneHeight, "Shots", selection_ == Selection::Shot);
    const double now = engine.timelineClock().seconds;
    for (std::size_t i = 0; i < piece.shots.size(); ++i) {
        const seq::Shot& shot = piece.shots[i];
        ImVec2 a(toX(shot.startSeconds), laneY);
        ImVec2 b(toX(shot.endSeconds()), laneY + lanes.laneHeight);
        if (b.x < axisX || a.x > axisRight) {
            continue;
        }
        const float trueLeft = a.x;
        const float trueRight = b.x;
        a.x = std::max(a.x, axisX);
        b.x = std::min(b.x, axisRight);
        const bool isSelected = isChosen(Selection::Shot, static_cast<int>(i));
        const bool dragging = dragIndex_ == static_cast<int>(i) &&
                              (drag_ == Drag::MoveShot || drag_ == Drag::TrimShotStart ||
                               drag_ == Drag::TrimShotEnd);
        const BlockZone zone = (hoverLane == StripLane::Shots && overAxis)
                                   ? blockZoneAt(mouse.x, trueLeft, trueRight, kEdgeGrab)
                                   : BlockZone::None;
        const bool over = zone != BlockZone::None;
        if (over) {
            hoverBlock = static_cast<int>(i);
            wantCursor = cursorForBlockZone(zone);
        }
        // A shot that is on screen right now: a wash, not an outline, so it does not compete with
        // the selection.
        const bool playing = now >= shot.startSeconds && now < shot.endSeconds();
        draw->AddRectFilled(a, b, interactionFill(shotColour(static_cast<int>(i)), over, isSelected,
                                                  dragging), 3.0f);
        if (playing) {
            draw->AddRectFilled(a, b, pal.playing, 3.0f);
        }
        if (b.x - a.x > 24.0f) {
            draw->PushClipRect(a, ImVec2(b.x - 3.0f, b.y), true);
            draw->AddText(ImVec2(a.x + 6.0f, a.y + 4.0f), pal.text, shot.name.c_str());
            draw->PopClipRect();
        }
        // A fade is drawn where it happens, so a dip to black is visible without opening anything.
        if (shot.in.kind == seq::TransitionKind::FadeIn && shot.in.seconds > 0.0) {
            draw->AddRectFilled(a, ImVec2(toX(shot.startSeconds + shot.in.seconds), b.y),
                                IM_COL32(0, 0, 0, 140), 3.0f);
        }
        if (shot.out.kind == seq::TransitionKind::FadeOut && shot.out.seconds > 0.0) {
            draw->AddRectFilled(ImVec2(toX(shot.endSeconds() - shot.out.seconds), a.y), b,
                                IM_COL32(0, 0, 0, 140), 3.0f);
        }
        drawEdgeGrip(draw, a, b, zone, dragging ? drag_ : Drag::None, true);
        if (const ImU32 outline = interactionOutline(over, isSelected, dragging); outline != 0) {
            draw->AddRect(a, b, outline, 3.0f, 0, (isSelected || dragging) ? 2.0f : 1.0f);
        } else {
            draw->AddRect(a, b, pal.border, 3.0f);
        }
    }
    // ---- contacts (ADR-3234) ----
    //
    // What touched what, from the latest reading of the piece: a tick where each contact begins, and a line for as
    // long as a body stays against something. A reading an edit has overtaken is drawn faint until the next one.
    {
        const app::ContactScans& scans = *engine.contactScans();
        const std::shared_ptr<const app::ContactScan> scan = scans.latest();
        contacts_.refresh(scan);
        const app::ContactScanKey key = app::contactScanKey(engine);
        const bool current = scan != nullptr && scan->key == key;
        const bool reading = !scans.running().job.empty();
        const float top = lanes.contactsTop();
        const float h = lanes.contactLaneHeight;
        laneBackground(top, h, false);
        const auto [ha, hb] = laneHeader(top, h, "Contacts", false);
        contactsFind_ = !current && !reading && client != nullptr && availability != nullptr &&
                        availability->gate(session::tool::contact_summary).enabled();
        if (lanes.gutter > 0.0f) {
            // The button that reads the piece again: always here, live when there is something to read.
            const ImVec2 at(hb.x - 11.0f, 0.5f * (ha.y + hb.y));
            const bool over = overGutter && hoverLane == StripLane::Contacts && mouse.x >= hb.x - 20.0f;
            const ImU32 ink = contactsFind_ ? (over ? pal.text : pal.textMuted) : pal.textDisabled;
            const float turn = reading ? static_cast<float>(std::fmod(ImGui::GetTime(), 1.0)) * 6.2831853f : 0.0f;
            const float r = std::min(4.5f, 0.32f * h);
            draw->PathArcTo(at, r, turn + 0.6f, turn + 5.6f, 12);
            draw->PathStroke(ink, 0, 1.5f);
            const ImVec2 tip(at.x + r * std::cos(turn + 5.6f), at.y + r * std::sin(turn + 5.6f));
            draw->AddTriangleFilled(ImVec2(tip.x - 2.6f, tip.y - 1.0f), ImVec2(tip.x + 2.6f, tip.y - 1.0f),
                                    ImVec2(tip.x, tip.y + 2.8f), ink);
            if (over) {
                ImGui::SetTooltip("%s", reading ? "Finding contacts" : (current ? "Contacts are up to date" : "Find contacts"));
            }
        }
        const double perPixel = span / static_cast<double>(width);
        const auto& marks = contacts_.marks();
        const auto ink = [&](const ContactMark& m) {
            const ImU32 c = m.missed ? pal.warning
                            : m.kind == contact::Kind::Foot ? pal.accent
                            : m.kind == contact::Kind::Body ? pal.success
                                                            : pal.text;
            return current ? c : mixColour(pal.lane, c, 0.35f);
        };
        const float y0 = origin.y + top;
        draw->PushClipRect(ImVec2(axisX, y0), ImVec2(axisRight, y0 + h), true);
        const auto [first, last] = contacts_.between(-1.0, view_ + span);
        for (std::size_t i = first; i < last; ++i) {
            const ContactMark& m = marks[i];
            if (m.kind == contact::Kind::Body && m.end > view_) {
                draw->AddRectFilled(ImVec2(std::max(toX(m.begin), axisX), y0 + h - 4.0f),
                                    ImVec2(std::min(std::max(toX(m.end), toX(m.begin) + 1.0f), axisRight), y0 + h - 2.0f), ink(m));
            }
        }
        // One tick to a pixel: a crowded second is a solid stretch, not thousands of lines on one another.
        const auto [seen, end] = contacts_.between(view_, view_ + span);
        double drawnTo = -1.0;
        for (std::size_t i = seen; i < end; ++i) {
            const ContactMark& m = marks[i];
            if (m.begin < drawnTo && !m.missed) {
                continue;
            }
            const float x = std::floor(toX(m.begin)) + 0.5f;
            draw->AddLine(ImVec2(x, y0 + 2.0f), ImVec2(x, y0 + h - (m.kind == contact::Kind::Body ? 4.0f : 5.0f)), ink(m), m.missed ? 2.0f : 1.0f);
            drawnTo = m.begin + perPixel;
        }
        contactHover_ = overAxis && hoverLane == StripLane::Contacts ? contacts_.nearest(mouseTime, 5.0 * perPixel) : std::nullopt;
        if (contactHover_) {
            const float x = std::floor(toX(marks[*contactHover_].begin)) + 0.5f;
            draw->AddLine(ImVec2(x, y0), ImVec2(x, y0 + h), pal.text, 2.0f);
            wantCursor = ImGuiMouseCursor_Hand;
        }
        draw->PopClipRect();
        if (contactHover_) {
            ImGui::SetTooltip("%s", contacts_.label(*contactHover_).c_str());
        }
        contactsArea_ = ContactsArea{.x = axisX, .y = y0, .width = width, .height = h,
                                     .findX = lanes.gutter > 0.0f ? hb.x - 11.0f : -1.0f, .find = contactsFind_, .reading = reading,
                                     .current = current};
    }
    laneY = origin.y + lanes.actorsTop();

    // ---- the track rows: one lane per actor, showing its clip cues (spec 13), and a header per group ----
    //
    // ADR-2900/2901: only the rows in the viewport are drawn, clipped to it, so a cast of five hundred costs what the
    // twenty in view cost. Every position comes from `lanes.rowTop`, which the hit test reads too.
    rowRects_.clear();
    renameW_ = 0.0f;
    const auto [firstRow, lastRow] = lanes.visibleRows();
    const float tracksTopY = origin.y + lanes.actorsTop();
    const float tracksBottomY = origin.y + lanes.tracksBottom();
    const int hoverRowIndex = hovered ? lanes.rowAt(localY) : -1;
    if (lastRow > firstRow) {
        draw->PushClipRect(ImVec2(origin.x, tracksTopY), ImVec2(origin.x + total, tracksBottomY), true);
    }
    const double endOfPiece = piece.duration();
    const std::function<float(std::string_view)> measureText = [](std::string_view text) {
        return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
    };
    for (std::size_t ri = firstRow; ri < lastRow; ++ri) {
        const seq::GroupRow& row = rows_[ri];
        const float laneTop = lanes.rowTop(ri);
        const float rowH = lanes.rowHeight(ri);
        const float indent = static_cast<float>(row.depth) * kGroupIndent;
        const bool picked =
            std::find(rowPicked_.begin(), rowPicked_.end(), memberOf(row)) != rowPicked_.end();
        // ADR-3011: the colour the row wears -- its group's, or the nearest coloured group's above it, a shade lighter for
        // each level down, so nested groups read apart without a second colour.
        const ImU32 accent = row.accent ? mixColour(static_cast<ImU32>(groupColourAbgr(*row.accent)), pal.text,
                                                    std::min(0.12f * static_cast<float>(row.accentDepth), 0.36f))
                                        : 0;
        if (row.kind == seq::GroupRow::Kind::Group || row.kind == seq::GroupRow::Kind::Section) {
            const bool isSection = row.kind == seq::GroupRow::Kind::Section;
            const seq::TrackGroup* group = isSection ? nullptr : engine.timelineGroups().find(row.id);
            const ImU32 tint = accent != 0 ? accent : (isSection ? pal.textMuted : pal.accent);
            draw->AddRectFilled(ImVec2(axisX, origin.y + laneTop), ImVec2(axisRight, origin.y + laneTop + rowH),
                                mixColour(pal.lane, tint, 0.10f), 2.0f);
            if (row.collapsed) {
                // ADR-2970: a folded group shows where the tracks inside it are active, one bar per run of pixel columns
                // with the same count, as tall and as bright as that count is of the group's busiest moment.
                const seq::ActivityLane* overview = activity_.lane(row.id);
                const int columns = std::max(1, static_cast<int>(width));
                const float perColumn = width / static_cast<float>(columns);
                seq::activityRuns(activity_, row.id, view_, span, columns, activityRuns_);
                const float peak = overview != nullptr ? static_cast<float>(std::max<std::uint32_t>(overview->peak(), 1)) : 1.0f;
                const float bottom = origin.y + laneTop + rowH;
                for (const seq::ActivityRun& run : activityRuns_) {
                    // Denser is taller and brighter: low, moderate and high activity read apart at a glance.
                    const float density = static_cast<float>(run.count) / peak;
                    const float h = rowH * (0.35f + 0.65f * density);
                    draw->AddRectFilled(ImVec2(axisX + perColumn * static_cast<float>(run.first), bottom - h),
                                        ImVec2(axisX + perColumn * static_cast<float>(run.last), bottom),
                                        mixColour(pal.lane, tint, 0.45f + 0.45f * density));
                }
                // The count under the pointer, and a hand: a click there opens the group at that moment.
                if (overAxis && hoverLane == StripLane::Actors && hoverRowIndex == static_cast<int>(ri) &&
                    drag_ == Drag::None && mouse.x < axisRight - kRowScrollbarWidth) {
                    const int column = std::clamp(static_cast<int>((mouse.x - axisX) / perColumn), 0, columns - 1);
                    const double from = view_ + span * static_cast<double>(column) / static_cast<double>(columns);
                    const std::uint32_t n = activity_.countIn(row.id, from, from + span / static_cast<double>(columns));
                    if (n > 0) {
                        activityShown_ = fmt::format("{} of {} tracks active", n, row.trackCount);
                        tooltipUnformatted(activityShown_.c_str());
                        wantCursor = ImGuiMouseCursor_Hand;
                    }
                }
            }
            const bool dropInto = drag_ == Drag::MoveRows && rowDragMoved_ && rowDrop_.valid &&
                                  rowDrop_.into == static_cast<int>(ri);
            std::string label = group != nullptr ? group->name
                                : isSection       ? std::string(row.id == seq::kSectionParams ? "Parameters" : "Routes")
                                                  : row.id;
            const auto [ha, hb] = laneHeader(laneTop, rowH, "", picked || dropInto);
            if (lanes.gutter > 0.0f) {
                // The fold arrow, then the name and how many tracks are inside.
                const float cx = ha.x + 12.0f + indent;
                const float cy = (ha.y + hb.y) * 0.5f;
                const ImU32 arrow = pal.textMuted;
                if (row.collapsed) {
                    draw->AddTriangleFilled(ImVec2(cx - kFoldArrow * 0.6f, cy - kFoldArrow),
                                            ImVec2(cx - kFoldArrow * 0.6f, cy + kFoldArrow),
                                            ImVec2(cx + kFoldArrow, cy), arrow);
                } else {
                    draw->AddTriangleFilled(ImVec2(cx - kFoldArrow, cy - kFoldArrow * 0.6f),
                                            ImVec2(cx + kFoldArrow, cy - kFoldArrow * 0.6f),
                                            ImVec2(cx, cy + kFoldArrow), arrow);
                }
                if (accent != 0) {
                    draw->AddRectFilled(ImVec2(ha.x, ha.y), ImVec2(ha.x + 3.0f, hb.y), tint, 1.0f);
                }
                const std::string count = fmt::format("{}", row.trackCount);
                float countWidth = ImGui::CalcTextSize(count.c_str()).x;
                if (group != nullptr && group->locked) {
                    // ADR-3011: a locked group says so beside its count.
                    const float lockW = ImGui::CalcTextSize(kit::icon::kLock).x;
                    draw->AddText(ImVec2(hb.x - countWidth - lockW - 10.0f, ha.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f),
                                  pal.textMuted, kit::icon::kLock);
                    countWidth += lockW + 6.0f;
                }
                const float textY = ha.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f;
                if (renaming_ != row.id) {
                    draw->PushClipRect(ImVec2(cx + 8.0f, ha.y), ImVec2(hb.x - countWidth - 8.0f, hb.y), true);
                    draw->AddText(ImVec2(cx + 9.0f, textY), picked ? pal.text : mixColour(pal.textMuted, pal.text, 0.5f),
                                  label.c_str());
                    draw->PopClipRect();
                }
                draw->AddText(ImVec2(hb.x - countWidth - 5.0f, textY), pal.textDisabled, count.c_str());
                rowRects_.push_back(RowRect{.group = !isSection,
                                            .kind = isSection ? "section" : "group",
                                            .id = row.id,
                                            .label = label,
                                            .depth = row.depth,
                                            .collapsed = row.collapsed,
                                            .x = ha.x,
                                            .y = ha.y,
                                            .width = hb.x - ha.x,
                                            .height = hb.y - ha.y,
                                            .axisX = axisX,
                                            .axisWidth = width,
                                            .arrowX = cx,
                                            .locked = row.locked,
                                            .accent = row.accent.value_or(0)});
                if (renaming_ == row.id) {
                    renameX_ = cx + 6.0f;
                    renameY_ = ha.y;
                    renameW_ = std::max(40.0f, hb.x - renameX_ - 2.0f);
                    renameH_ = hb.y - ha.y;
                }
            }
            continue;
        }
        if (row.kind == seq::GroupRow::Kind::Param || row.kind == seq::GroupRow::Kind::Route) {
            // ADR-3050: a parameter track's row shows where its value moves and its keys; a route's shows that it acts
            // across the piece (it follows its signal at every moment) while it is enabled. Neither is edited here: the
            // row is for finding, grouping and folding.
            const bool isParam = row.kind == seq::GroupRow::Kind::Param;
            const auto item = static_cast<std::size_t>(std::max(row.item, 0));
            const auto& tracks = engine.timeline().tracks();
            const auto& labels = isParam ? items_.paramLabels : items_.routeLabels;
            if (row.item < 0 || item >= labels.size() ||
                (isParam && (item >= items_.paramAt.size() || items_.paramAt[item] >= tracks.size())) ||
                (!isParam && item >= items_.routes.size())) {
                continue; // the items changed under the cached rows this frame; they are rebuilt on the next
            }
            laneBackground(laneTop, rowH, ri % 2 == 1);
            const float y0 = origin.y + laneTop;
            const float y1 = y0 + rowH;
            const ImU32 base = accent != 0 ? accent : (isParam ? pal.accent : pal.warning);
            if (isParam) {
                const params::Track& track = tracks[items_.paramAt[item]];
                if (track.timeBase != params::TimeBase::Seconds) {
                    // Timed in beats: drawn as present across the piece, since the axis is seconds.
                    draw->AddRectFilled(ImVec2(axisX, y0 + rowH * 0.42f), ImVec2(axisRight, y0 + rowH * 0.58f),
                                        mixColour(pal.lane, base, track.enabled ? 0.30f : 0.12f), 1.0f);
                } else {
                    // The keys in view, and a bar wherever the value moves from one key to the next. Keys closer than
                    // two points apart are drawn once.
                    const double first = view_;
                    const double last = view_ + span;
                    auto it = std::lower_bound(track.keys.begin(), track.keys.end(), first,
                                               [](const params::Key& k, double t) { return k.time < t; });
                    if (it != track.keys.begin()) {
                        --it;
                    }
                    const std::size_t comps = track.component >= 0 ? 1 : 4;
                    float lastTick = -1e9f;
                    for (; it != track.keys.end() && it->time <= last; ++it) {
                        const auto next = std::next(it);
                        if (next != track.keys.end() && next->time > it->time) {
                            bool moves = false;
                            for (std::size_t c = 0; c < comps && !moves; ++c) {
                                moves = it->value[c] != next->value[c];
                            }
                            if (moves) {
                                const float xa = std::max(toX(it->time), axisX);
                                const float xb = std::min(toX(next->time), axisRight);
                                if (xb > xa) {
                                    draw->AddRectFilled(ImVec2(xa, y0 + rowH * 0.36f), ImVec2(xb, y0 + rowH * 0.64f),
                                                        mixColour(pal.lane, base, track.enabled ? 0.45f : 0.15f), 1.0f);
                                }
                            }
                        }
                        const float x = toX(it->time);
                        if (x >= axisX && x <= axisRight && x - lastTick >= 2.0f) {
                            const float cy = (y0 + y1) * 0.5f;
                            const float r = std::min(4.0f, rowH * 0.22f);
                            draw->AddQuadFilled(ImVec2(x, cy - r), ImVec2(x + r, cy), ImVec2(x, cy + r), ImVec2(x - r, cy),
                                                track.enabled ? mixColour(base, pal.text, 0.35f) : pal.textDisabled);
                            lastTick = x;
                        }
                    }
                }
            } else {
                const seq::RouteInfo& route = items_.routes[item];
                if (route.enabled) {
                    const float xb = std::min(toX(endOfPiece > 0.0 ? endOfPiece : duration), axisRight);
                    if (xb > axisX) {
                        draw->AddRectFilled(ImVec2(axisX, y0 + rowH * 0.30f), ImVec2(xb, y0 + rowH * 0.70f),
                                            mixColour(pal.lane, base, 0.30f), 2.0f);
                    }
                }
                const std::string amount = fmt::format("{:+.2f}", route.amount);
                draw->AddText(ImVec2(axisX + 6.0f, y0 + (rowH - ImGui::GetTextLineHeight()) * 0.5f),
                              route.enabled ? pal.textMuted : pal.textDisabled, amount.c_str());
            }
            const auto [ha, hb] = laneHeader(laneTop, rowH, "", picked);
            if (lanes.gutter > 0.0f) {
                const float textX = ha.x + 9.0f + indent + (row.depth > 0 ? 8.0f : 0.0f);
                if (accent != 0) {
                    draw->AddRectFilled(ImVec2(textX - 8.0f, ha.y + 3.0f), ImVec2(textX - 5.0f, hb.y - 3.0f), accent, 1.0f);
                }
                const std::string& label = labels[item];
                draw->PushClipRect(ImVec2(textX - 2.0f, ha.y), ImVec2(hb.x - 4.0f, hb.y), true);
                const ImU32 nameColour = picked ? pal.text : pal.textMuted;
                draw->AddText(ImVec2(textX, ha.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f),
                              accent != 0 && !picked ? mixColour(nameColour, accent, 0.30f) : nameColour, label.c_str());
                draw->PopClipRect();
                rowRects_.push_back(RowRect{.group = false,
                                            .kind = isParam ? "param" : "route",
                                            .id = row.id,
                                            .label = label,
                                            .depth = row.depth,
                                            .x = ha.x,
                                            .y = ha.y,
                                            .width = hb.x - ha.x,
                                            .height = hb.y - ha.y,
                                            .axisX = axisX,
                                            .axisWidth = width,
                                            .locked = row.locked,
                                            .accent = row.accent.value_or(0)});
                // The whole name, for a header too narrow to show it.
                if (hoverRowIndex == static_cast<int>(ri) && overGutter && drag_ == Drag::None) {
                    tooltipUnformatted(row.id.c_str());
                }
            }
            continue;
        }
        const auto ai = static_cast<std::size_t>(row.actorIndex);
        if (ai >= piece.actors.size()) {
            continue; // the cast changed under the cached rows this frame; they are rebuilt on the next
        }
        const seq::Actor& actor = piece.actors[ai];
        const bool isSelected = isChosen(Selection::Actor, static_cast<int>(ai)) || picked;
        laneBackground(laneTop, rowH, ri % 2 == 1);
        // The actor's own header: its id, and a dot that says whether it is visible. `Actor::visible`
        // is real state the bake reads, so the dot is a control rather than a decoration -- which is
        // why it is here and why there is no mute dot on the shots lane, where there is nothing for
        // one to mean.
        if (hoverRowIndex == static_cast<int>(ri) && hoverActorRow < 0) {
            hoverActorRow = static_cast<int>(ai);
        }
        const auto [ha, hb] = laneHeader(laneTop, rowH, "", isSelected);
        if (lanes.gutter > 0.0f) {
            const float textX = ha.x + 9.0f + indent + (row.depth > 0 ? 8.0f : 0.0f);
            if (accent != 0) {
                // ADR-3011: the group's colour, carried down to its tracks as a thin bar beside the name.
                draw->AddRectFilled(ImVec2(textX - 8.0f, ha.y + 3.0f), ImVec2(textX - 5.0f, hb.y - 3.0f), accent, 1.0f);
            }
            draw->PushClipRect(ImVec2(textX - 2.0f, ha.y), ImVec2(hb.x - 20.0f, hb.y), true);
            const ImU32 nameColour = isSelected ? pal.text : pal.textMuted;
            draw->AddText(ImVec2(textX, ha.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f),
                          accent != 0 && !isSelected ? mixColour(nameColour, accent, 0.30f) : nameColour, actor.id.c_str());
            draw->PopClipRect();
            const ImVec2 dot(hb.x - 12.0f, (ha.y + hb.y) * 0.5f);
            if (row.locked) {
                // A locked track's visibility is not a control: the dot is drawn dim and does not take a click.
                draw->AddCircle(dot, 4.0f, pal.textDisabled, 12);
            } else {
                draw->AddCircleFilled(dot, 4.0f, actor.visible ? pal.success : pal.textDisabled, 12);
                if (!actor.visible) {
                    draw->AddCircle(dot, 4.0f, pal.textMuted, 12);
                }
            }
            rowRects_.push_back(RowRect{.group = false,
                                        .kind = "actor",
                                        .id = actor.id,
                                        .label = actor.id,
                                        .depth = row.depth,
                                        .x = ha.x,
                                        .y = ha.y,
                                        .width = hb.x - ha.x,
                                        .height = hb.y - ha.y,
                                        .axisX = axisX,
                                        .axisWidth = width,
                                        .locked = row.locked,
                                        .accent = row.accent.value_or(0)});
        }
        for (std::size_t c = 0; c < actor.clips.size(); ++c) {
            const seq::ClipCue& cue = actor.clips[c];
            const double to = c + 1 < actor.clips.size() ? actor.clips[c + 1].timeSeconds : endOfPiece;
            if (cue.clip.empty() || to <= cue.timeSeconds) {
                continue;
            }
            ImVec2 a(toX(cue.timeSeconds), origin.y + laneTop);
            ImVec2 b(toX(to), origin.y + laneTop + rowH);
            if (b.x < axisX || a.x > axisRight) {
                continue;
            }
            a.x = std::max(a.x, axisX);
            b.x = std::min(b.x, axisRight);
            const bool over = overAxis && hoverLane == StripLane::Actors && mouse.x >= a.x &&
                              mouse.x <= b.x && hoverRowIndex == static_cast<int>(ri);
            if (over) {
                hoverBlock = static_cast<int>(c);
                hoverActorRow = static_cast<int>(ai);
            }
            draw->AddRectFilled(a, b,
                                interactionFill(mixColour(pal.lane, pal.success, 0.34f), over,
                                                isSelected, false),
                                3.0f);
            // ADR-3010: the label says what fits in the block -- the name and its speed, the name, a shortened name, or
            // nothing -- and is clipped to the block, which ends where the next clip starts.
            if (const ClipLabel label = clipLabelFor(cue.clip, cue.speed, b.x - a.x - 9.0f, measureText);
                label.tier != ClipLabelTier::None) {
                draw->PushClipRect(a, ImVec2(b.x - 3.0f, b.y), true);
                draw->AddText(ImVec2(a.x + 6.0f, a.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f), pal.text,
                              label.text.c_str());
                draw->PopClipRect();
            }
            if (const ImU32 outline = interactionOutline(over, isSelected, false); outline != 0) {
                draw->AddRect(a, b, outline, 3.0f);
            }
        }
    }
    // Where a row drag would land: a line between rows, indented to the level it lands at (a group taking the rows
    // lights its header instead, above).
    if (drag_ == Drag::MoveRows && rowDragMoved_ && rowDrop_.valid && rowDrop_.into < 0) {
        const float y = origin.y + (rowDrop_.lineAfter < 0 ? lanes.rowTop(0) - lanes.gap * 0.5f
                                                           : lanes.rowTop(static_cast<std::size_t>(rowDrop_.lineAfter)) +
                                                                 lanes.rowHeight(static_cast<std::size_t>(rowDrop_.lineAfter)) +
                                                                 lanes.gap * 0.5f);
        const float x0 = origin.x + 6.0f + static_cast<float>(rowDrop_.depth) * kGroupIndent;
        draw->AddLine(ImVec2(x0, y), ImVec2(axisRight, y), pal.accent, 2.0f);
        draw->AddCircleFilled(ImVec2(x0, y), 3.0f, pal.accent, 10);
    }
    // The viewport's scrollbar, when the rows do not all fit: a thin thumb on the right edge of the time axis.
    if (lanes.maxRowScroll() > 0.0f) {
        const float trackH = lanes.tracksHeight();
        const float thumbH = std::max(18.0f, trackH * trackH / lanes.rowsHeight());
        const float thumbY = tracksTopY + (trackH - thumbH) * (lanes.rowScroll / lanes.maxRowScroll());
        const bool active = drag_ == Drag::RowScroll;
        const bool over = hovered && localX >= total - kRowScrollbarWidth - 2.0f && hoverLane == StripLane::Actors;
        draw->AddRectFilled(ImVec2(axisRight - kRowScrollbarWidth, thumbY), ImVec2(axisRight - 1.0f, thumbY + thumbH),
                            active ? pal.accent : (over ? pal.borderStrong : pal.border), 3.0f);
    }
    if (lastRow > firstRow) {
        draw->PopClipRect();
    }

    // ---- the overlay lane (spec 23, 26) ----
    if (!piece.overlays.empty()) {
        laneBackground(lanes.overlaysTop(), lanes.laneHeight, false);
        laneHeader(lanes.overlaysTop(), lanes.laneHeight, "Overlays", selection_ == Selection::Overlay);
        for (std::size_t i = 0; i < piece.overlays.size(); ++i) {
            const seq::OverlayCue& cue = piece.overlays[i];
            ImVec2 a(toX(cue.startSeconds), origin.y + lanes.overlaysTop());
            ImVec2 b(toX(cue.endSeconds), origin.y + lanes.overlaysTop() + lanes.laneHeight);
            if (b.x < axisX || a.x > axisRight) {
                continue;
            }
            const float trueLeft = a.x;
            const float trueRight = b.x;
            a.x = std::max(a.x, axisX);
            b.x = std::min(b.x, axisRight);
            const bool isSelected = isChosen(Selection::Overlay, static_cast<int>(i));
            const bool dragging = dragIndex_ == static_cast<int>(i) &&
                                  (drag_ == Drag::MoveOverlay || drag_ == Drag::TrimOverlayStart ||
                                   drag_ == Drag::TrimOverlayEnd);
            const BlockZone zone = (hoverLane == StripLane::Overlays && overAxis)
                                       ? blockZoneAt(mouse.x, trueLeft, trueRight, kEdgeGrab)
                                       : BlockZone::None;
            const bool over = zone != BlockZone::None;
            if (over) {
                hoverBlock = static_cast<int>(i);
                wantCursor = cursorForBlockZone(zone);
            }
            const ImU32 base = cue.kind == seq::OverlayKind::Shape
                                   ? mixColour(pal.lane, pal.textMuted, 0.3f)
                                   : mixColour(pal.lane, IM_COL32(150, 120, 190, 255), 0.42f);
            draw->AddRectFilled(a, b, interactionFill(base, over, isSelected, dragging), 3.0f);
            if (b.x - a.x > 22.0f) {
                draw->PushClipRect(a, ImVec2(b.x - 3.0f, b.y), true);
                draw->AddText(ImVec2(a.x + 6.0f, a.y + 4.0f), pal.text, cue.content.c_str());
                draw->PopClipRect();
            }
            drawEdgeGrip(draw, a, b, zone, dragging ? drag_ : Drag::None, false);
            if (const ImU32 outline = interactionOutline(over, isSelected, dragging); outline != 0) {
                draw->AddRect(a, b, outline, 3.0f, 0, (isSelected || dragging) ? 2.0f : 1.0f);
            }
        }
    }

    // ---- snapping feedback (the brief's section 7) ----------------------------------------------
    //
    // While a block is being dragged with a grid on, the grid line it is about to land on is drawn
    // bright. Without it a snap is invisible until it has already happened, and a person cannot
    // tell a snap from a hand that happened to be steady.
    if (drag_ != Drag::None && snapMode_ != 0) {
        const double target = drag_ == Drag::SectionBoundary ? snapSection(engine, mouseTime)
                                                             : snap(engine, mouseTime);
        const float x = toX(target);
        if (x >= axisX && x <= axisRight) {
            draw->AddLine(ImVec2(x, origin.y + lanes.lanesTop()), ImVec2(x, origin.y + height),
                          pal.warning, 1.0f);
        }
    }

    // ---- the rubber band -------------------------------------------------------------------------
    //
    // Drawn over the lanes and under the playhead: it is a transient thing about the lanes, and the
    // playhead is the one mark that should never be obscured.
    if (drag_ == Drag::Marquee) {
        const ImVec2 a(origin.x + std::min(marqueeFromX_, marqueeToX_),
                       origin.y + std::min(marqueeFromY_, marqueeToY_));
        const ImVec2 b(origin.x + std::max(marqueeFromX_, marqueeToX_),
                       origin.y + std::max(marqueeFromY_, marqueeToY_));
        // Half transparent, so what the band is over stays readable while it is being dragged --
        // the point of the gesture is seeing what you are about to catch.
        draw->AddRectFilled(a, b, withAlpha(pal.accent, 0.25f), 2.0f);
        draw->AddRect(a, b, withAlpha(pal.accent, 0.9f), 2.0f, 0, 1.0f);
    }

    // ---- the playhead (spec 30, and the brief's section 10) --------------------------------------
    //
    // A line was all it was, and a line is what every other vertical mark on this strip also is: a
    // section boundary, a marker, a major tick, the snap guide. The handle is what makes it the
    // playhead rather than one more of those -- a shape at the top, in the one warm hue nothing
    // else on the strip uses, wide enough to grab.
    const float playX = toX(now);
    if (playX >= axisX - kPlayheadHalfWidth && playX <= axisRight + kPlayheadHalfWidth) {
        const float clampedX = std::clamp(playX, axisX, axisRight);
        draw->PushClipRect(ImVec2(axisX, origin.y), ImVec2(axisRight, origin.y + height), true);
        // The line: a dark under-stroke first, so it stays legible over a pale section block as
        // well as over the dark ground.
        draw->AddLine(ImVec2(clampedX, origin.y + kRulerHeight), ImVec2(clampedX, origin.y + height),
                      IM_COL32(0, 0, 0, 120), 3.0f);
        draw->AddLine(ImVec2(clampedX, origin.y + kRulerHeight), ImVec2(clampedX, origin.y + height),
                      pal.playhead, 1.0f);
        // The handle: a flat-topped teardrop sitting in the ruler.
        const float top = origin.y + 2.0f;
        const float shoulder = top + kPlayheadHandleHeight * 0.62f;
        const float tip = top + kPlayheadHandleHeight;
        const bool grabbing = drag_ == Drag::Playhead;
        const ImU32 handle = grabbing ? mixColour(pal.playhead, pal.text, 0.4f) : pal.playhead;
        draw->PathClear();
        draw->PathLineTo(ImVec2(clampedX - kPlayheadHalfWidth, top));
        draw->PathLineTo(ImVec2(clampedX + kPlayheadHalfWidth, top));
        draw->PathLineTo(ImVec2(clampedX + kPlayheadHalfWidth, shoulder));
        draw->PathLineTo(ImVec2(clampedX, tip));
        draw->PathLineTo(ImVec2(clampedX - kPlayheadHalfWidth, shoulder));
        draw->PathFillConvex(handle);
        draw->PathClear();
        draw->PathLineTo(ImVec2(clampedX - kPlayheadHalfWidth, top));
        draw->PathLineTo(ImVec2(clampedX + kPlayheadHalfWidth, top));
        draw->PathLineTo(ImVec2(clampedX + kPlayheadHalfWidth, shoulder));
        draw->PathLineTo(ImVec2(clampedX, tip));
        draw->PathLineTo(ImVec2(clampedX - kPlayheadHalfWidth, shoulder));
        draw->PathStroke(IM_COL32(0, 0, 0, 90), ImDrawFlags_Closed, 1.0f);
        draw->PopClipRect();
    }

    // The hover hairline: where a click on the ruler would put the playhead, *after* snapping, so
    // the grid is visible before it is committed to rather than discovered afterwards.
    if (overAxis && hoverLane == StripLane::Ruler && drag_ == Drag::None) {
        const float x = toX(snap(engine, mouseTime));
        if (x >= axisX && x <= axisRight) {
            draw->AddLine(ImVec2(x, origin.y + kRulerHeight), ImVec2(x, origin.y + height),
                          mixColour(pal.ground, pal.playhead, 0.45f));
        }
    }

    // ---- cursors (the brief's section 14) ---------------------------------------------------------
    //
    // Said once, from the hover state the drawing above already worked out, rather than by each
    // lane on its own. The pointer is the only part of the interface that is always visible, and
    // until this pass it said "arrow" over every draggable block in the application.
    // The ruler and the playhead: both move the playhead along one axis, so both say so.
    if (overAxis && hoverLane == StripLane::Ruler) {
        wantCursor = ImGuiMouseCursor_ResizeEW;
    }
    // A header is a thing to click, not a thing to drag.
    if (overGutter) {
        wantCursor = ImGuiMouseCursor_Hand;
    }
    // A drag in progress outranks whatever the pointer is over now: a gesture that began on a clip
    // edge is still a resize after the pointer has left the clip behind, and the cursor flickering
    // back to an arrow mid-drag is the tell that an editor has lost track of what it is doing.
    switch (drag_) {
    case Drag::TrimShotStart:
    case Drag::TrimShotEnd:
    case Drag::TrimOverlayStart:
    case Drag::TrimOverlayEnd:
    case Drag::SectionBoundary:
    case Drag::Playhead:
        wantCursor = ImGuiMouseCursor_ResizeEW;
        break;
    case Drag::MoveShot:
    case Drag::MoveOverlay:
        wantCursor = ImGuiMouseCursor_ResizeAll;
        break;
    case Drag::MoveRows:
        wantCursor = rowDragMoved_ ? (rowDrop_.valid ? ImGuiMouseCursor_ResizeNS : ImGuiMouseCursor_NotAllowed)
                                   : ImGuiMouseCursor_Hand;
        break;
    case Drag::RowScroll:
    case Drag::Marquee: // a rubber band keeps the arrow
    case Drag::None:
        break;
    }
    if (hovered || drag_ != Drag::None) {
        setHoverCursor(wantCursor);
    }

    // ---- interaction ----
    //
    // **Cmd+click is the slice tool (ADR-356), and it is tested before anything else a press could
    // mean.** Held down, the left button cuts rather than selects, drags, trims, scrubs or starts a
    // rubber band -- which is why this is a branch in front of the press handling rather than a flag
    // inside it: a gesture that both sliced a shot and started dragging one of its halves would be
    // two edits from one click.
    //
    // Cmd rather than Ctrl, deliberately. On macOS Ctrl+click is the system's own right-click -- and
    // Dear ImGui turns it into one itself (`MouseCtrlLeftAsRightClick`) -- while the strip's right
    // button already means pan-or-menu, so claiming Ctrl would have put the slice tool and the
    // context menu on the same gesture. Nothing in this panel read Cmd before this.
    //
    // **And `KeyCtrl` is how you ask for Cmd.** That is not a typo and it cost a probe to find:
    // `ImGuiIO::AddKeyEvent` swaps the two under `ConfigMacOSXBehaviors`, which defaults on for
    // `__APPLE__` (imgui.cpp, "MacOS: swap Cmd(Super) and Ctrl"). A real Cmd press therefore arrives
    // as `ImGuiMod_Ctrl` and sets `io.KeyCtrl`; `io.KeySuper` is what a *Ctrl* press sets. Written
    // the way it reads -- `io.KeySuper` -- this branch fired on Ctrl+click, which macOS had already
    // turned into a right-click, and never on the gesture the feature is named for. The scripted arm
    // reported six shots before and six after, three runs running, which is the only reason this is
    // not how it shipped. `ai_panel.cpp` hedges with `KeySuper || KeyCtrl` for the same reason.
    //
    // The gutter is left alone: a lane header is not on the time axis, so there is no second for a
    // cut to land on, and a Cmd+click there falls through and selects the lane as it always did.
    const bool slicing = hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                         ImGui::GetIO().KeyCtrl && !overGutter;
    if (slicing) {
        // Refusals are not silent: `performSlice` writes the reason to the status line under the
        // lanes, so a cut too near an edge reads as "too near an edge" rather than as a broken tool.
        performSlice(engine, planSliceAt(engine, lanes.at(localY), mouseTime, hoverActorRow));
    } else if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        // Which lane was hit decides what the click means. The ruler, the marker row and the
        // **waveform** are always a scrub, so there is one place on the strip that is guaranteed not
        // to grab a block. The waveform holds no blocks and is deliberately left that way: clicking
        // a moment in the music to hear it is worth more than anything a block there could offer.
        drag_ = Drag::None;
        dragIndex_ = -1;
        bool hitBlock = false;
        // Did the press land on something selectable? Separate from `hitBlock`, which means "this
        // press was consumed". The audio lane sets one and not the other on purpose: clicking a clip
        // selects it *and* still scrubs, because this lane's promise is that clicking a moment in
        // the music plays it. Conflating the two is what made a clip click select a clip and then
        // immediately start a rubber band over the top of it, clearing what it had just selected.
        bool selectedSomething = false;
        // **A press replaces the selection.** Cleared here, once, rather than in each of the eight
        // branches below that set `selection_` -- a click on a shot is a single selection whether or
        // not a rubber band was up a moment ago, and an invariant enforced in one place cannot be
        // forgotten by the ninth branch somebody adds later. The band's own branch re-populates it.
        chosen_.clear();
        const StripLane lane = lanes.at(localY);
        // ADR-2900: the row a press is on (a group's or an actor's), from the same arithmetic the drawing used.
        const int pressRow = lane == StripLane::Actors ? lanes.rowAt(localY) : -1;
        if (!(overGutter && pressRow >= 0)) {
            rowPicked_.clear();
        }
        if (lane == StripLane::Actors && lanes.maxRowScroll() > 0.0f && !overGutter &&
            localX >= total - kRowScrollbarWidth - 2.0f) {
            // The track viewport's scrollbar.
            drag_ = Drag::RowScroll;
            rowScrollGrab_ = mouse.y;
            hitBlock = true;
        } else if (overGutter) {
            // A header click selects the lane rather than scrubbing. It is the one place on the
            // strip where a click means "this row" instead of "this moment", which is exactly why
            // the headers are outside the time axis rather than floating over it.
            hitBlock = true;
            if (lane == StripLane::Contacts && contactsFind_ && localX >= lanes.gutter - 21.0f) {
                // As far as the strip goes, for a piece with no sound and no shots to say how long it is.
                nlohmann::json args{{"limit", 0}};
                if (app::pieceSeconds(engine) <= 0.0) {
                    args["end"] = duration;
                }
                client->call(session::tool::contact_summary, std::move(args));
            }
            if (pressRow >= 0) {
                const seq::GroupRow& row = rows_[static_cast<std::size_t>(pressRow)];
                const seq::GroupMember member = memberOf(row);
                const bool isGroup = row.kind == seq::GroupRow::Kind::Group;
                const bool isActor = row.kind == seq::GroupRow::Kind::Actor;
                const float arrowX = origin.x + 12.0f + static_cast<float>(row.depth) * kGroupIndent;
                // Cmd+click adds a header to the picked rows, or takes it out (`KeyCtrl` is Cmd: see the slice tool).
                const bool adding = ImGui::GetIO().KeyCtrl;
                if (row.kind == seq::GroupRow::Kind::Section) {
                    // ADR-3050: a section header only folds and unfolds, wherever it is clicked.
                    const std::string id = row.id; // `setFolded` rebuilds the rows
                    setFolded(engine, id, !row.collapsed);
                } else if (isGroup && std::fabs(mouse.x - arrowX) <= kFoldArrow + 5.0f && !adding) {
                    setFolded(engine, row.id, !row.collapsed);
                } else if (isActor && mouse.x >= origin.x + lanes.gutter - 20.0f && !adding) {
                    // The visibility dot, which is a control and not a label -- except on a locked track (ADR-3011).
                    selection_ = Selection::Actor;
                    selected_ = row.actorIndex;
                    if (!row.locked) {
                        piece.actors[static_cast<std::size_t>(row.actorIndex)].visible =
                            !piece.actors[static_cast<std::size_t>(row.actorIndex)].visible;
                        touch();
                    }
                } else if (isGroup && !adding && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    const seq::TrackGroup* g = engine.timelineGroups().find(row.id);
                    renaming_ = row.id;
                    renameFocus_ = true;
                    std::snprintf(renameBuffer_, sizeof(renameBuffer_), "%s", g != nullptr ? g->name.c_str() : "");
                } else {
                    const auto at = std::find(rowPicked_.begin(), rowPicked_.end(), member);
                    if (adding) {
                        if (at != rowPicked_.end()) {
                            rowPicked_.erase(at);
                        } else {
                            rowPicked_.push_back(member);
                        }
                    } else if (at == rowPicked_.end()) {
                        rowPicked_ = {member};
                    }
                    selection_ = isActor ? Selection::Actor : Selection::None;
                    selected_ = isActor ? row.actorIndex : -1;
                    // ADR-3011/3012: a locked row, or any row in the flat view, is picked but never dragged.
                    if (!adding && (row.locked || engine.timelineView().flat)) {
                        rowPicked_ = {member};
                    } else if (!adding) {
                        // A press on a header may become a drag of the picked rows; a release without travel is
                        // a click, which leaves just this row picked.
                        drag_ = Drag::MoveRows;
                        rowPressed_ = member;
                        rowDragged_ = selectedMembers(rows_.rows(), engine.timelineGroups(), rowPicked_);
                        rowDragFromY_ = mouse.y;
                        rowDragMoved_ = false;
                        rowDrop_ = RowDrop{};
                    }
                }
            }
        } else if (lane == StripLane::Contacts && contactHover_) {
            // To the moment itself, not to the grid: a footfall is where it is.
            hitBlock = true;
            core::interactions().beginFromInput(core::Interaction::TimelineClick);
            core::interactions().markCommand();
            engine.requestSeek(std::clamp(contacts_.marks()[*contactHover_].begin, 0.0, duration), false);
        } else if (lane == StripLane::Ruler) {
            // The playhead's handle is a grab, and everything else in the ruler is a scrub that
            // *becomes* a grab -- pressing anywhere on the ruler moves the playhead there and then
            // keeps it under the pointer, which is how scrubbing works in every editor and is what
            // the old code already did by accident through its no-block fallthrough. Naming it lets
            // the cursor and the handle's pressed state say so.
            drag_ = Drag::Playhead;
            hitBlock = true;
            // T2: the press has been read as "move the playhead there". Opened here rather than
            // inside `seekSeconds`, because the engine cannot tell a person's click from the
            // transport's own end-of-piece wrap, and an instrument that cannot tell them apart
            // reports the second as the first.
            core::interactions().beginFromInput(core::Interaction::TimelineClick);
            core::interactions().markCommand();
            // A press is not yet a held gesture: it is a click until the pointer moves with the
            // button down. Requesting it unheld means a click evaluates on the frame it arrives,
            // exactly as it did before this change -- the deferral is confined to the drag.
            engine.requestSeek(std::clamp(snap(engine, mouseTime), 0.0, duration), false);
        } else if (lane == StripLane::Sections) {
            // A boundary first, because it is a five-point target inside a block and the block is
            // the thing you get when you miss it.
            auto& structure = piece.sectionTimeline;
            for (std::size_t i = 1; i < structure.sections.size(); ++i) {
                if (std::fabs(mouse.x - toX(structure.sections[i].startSeconds)) <= kEdgeGrab) {
                    drag_ = Drag::SectionBoundary;
                    dragIndex_ = static_cast<int>(i);
                    // The section the boundary opens, so grabbing an edge also shows you what you
                    // are about to move the start of.
                    selection_ = Selection::Section;
                    selected_ = static_cast<int>(i);
                    hitBlock = true;
                    break;
                }
            }
            if (!hitBlock) {
                for (std::size_t i = 0; i < structure.sections.size(); ++i) {
                    if (mouseTime < structure.sections[i].startSeconds ||
                        mouseTime > structure.sections[i].endSeconds) {
                        continue;
                    }
                    selection_ = Selection::Section;
                    selected_ = static_cast<int>(i);
                    hitBlock = true;
                    break;
                }
            }
        } else if (lane == StripLane::Audio) {
            // The clip under the pointer is highlighted, and the click still scrubs: `hitBlock` stays
            // false on purpose. Clips are not dragged here. Making them draggable is what stole the
            // click that moves the playhead, and this lane's promise -- clicking a moment in the
            // music to hear it -- is worth more than a gesture the Audio... popup already offers as
            // numbers. Trimming and moving live there until this has somewhere safe to put them.
            audioSelected_ = -1;
            for (std::size_t i = 0; i < engine.audioClips().size(); ++i) {
                const audio::AudioClip& clip = engine.audioClips()[i];
                const double end = audio::clipEndSeconds(clip, engine.clipSource(clip.file).get());
                if (mouse.x >= toX(clip.startSeconds) && mouse.x <= toX(end)) {
                    audioSelected_ = static_cast<int>(i);
                    // A clip is a selection like a shot is, so the inspector and the Delete key have
                    // one thing to ask rather than two. The click still scrubs -- `hitBlock` stays
                    // false -- because this lane's promise is that clicking a moment plays it.
                    selection_ = Selection::Clip;
                    selected_ = static_cast<int>(i);
                    selectedSomething = true;
                    break;
                }
            }
        } else if (lane == StripLane::Shots) {
            for (std::size_t i = 0; i < piece.shots.size(); ++i) {
                const seq::Shot& shot = piece.shots[i];
                const float a = toX(shot.startSeconds);
                const float b = toX(shot.endSeconds());
                const BlockZone zone = blockZoneAt(mouse.x, a, b, kEdgeGrab);
                if (zone == BlockZone::None) {
                    continue;
                }
                selection_ = Selection::Shot;
                selected_ = static_cast<int>(i);
                hitBlock = true;
                dragIndex_ = static_cast<int>(i);
                drag_ = zone == BlockZone::RightEdge  ? Drag::TrimShotEnd
                        : zone == BlockZone::LeftEdge ? Drag::TrimShotStart
                                                      : Drag::MoveShot;
                dragGrab_ = mouseTime - shot.startSeconds;
                // Trimming the start must not move the end, so the end is remembered rather than
                // recomputed from a duration that is about to change underneath it.
                dragAnchor_ = shot.endSeconds();
                break;
            }
        } else if (lane == StripLane::Overlays) {
            for (std::size_t i = 0; i < piece.overlays.size(); ++i) {
                const seq::OverlayCue& cue = piece.overlays[i];
                const float a = toX(cue.startSeconds);
                const float b = toX(cue.endSeconds);
                const BlockZone zone = blockZoneAt(mouse.x, a, b, kEdgeGrab);
                if (zone == BlockZone::None) {
                    continue;
                }
                selection_ = Selection::Overlay;
                selected_ = static_cast<int>(i);
                hitBlock = true;
                dragIndex_ = static_cast<int>(i);
                drag_ = zone == BlockZone::RightEdge  ? Drag::TrimOverlayEnd
                        : zone == BlockZone::LeftEdge ? Drag::TrimOverlayStart
                                                      : Drag::MoveOverlay;
                dragGrab_ = mouseTime - cue.startSeconds;
                dragAnchor_ = cue.endSeconds;
                break;
            }
        } else if (lane == StripLane::Actors) {
            // An actor's lane selects the actor; a group's row on the time axis is empty space (a band starts), except
            // where a folded group shows activity: a press there opens the group and moves the playhead to that moment.
            const seq::GroupRow* pressed = pressRow >= 0 ? &rows_[static_cast<std::size_t>(pressRow)] : nullptr;
            if (pressed != nullptr && pressed->kind == seq::GroupRow::Kind::Actor) {
                selection_ = Selection::Actor;
                selected_ = pressed->actorIndex;
                hitBlock = true;
            } else if (pressed != nullptr && pressed->collapsed) {
                const int columns = std::max(1, static_cast<int>(width));
                const float perColumn = width / static_cast<float>(columns);
                const int column = std::clamp(static_cast<int>((mouse.x - axisX) / perColumn), 0, columns - 1);
                const double from = view_ + span * static_cast<double>(column) / static_cast<double>(columns);
                if (activity_.countIn(pressed->id, from, from + span / static_cast<double>(columns)) > 0) {
                    const std::string group = pressed->id; // `setFolded` rebuilds the rows
                    setFolded(engine, group, false);
                    engine.seekSeconds(std::clamp(mouseTime, 0.0, duration));
                    hitBlock = true;
                }
            }
        }
        if (!hitBlock && !selectedSomething) {
            // **A press on empty lane space starts a rubber band; it does not scrub.**
            //
            // It used to scrub. The ruler branch above scrubs deliberately, and this fall-through
            // scrubbed as well -- so missing a shot by three pixels, or pressing in the gap after
            // the last one, moved the playhead. Scrubbing now belongs to the ruler and the marker
            // band above the lanes, where a timeline's scrub bar lives in every editor this borrows
            // from.
            //
            // What the empty background is for instead is selecting across it. Shift keeps what was
            // already selected, which is the convention everywhere else that has a band.
            drag_ = Drag::Marquee;
            marqueeAdds_ = ImGui::GetIO().KeyShift;
            marqueeKept_.clear();
            if (marqueeAdds_) {
                marqueeKept_ = chosen_;
                if (chosen_.empty() && selection_ != Selection::None) {
                    marqueeKept_.push_back({selection_, selected_});
                }
            }
            marqueeFromX_ = localX;
            marqueeFromY_ = localY;
            marqueeToX_ = localX;
            marqueeToY_ = localY;
            if (!marqueeAdds_) {
                chooseOne(Selection::None, -1);
            }
        }
    }

    // **Delete, which the context menus have been advertising and nothing implemented.**
    //
    // Every one of those menus draws the shortcut beside its Delete row, so the key has looked bound
    // since the menus were written. It was not: there was no keyboard handler on this panel at all.
    //
    // Gated on the strip being hovered rather than on focus, because that is where the selection is
    // visible and a Delete pressed while typing a shot's name must reach the text field instead --
    // `WantTextInput` is what separates the two.
    if (hovered && !ImGui::GetIO().WantTextInput &&
        (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace)) &&
        chosen_.size() > 1) {
        // **A multiple selection is deleted as one edit**, which is what makes the rubber band worth
        // having: sweep four shots and a clip, press Delete, take it all back with one Cmd+Z.
        //
        // Descending by index, because every erase shifts everything after it. Grouped by kind
        // first so the audio is installed once rather than once per clip -- `setAudioClips` re-opens
        // the sources and re-mixes the whole piece (ADR-103), and doing that five times would be
        // five passes over every sample in the track.
        std::vector<int> shots, overlays, actors, clips;
        for (const SelectedItem& item : chosen_) {
            switch (item.kind) {
            case Selection::Shot: shots.push_back(item.index); break;
            case Selection::Overlay: overlays.push_back(item.index); break;
            case Selection::Actor:
                if (!actorLocked(engine, item.index)) { // ADR-3011: a locked track stays
                    actors.push_back(item.index);
                }
                break;
            case Selection::Clip: clips.push_back(item.index); break;
            case Selection::Section: break; // a landmark, not an object; never swept into the bin
            case Selection::None: break;
            }
        }
        const auto descending = [](std::vector<int>& v) {
            std::sort(v.begin(), v.end(), std::greater<int>());
            v.erase(std::unique(v.begin(), v.end()), v.end());
        };
        descending(shots);
        descending(overlays);
        descending(actors);
        descending(clips);

        beginEdit(engine, /*touchesAudio=*/!clips.empty());
        for (const int i : shots) {
            if (i >= 0 && i < static_cast<int>(piece.shots.size())) {
                seq::removeShot(piece.shots, static_cast<std::size_t>(i));
            }
        }
        for (const int i : overlays) {
            if (i >= 0 && i < static_cast<int>(piece.overlays.size())) {
                piece.overlays.erase(piece.overlays.begin() + i);
            }
        }
        for (const int i : actors) {
            if (i >= 0 && i < static_cast<int>(piece.actors.size())) {
                piece.actors.erase(piece.actors.begin() + i);
            }
        }
        if (!clips.empty()) {
            std::vector<audio::AudioClip> remaining(engine.audioClips().begin(),
                                                    engine.audioClips().end());
            for (const int i : clips) {
                if (i >= 0 && i < static_cast<int>(remaining.size())) {
                    remaining.erase(remaining.begin() + i);
                }
            }
            applyAudioClips(engine, std::move(remaining));
        }
        chooseOne(Selection::None, -1);
        touch();
        commitEdit(engine, fmt::format("Delete {} item(s)",
                                       shots.size() + overlays.size() + actors.size() + clips.size()));
    } else if (hovered && !ImGui::GetIO().WantTextInput &&
               (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace))) {
        switch (selection_) {
        case Selection::Shot:
            if (selected_ >= 0 && selected_ < static_cast<int>(piece.shots.size())) {
                beginEdit(engine);
                seq::removeShot(piece.shots, static_cast<std::size_t>(selected_));
                selection_ = Selection::None;
                selected_ = -1;
                touch();
                commitEdit(engine, "Delete shot");
            }
            break;
        case Selection::Overlay:
            if (selected_ >= 0 && selected_ < static_cast<int>(piece.overlays.size())) {
                beginEdit(engine);
                piece.overlays.erase(piece.overlays.begin() + selected_);
                selection_ = Selection::None;
                selected_ = -1;
                touch();
                commitEdit(engine, "Delete lyric");
            }
            break;
        case Selection::Actor:
            if (actorLocked(engine, selected_)) {
                status_ = "This track is in a locked group";
            } else if (selected_ >= 0 && selected_ < static_cast<int>(piece.actors.size())) {
                beginEdit(engine);
                piece.actors.erase(piece.actors.begin() + selected_);
                selection_ = Selection::None;
                selected_ = -1;
                touch();
                commitEdit(engine, "Delete performer");
            }
            break;
        case Selection::Clip: {
            // Through the same call the menu's "Remove clip" makes, so a clip removed by key and one
            // removed by menu are the same edit -- `applyAudioClips` is what re-opens the sources.
            std::vector<audio::AudioClip> clips(engine.audioClips().begin(), engine.audioClips().end());
            if (audioSelected_ >= 0 && audioSelected_ < static_cast<int>(clips.size())) {
                beginEdit(engine, /*touchesAudio=*/true);
                clips.erase(clips.begin() + audioSelected_);
                audioSelected_ = -1;
                selection_ = Selection::None;
                selected_ = -1;
                applyAudioClips(engine, std::move(clips));
                commitEdit(engine, "Remove audio clip");
            }
            break;
        }
        case Selection::Section:
            // Deliberately not deletable by key. A section is a landmark rather than an object, and
            // removing one gives its span to a neighbour -- a bigger, less obvious change than
            // deleting a block, and one the context menu should have to ask for.
            break;
        case Selection::None:
            break;
        }
    }

    if (drag_ != Drag::None && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
        const double t = snap(engine, mouseTime);
        const auto overlay = [&]() -> seq::OverlayCue* {
            return dragIndex_ >= 0 && dragIndex_ < static_cast<int>(piece.overlays.size())
                       ? &piece.overlays[static_cast<std::size_t>(dragIndex_)]
                       : nullptr;
        };
        switch (drag_) {
        case Drag::MoveRows: {
            // ADR-2900: where the picked rows would land. Near the viewport's top or bottom edge the rows scroll.
            rowDragMoved_ = rowDragMoved_ || std::fabs(mouse.y - rowDragFromY_) >= kRowDragThreshold;
            if (rowDragMoved_) {
                const float step = lanes.rowPitch() * 0.25f;
                if (localY < lanes.actorsTop() + kRowDragEdge) {
                    rowScroll_ = std::max(0.0f, rowScroll_ - step);
                } else if (localY > lanes.tracksBottom() - kRowDragEdge && lanes.maxRowScroll() > 0.0f) {
                    rowScroll_ = std::min(lanes.maxRowScroll(), rowScroll_ + step);
                }
                const float y = std::clamp(localY, lanes.actorsTop(),
                                           lanes.maxRowScroll() > 0.0f ? lanes.tracksBottom() - 1.0f
                                                                        : lanes.tracksBottom() + 1.0f);
                float fraction = 0.0f;
                const int at = lanes.rowSlotAt(y, &fraction);
                rowDrop_ = rowDrop(rows_.rows(), engine.timelineGroups(), rowDragged_, at, fraction);
                // ADR-3011: nothing goes into a locked group, and nothing leaves one.
                const auto lockedHere = [&engine](const seq::GroupMember& m) {
                    const auto parent = engine.timelineGroups().parentOf(m);
                    return parent && !parent->empty() && seq::groupLocked(engine.timelineGroups(), *parent);
                };
                if (rowDrop_.valid && ((!rowDrop_.slot.group.empty() &&
                                        seq::groupLocked(engine.timelineGroups(), rowDrop_.slot.group)) ||
                                       std::any_of(rowDragged_.begin(), rowDragged_.end(), lockedHere))) {
                    rowDrop_.valid = false;
                }
            }
            break;
        }
        case Drag::RowScroll: {
            const float trackH = lanes.tracksHeight();
            const float thumbH = std::max(18.0f, trackH * trackH / std::max(lanes.rowsHeight(), 1.0f));
            const float dy = mouse.y - rowScrollGrab_;
            rowScrollGrab_ = mouse.y;
            rowScroll_ = std::clamp(rowScroll_ + dy * lanes.maxRowScroll() / std::max(1.0f, trackH - thumbH), 0.0f,
                                    lanes.maxRowScroll());
            break;
        }
        case Drag::Playhead:
            // One record per outstanding *batch* of requests, not one per frame. A held drag issues
            // a request every frame; if one is already outstanding the new one is folded into it
            // and counted, so T0 stays at the batch's oldest request -- the pessimistic end, which
            // is the one a deferral has to be measured against. When nothing is outstanding a new
            // batch opens, which is what happens on the frame after each evaluation.
            if (core::interactions().openKind() == core::Interaction::TimelineDrag) {
                core::interactions().noteSuperseded();
            } else {
                core::interactions().beginFromInput(core::Interaction::TimelineDrag);
                core::interactions().markCommand();
            }
            engine.requestSeek(std::clamp(t, 0.0, duration), true);
            break;
        case Drag::Marquee: {
            marqueeToX_ = mouse.x - origin.x;
            marqueeToY_ = mouse.y - origin.y;
            // Recomputed every frame rather than accumulated, so shrinking the band unselects what
            // it no longer covers. An accumulating band can only ever grow, which is the behaviour
            // people complain about in tools that have it.
            std::vector<SelectedItem> hit = itemsIn(engine, lanes, axisX, width, view_, span,
                                                    marqueeFromX_, marqueeFromY_, marqueeToX_,
                                                    marqueeToY_);
            if (marqueeAdds_) {
                for (const SelectedItem& had : marqueeKept_) {
                    if (std::find(hit.begin(), hit.end(), had) == hit.end()) {
                        hit.push_back(had);
                    }
                }
            }
            chosen_ = std::move(hit);
            // The primary follows the band so the inspector shows something while it is dragged --
            // the first thing found, which is the topmost lane's leftmost block.
            if (!chosen_.empty()) {
                selection_ = chosen_.front().kind;
                selected_ = chosen_.front().index;
                audioSelected_ = chosen_.front().kind == Selection::Clip ? chosen_.front().index : -1;
            } else {
                selection_ = Selection::None;
                selected_ = -1;
                audioSelected_ = -1;
            }
            break;
        }
        // The three shot gestures live in `seq/sequence.hpp` now, so what a drag does and what a
        // test can check are the same code rather than two spellings of it.
        // The neighbour-aware forms: a drag cannot push a shot into the one beside it, and lands
        // flush when it gets close. Overlap is refused by `Sequence::validate` anyway, so clamping
        // here is the difference between a control that will not do the wrong thing and one that
        // does it and then reports a failure.
        case Drag::MoveShot:
            if (dragIndex_ >= 0) {
                seq::moveShot(piece.shots, static_cast<std::size_t>(dragIndex_), t - dragGrab_);
            }
            break;
        case Drag::TrimShotEnd:
            if (dragIndex_ >= 0) {
                seq::trimShotEnd(piece.shots, static_cast<std::size_t>(dragIndex_), t,
                                 kMinBlockSeconds);
            }
            break;
        case Drag::TrimShotStart:
            if (dragIndex_ >= 0) {
                // `dragAnchor_` is the end remembered when the gesture began -- see `trimShotStart`.
                seq::trimShotStart(piece.shots, static_cast<std::size_t>(dragIndex_), t, dragAnchor_,
                                   kMinBlockSeconds);
            }
            break;
        case Drag::MoveOverlay:
            if (seq::OverlayCue* c = overlay(); c != nullptr) {
                const double length = c->durationSeconds();
                c->startSeconds = std::max(0.0, t - dragGrab_);
                c->endSeconds = c->startSeconds + length;
            }
            break;
        case Drag::TrimOverlayEnd:
            if (seq::OverlayCue* c = overlay(); c != nullptr) {
                c->endSeconds = std::max(c->startSeconds + kMinBlockSeconds, t);
            }
            break;
        case Drag::TrimOverlayStart:
            if (seq::OverlayCue* c = overlay(); c != nullptr) {
                c->startSeconds = std::clamp(t, 0.0, dragAnchor_ - kMinBlockSeconds);
                c->endSeconds = dragAnchor_;
            }
            break;
        case Drag::SectionBoundary:
            if (dragIndex_ > 0) {
                // The section boundary has its *own* snap, not the strip's: `t` above has already
                // been through the shot grid, so this starts again from the raw time. A snapped
                // boundary takes the beat's own value, bit for bit; a free one takes the
                // millisecond it landed on. Neither is rounded.
                (void)song::moveBoundary(piece.sectionTimeline, static_cast<std::size_t>(dragIndex_),
                                        snapSection(engine, mouseTime));
            }
            break;
        case Drag::None:
            break;
        }
    } else if (drag_ == Drag::None && hovered && overAxis &&
               ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
        if (core::interactions().openKind() == core::Interaction::TimelineDrag) {
            core::interactions().noteSuperseded();
        } else {
            core::interactions().beginFromInput(core::Interaction::TimelineDrag);
            core::interactions().markCommand();
        }
        engine.requestSeek(std::clamp(snap(engine, mouseTime), 0.0, duration), true);
    }
    if (drag_ != Drag::None && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        if (drag_ == Drag::Playhead) {
            // The gesture is over. Re-requesting the same second unheld is what turns the deferral
            // off for the last one: `advanceSeekDeferral` short-circuits on release, so letting go
            // of a scrub evaluates on that frame rather than kSettleMs later. Without this the
            // playhead would land and the world would arrive five frames afterwards, which is
            // exactly the kind of small lie a deferral makes easy to ship.
            engine.requestSeek(engine.transport().positionSeconds(), false);
        }
        // The bake waits for the mouse. A drag is sixty edits a second and a bake rebuilds tracks
        // and layers; doing both together would make a smooth drag feel like a stutter. The
        // arrangement waits for the same reason and costs more: a re-mix is a pass over every
        // sample in the piece.
        // The markers are derived from the structure, and re-deriving them means re-sorting a list
        // that holds every beat in the song. Once, when the drag ends, rather than sixty times a
        // second while it is moving.
        const Drag finished = drag_;
        if (finished == Drag::SectionBoundary) {
            piece.refreshSectionMarkers();
        }
        drag_ = Drag::None;
        dragIndex_ = -1;
        // A scrub changes nothing the bake reads, so it does not ask for one. Before this every
        // release of a scrub rebuilt every track in the piece. A rubber band changes nothing either
        // -- it selects; it does not edit.
        // Nor does a row gesture: the groups are not the sequence, and the viewport's scroll is a view.
        if (finished != Drag::Playhead && finished != Drag::Marquee && finished != Drag::MoveRows &&
            finished != Drag::RowScroll) {
            touch();
        }
        if (finished == Drag::MoveRows) {
            if (rowDragMoved_ && rowDrop_.valid) {
                const std::vector<std::string> ids = actorIds(engine);
                (void)applyGroups(engine, rowDragged_.size() == 1 ? "Move track" : "Move tracks",
                                  seq::moveMembers(engine.timelineGroups(), trackIds(ids), rowDragged_, rowDrop_.slot));
            } else if (!rowDragMoved_) {
                rowPicked_ = {rowPressed_};
            }
            rowDragged_.clear();
            rowDrop_ = RowDrop{};
            rowDragMoved_ = false;
        }
        if (finished == Drag::Marquee) {
            marqueeKept_.clear();
            // A band that never travelled is a click on the background, which means "select
            // nothing" -- and `chosen_` is already empty, so there is nothing more to do.
            if (chosen_.size() == 1) {
                // One thing caught is a plain selection. Collapsing it keeps the common case out of
                // the multiple-selection paths entirely.
                const SelectedItem only = chosen_.front();
                chooseOne(only.kind, only.index);
            }
        }
    }

    // ---- the view: pan and zoom -------------------------------------------------------------------
    //
    // Right-drag pans and the wheel zooms about the pointer: the two gestures a time strip needs and
    // the two everyone already knows. A right press that does *not* travel is a context menu, and
    // `updateContextClick` is what separates the two -- Dear ImGui's own context-menu helper opens
    // on the release of the right button with no test of how far it moved, so without this every pan
    // would end by opening a menu (the addendum's section 13).
    const bool wantsMenu = updateContextClick(contextClick_, hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right),
                                              ImGui::IsMouseReleased(ImGuiMouseButton_Right), mouse.x,
                                              mouse.y);
    if (contextClick_.down && contextClick_.travelled && ImGui::IsMouseDragging(ImGuiMouseButton_Right)) {
        view_ -= static_cast<double>(ImGui::GetIO().MouseDelta.x / width) * span;
    }
    // Horizontal scrolling, by the two gestures that mean it.
    //
    // A trackpad's sideways swipe arrives as `MouseWheelH` and a mouse's wheel becomes horizontal
    // when Shift is held; both are the standard way to say "along" rather than "down", and neither
    // collides with the vertical wheel the panel keeps. This is the gesture half of the scrollbar
    // added under the lanes -- until both existed, the only way along the piece was a right-drag
    // you had to already know about.
    //
    // Consumed only while the pointer is over the strip, so the same flick outside it still scrolls
    // the panel. A screen-fraction step rather than a fixed number of seconds, so one notch covers
    // the same distance on screen at every zoom.
    if (hovered) {
        const ImGuiIO& io = ImGui::GetIO();
        const float sideways = io.MouseWheelH - (io.KeyShift ? io.MouseWheel : 0.0f);
        if (sideways != 0.0f) {
            view_ -= static_cast<double>(sideways) * span * kWheelPanFraction;
            // A deliberate pan is a statement about where you want to be looking, and catch would
            // drag it back the moment the playhead reached the edge. Turning catch off here would
            // be presumptuous; letting it fight the pointer would be worse. It wins on the next
            // page, which is the frame after the playhead actually needs it.
        }
    }

    // **The vertical wheel belongs to the panel, not to the strip.**
    //
    // It used to zoom the time axis, and the strip does not consume the event -- so one flick both
    // zoomed the lanes and scrolled the panel under them, which is two answers to one gesture and
    // neither is the one being asked for. The panel is taller than it is on screen whenever there
    // are more than a couple of lanes, so scrolling it is the common intent by a wide margin.
    //
    // Zoom is still one gesture away and now says which axis it means: the two sliders in the
    // toolbar, or the grip under the lanes for the vertical.
    view_ = std::clamp(view_, 0.0, std::max(0.0, duration - duration / static_cast<double>(zoom_)));

    if (wantsMenu) {
        // What the menu is about is decided *here*, at the click, and remembered. ImGui keeps a
        // popup open across frames, and by the time its body is submitted the pointer has usually
        // moved somewhere else -- so a menu that hit-tested from the live pointer would act on
        // whatever the mouse happened to be over when an item was chosen, which is the single most
        // damaging bug a context menu can have.
        menu_.lane = overGutter ? StripLane::None : hoverLane;
        menu_.header = overGutter ? hoverLane : StripLane::None;
        menu_.seconds = mouseTime;
        menu_.index = hoverBlock;
        menu_.actorRow = hoverActorRow;
        menu_.row = hoverLane == StripLane::Actors ? lanes.rowAt(localY) : -1;
        // A right-click on a header that is not picked picks it, as a click would; on a picked one it keeps the set,
        // so "Group Selected Tracks" acts on what is picked.
        if (overGutter && menu_.row >= 0) {
            const seq::GroupRow& row = rows_[static_cast<std::size_t>(menu_.row)];
            const seq::GroupMember member = memberOf(row);
            // An actor already in the band's selection keeps that selection too.
            const bool banded = rowPicked_.empty() && row.kind == seq::GroupRow::Kind::Actor &&
                                isChosen(Selection::Actor, row.actorIndex) && chosen_.size() > 1;
            if (!banded && std::find(rowPicked_.begin(), rowPicked_.end(), member) == rowPicked_.end()) {
                rowPicked_ = {member};
            }
        }
        ImGui::OpenPopup(kStripContextId);
    }
    drawRenameField(engine);
    drawStripContextMenu(engine);
}

// ---- the strip's context menu (the addendum's section 3) ----------------------------------------
//
// What a right-click was over, captured at the click. See the note at the call site: a popup
// outlives the frame that opened it, so nothing here may hit-test the live pointer.
void SequencePanel::drawStripContextMenu(app::Engine& engine) {
    seq::Sequence& piece = engine.sequence();
    ContextMenu menu(kStripContextId, false);
    if (!menu) {
        return;
    }
    const double at = menu_.seconds;
    const auto valid = [](int index, std::size_t size) {
        return index >= 0 && static_cast<std::size_t>(index) < size;
    };
    // **The slice tool's menu face** (ADR-356). Not a second implementation of Split: it plans with
    // `planSliceAt` and performs with `performSlice`, which is exactly what Cmd+click does, so the
    // row and the gesture cannot come to different conclusions about what is legal or about where
    // the cut lands. The shortcut column names the gesture, which is how anybody finds it.
    const auto sliceItem = [&](const char* label, StripLane lane, double seconds, int actorRow) {
        const SlicePlan plan = planSliceAt(engine, lane, seconds, actorRow);
        if (menuAction(label, shortcut::kSlice, plan.legal())) {
            performSlice(engine, plan);
        }
    };

    // ADR-2900: a track row's groups. On a group's header these are the whole menu; on an actor's they follow its own.
    const bool flat = engine.timelineView().flat; // ADR-3012: the flat view offers no group items
    const auto groupItems = [&](const seq::GroupRow& row) {
        if (flat) {
            return;
        }
        const bool isGroup = row.kind == seq::GroupRow::Kind::Group;
        const std::vector<seq::GroupMember> picked = pickedMembers(engine);
        // ADR-3011: inside a locked group nothing is added, made or taken out.
        const bool locked = row.locked;
        const bool inSection = row.parent.starts_with('@'); // ADR-3050: an ungrouped parameter track or route
        if (!inSection && menuAction(isGroup ? "New group inside" : "New group", nullptr, !locked)) {
            const auto* children = engine.timelineGroups().children(row.id);
            newGroup(engine,
                     isGroup ? seq::GroupSlot{row.id, children != nullptr ? children->size() : 0}
                             : seq::GroupSlot{row.parent, row.indexInParent},
                     {});
        }
        const bool pickedLocked = std::any_of(picked.begin(), picked.end(), [&](const seq::GroupMember& m) {
            return m.isGroup() ? seq::groupLocked(engine.timelineGroups(), m.id)
                               : seq::memberLocked(engine.timelineGroups(), m);
        });
        if (menuAction(picked.size() == 1 ? "Group selected track" : "Group selected tracks", nullptr,
                       !picked.empty() && !pickedLocked)) {
            newGroup(engine, seq::GroupSlot{}, picked);
        }
        if (!row.parent.empty() && !inSection && menuAction("Move out of group", nullptr, !locked)) {
            moveOutOfGroup(engine, memberOf(row));
        }
        const std::vector<seq::GroupMember> moving =
            !picked.empty() && std::find(picked.begin(), picked.end(), memberOf(row)) != picked.end()
                ? picked
                : std::vector<seq::GroupMember>{memberOf(row)};
        if (!locked && !pickedLocked) {
            drawMoveToGroupMenu(engine, moving);
        }
    };
    // ADR-3050: a section's header folds; a parameter track's or route's offers the group items.
    if (menu_.header == StripLane::Actors && valid(menu_.row, rows_.size()) &&
        rows_[static_cast<std::size_t>(menu_.row)].kind == seq::GroupRow::Kind::Section) {
        const seq::GroupRow row = rows_[static_cast<std::size_t>(menu_.row)];
        menuSubject(row.id == seq::kSectionParams ? "Parameters" : "Routes");
        if (menuAction(row.collapsed ? "Expand" : "Collapse", shortcut::kToggleGroup)) {
            setFolded(engine, row.id, !row.collapsed);
        }
        return;
    }
    if (menu_.header == StripLane::Actors && valid(menu_.row, rows_.size()) &&
        (rows_[static_cast<std::size_t>(menu_.row)].kind == seq::GroupRow::Kind::Param ||
         rows_[static_cast<std::size_t>(menu_.row)].kind == seq::GroupRow::Kind::Route)) {
        const seq::GroupRow row = rows_[static_cast<std::size_t>(menu_.row)];
        const bool isParam = row.kind == seq::GroupRow::Kind::Param;
        const auto& labels = isParam ? items_.paramLabels : items_.routeLabels;
        const std::string label =
            row.item >= 0 && static_cast<std::size_t>(row.item) < labels.size() ? labels[static_cast<std::size_t>(row.item)] : row.id;
        menuSubject(fmt::format("{}: {}", isParam ? "Parameter" : "Route", label));
        groupItems(row);
        if (!flat && !row.parent.empty() && !row.parent.starts_with('@') && menuAction("Reveal containing group")) {
            const std::string parent = row.parent;
            rowPicked_ = {seq::GroupMember::group(parent)};
            if (const int at = rows_.rowOf(seq::GroupMember::group(parent));
                at >= 0 && static_cast<std::size_t>(at) < rowOffsets_.size()) {
                rowScroll_ = std::min(rowScroll_, rowOffsets_[static_cast<std::size_t>(at)]);
            }
        }
        return;
    }
    if (menu_.header == StripLane::Actors && valid(menu_.row, rows_.size()) &&
        rows_[static_cast<std::size_t>(menu_.row)].kind == seq::GroupRow::Kind::Group) {
        const seq::GroupRow row = rows_[static_cast<std::size_t>(menu_.row)];
        const seq::TrackGroup* group = engine.timelineGroups().find(row.id);
        if (group == nullptr) {
            return;
        }
        menuSubject(fmt::format("Group: {}", group->name));
        // ADR-3011: a locked group is renamed and deleted only once it is unlocked; folding, colour and the lock itself
        // are always offered.
        const bool locked = row.locked;
        if (menuAction("Rename...", nullptr, !locked)) {
            renaming_ = row.id;
            renameFocus_ = true;
            std::snprintf(renameBuffer_, sizeof(renameBuffer_), "%s", group->name.c_str());
        }
        if (menuAction(row.collapsed ? "Expand" : "Collapse", shortcut::kToggleGroup)) {
            setFolded(engine, row.id, !row.collapsed);
        }
        ImGui::Separator();
        groupItems(row);
        drawGroupMenuExtras(engine, row);
        ImGui::Separator();
        if (menuAction("Delete group", nullptr, !locked)) {
            setFolded(engine, row.id, false);
            rowPicked_.clear();
            (void)applyGroups(engine, "Delete group", seq::deleteGroup(engine.timelineGroups(), row.id));
        }
        return;
    }
    // A header: the lane's own actions, not the timeline's.
    if (menu_.header == StripLane::Actors && valid(menu_.actorRow, piece.actors.size())) {
        seq::Actor& actor = piece.actors[static_cast<std::size_t>(menu_.actorRow)];
        menuSubject(fmt::format("Actor: {}", actor.id));
        const bool locked = actorLocked(engine, menu_.actorRow); // ADR-3011
        if (menuToggle("Visible", actor.visible, nullptr, !locked)) {
            actor.visible = !actor.visible;
            touch();
        }
        ImGui::Separator();
        if (menuAction("Add clip cue here", nullptr, !locked)) {
            actor.clips.push_back(seq::ClipCue{.timeSeconds = at});
            std::stable_sort(actor.clips.begin(), actor.clips.end(),
                             [](const seq::ClipCue& l, const seq::ClipCue& r) {
                                 return l.timeSeconds < r.timeSeconds;
                             });
            selection_ = Selection::Actor;
            selected_ = menu_.actorRow;
            touch();
        }
        if (menuAction("Remove actor", nullptr, !locked)) {
            piece.actors.erase(piece.actors.begin() + menu_.actorRow);
            selection_ = Selection::None;
            selected_ = -1;
            touch();
            return;
        }
        if (valid(menu_.row, rows_.size())) {
            const seq::GroupRow row = rows_[static_cast<std::size_t>(menu_.row)];
            ImGui::Separator();
            groupItems(row);
            // ADR-3012: the group a track sits in, shown and picked.
            if (!flat && !row.parent.empty() && menuAction("Reveal containing group")) {
                const std::string parent = row.parent;
                rowPicked_ = {seq::GroupMember::group(parent)};
                // Its header is above it: scroll up to it if it is out of view.
                if (const int at = rows_.rowOf(seq::GroupMember::group(parent));
                    at >= 0 && static_cast<std::size_t>(at) < rowOffsets_.size()) {
                    rowScroll_ = std::min(rowScroll_, rowOffsets_[static_cast<std::size_t>(at)]);
                }
            }
            // ADR-3010: this track's own height, or the project's.
            if (ImGui::BeginMenu("Track height")) {
                const auto& own = engine.timelineView().trackDensity;
                const auto it = own.find(actor.id);
                if (menuToggle("Same as the timeline", it == own.end())) {
                    setTrackDensity(engine, actor.id, std::nullopt);
                }
                for (const TrackDensity d : kTrackDensities) {
                    if (menuToggle(densityLabel(d), it != own.end() && it->second == densityName(d))) {
                        setTrackDensity(engine, actor.id, d);
                    }
                }
                ImGui::EndMenu();
            }
        }
        return;
    }
    if (menu_.header != StripLane::None) {
        // The other headers name a lane that is a category rather than an object -- Shots, Audio,
        // Sections, Overlays. There is nothing a professional editor does to "the shots lane" as
        // such in this application, so rather than a menu of disabled rows there is one useful
        // thing per lane and no menu where there is none.
        if (menu_.header == StripLane::Shots && menuAction("Add shot at end")) {
            addShotAtEnd(engine);
        }
        if (menu_.header == StripLane::Audio && menuAction("Audio clips...")) {
            ImGui::CloseCurrentPopup();
            openAudioClips_ = true;
        }
        return;
    }

    switch (menu_.lane) {
    case StripLane::Shots: {
        if (valid(menu_.index, piece.shots.size())) {
            const auto index = static_cast<std::size_t>(menu_.index);
            seq::Shot& shot = piece.shots[index];
            menuSubject(fmt::format("Shot: {}", shot.name));
            if (menuAction("Select")) {
                selection_ = Selection::Shot;
                selected_ = menu_.index;
            }
            if (menuAction("Duplicate")) {
                if (const auto made = seq::duplicateShot(piece.shots, index)) {
                    selection_ = Selection::Shot;
                    selected_ = static_cast<int>(*made);
                    touch();
                }
            }
            // Splitting is a real operation on a shot -- two shots whose durations add up to the
            // original's -- and it is offered only where it would produce two shots that are not
            // degenerate, rather than as a row that is always there and usually refuses.
            //
            // **The enabled test and the action are now the same question asked once** (ADR-356).
            // It used to compute its own bounds here and then call `splitShot`, which snapped the
            // cut nowhere and recorded no undo step -- so a Split done from this menu landed off the
            // grid every drag on the strip lands on, and Cmd+Z could not take it back. Both are
            // `planSliceAt`'s answer now, the same one Cmd+click gets.
            sliceItem("Split at pointer", StripLane::Shots, at, -1);
            ImGui::Separator();
            if (menuAction("Delete", shortcut::kDelete)) {
                beginEdit(engine);
                piece.shots.erase(piece.shots.begin() + static_cast<std::ptrdiff_t>(index));
                selection_ = Selection::None;
                selected_ = -1;
                touch();
                commitEdit(engine, "Delete shot");
            }
        } else {
            menuSubject("Shots lane");
            if (menuAction("Add shot here")) {
                addShotAt(engine, at);
            }
            if (menuAction("Add shot at end")) {
                addShotAtEnd(engine);
            }
        }
        break;
    }
    case StripLane::Overlays: {
        if (valid(menu_.index, piece.overlays.size())) {
            const auto index = static_cast<std::size_t>(menu_.index);
            seq::OverlayCue& cue = piece.overlays[index];
            menuSubject(fmt::format("Overlay: {}", cue.content.empty() ? cue.id : cue.content));
            if (menuAction("Select")) {
                selection_ = Selection::Overlay;
                selected_ = menu_.index;
            }
            if (menuAction("Duplicate")) {
                seq::OverlayCue copy = cue;
                copy.id = fmt::format("{}-copy{}", cue.id, piece.overlays.size());
                const double length = cue.durationSeconds();
                copy.startSeconds = cue.endSeconds;
                copy.endSeconds = copy.startSeconds + length;
                piece.overlays.insert(piece.overlays.begin() + static_cast<std::ptrdiff_t>(index) + 1,
                                      std::move(copy));
                selected_ = menu_.index + 1;
                selection_ = Selection::Overlay;
                touch();
            }
            sliceItem("Split at pointer", StripLane::Overlays, at, -1);
            ImGui::Separator();
            if (menuAction("Delete", shortcut::kDelete)) {
                beginEdit(engine);
                piece.overlays.erase(piece.overlays.begin() + static_cast<std::ptrdiff_t>(index));
                selection_ = Selection::None;
                selected_ = -1;
                touch();
                commitEdit(engine, "Delete lyric");
            }
        } else {
            menuSubject("Overlays lane");
            if (menuAction("Add lyric here")) {
                addLyricAt(engine, at);
            }
        }
        break;
    }
    case StripLane::Audio: {
        if (valid(menu_.index, static_cast<int>(engine.audioClips().size()))) {
            const auto index = static_cast<std::size_t>(menu_.index);
            std::vector<audio::AudioClip> clips = engine.audioClips();
            menuSubject(fmt::format("Clip: {}", clips[index].name.empty()
                                                    ? clips[index].file.filename().string()
                                                    : clips[index].name));
            if (menuToggle("Enabled", clips[index].enabled)) {
                clips[index].enabled = !clips[index].enabled;
                applyAudioClips(engine, std::move(clips));
                break;
            }
            if (menuAction("Move start to pointer")) {
                clips[index].startSeconds = std::max(0.0, at);
                applyAudioClips(engine, std::move(clips));
                break;
            }
            // **A cut is the one edit the audio lane does accept in place** (ADR-356). Moving and
            // trimming a clip stayed in the Audio... popup because making them drag gestures stole
            // the click that scrubs (ADR-103) -- but a slice is Cmd+click and a menu row, and
            // neither of those is the plain left click that lane's promise is about. This row is
            // that gesture's face; both go through `performSlice`, which knows a clip edit re-mixes.
            sliceItem("Split at pointer", StripLane::Audio, at, -1);
            ImGui::Separator();
            if (menuAction("Remove clip", shortcut::kDelete)) {
                beginEdit(engine, /*touchesAudio=*/true);
                clips.erase(clips.begin() + static_cast<std::ptrdiff_t>(index));
                audioSelected_ = -1;
                applyAudioClips(engine, std::move(clips));
                commitEdit(engine, "Remove audio clip");
                break;
            }
            if (menuAction("Audio clips...")) {
                ImGui::CloseCurrentPopup();
                openAudioClips_ = true;
            }
        } else {
            menuSubject("Audio");
            if (menuAction("Open audio...", nullptr, onOpenAudio != nullptr)) {
                ImGui::CloseCurrentPopup();
                if (onOpenAudio) {
                    onOpenAudio();
                }
            }
        }
        break;
    }
    case StripLane::Actors: {
        // This lane had no body menu at all before (ADR-356): a right-click on an actor's clips fell
        // through to the generic Timeline menu, so the one thing you can do to a clip cue in place
        // was unreachable from the pointer that was already on it.
        if (valid(menu_.actorRow, piece.actors.size())) {
            menuSubject(fmt::format("Performer: {}",
                                    piece.actors[static_cast<std::size_t>(menu_.actorRow)].id));
            sliceItem("Split clip cue at pointer", StripLane::Actors, at, menu_.actorRow);
        } else {
            menuSubject("Performers");
        }
        break;
    }
    case StripLane::Sections: {
        if (valid(menu_.index, piece.sectionTimeline.sections.size())) {
            const auto index = static_cast<std::size_t>(menu_.index);
            menuSubject(fmt::format("Section: {}",
                                    piece.shotLanguage.displayName(piece.sectionTimeline.sections[index])));
            if (menuAction("Select")) {
                selection_ = Selection::Section;
                selected_ = menu_.index;
            }
            // `splitSection` takes a time and refuses a split that would leave a section shorter
            // than its minimum, so the enabled test asks the same question the operation will:
            // an item that is offered and then declines is worse than one that was never offered.
            // Both halves of that promise are `planSliceAt` now (ADR-356), which also puts the cut
            // on the SECTION grid -- the one a boundary drag obeys, so the boundary this makes can
            // be nudged afterwards without moving somewhere nobody put it.
            sliceItem("Split here", StripLane::Sections, at, -1);
            // Not "delete": the structure is gapless, so removing a section gives its time to a
            // neighbour rather than leaving a hole, and the label says which of those it is.
            if (menuAction("Remove (merge into neighbour)", nullptr,
                           piece.sectionTimeline.sections.size() > 1)) {
                if (song::removeSection(piece.sectionTimeline, index)) {
                    selection_ = Selection::None;
                    selected_ = -1;
                    piece.refreshSectionMarkers();
                    touch();
                }
            }
        } else {
            menuSubject("Sections");
            if (menuAction("Analyze song", nullptr, engine.track() != nullptr && work_ == nullptr)) {
                startStructureAnalysis(engine, true);
            }
        }
        break;
    }
    case StripLane::Contacts:
    case StripLane::Ruler:
    case StripLane::None:
    default: {
        menuSubject("Timeline");
        if (menuAction("Play / pause", shortcut::kPlayPause)) {
            engine.togglePlay();
        }
        if (menuAction("Move playhead here")) {
            engine.seekSeconds(std::clamp(at, 0.0, std::max(piece.duration(), 1.0)));
        }
        ImGui::Separator();
        if (menuAction("Add shot here")) {
            addShotAt(engine, at);
        }
        if (menuAction("Add lyric here")) {
            addLyricAt(engine, at);
        }
        ImGui::Separator();
        if (menuAction("Zoom to fit")) {
            zoom_ = 1.0f;
            view_ = 0.0;
        }
        break;
    }
    }
}

// ---- the small mutations the toolbar and the context menu share ---------------------------------
//
// Factored out of `drawToolbar` rather than copied into the menu. Two paths that add a shot and
// disagree about what a new shot looks like is exactly the drift the addendum's section 10 is
// about; the world editor avoids it by routing everything through `EditSystem`, and the sequencer
// has no such system, so the next best thing is one function.

void SequencePanel::addShotAt(app::Engine& engine, double seconds) {
    seq::Sequence& piece = engine.sequence();
    seq::Shot shot;
    shot.name = fmt::format("shot {}", piece.shots.size() + 1);
    shot.startSeconds = std::max(0.0, seconds);
    shot.durationSeconds = 8.0;
    if (!piece.shots.empty()) {
        shot.scene = piece.shots.back().scene;
    } else if (!piece.scenes.empty()) {
        shot.scene = piece.scenes.front().id;
    }
    app::FocalTarget subject;
    subject.radius = 10.0f;
    if (!piece.actors.empty()) {
        subject.position = piece.actors.front().positionAt(shot.startSeconds);
        subject.name = piece.actors.front().id;
    }
    shot.camera = seq::cameraFromPreset(seq::CameraPreset::Wide, subject);
    if (!piece.actors.empty()) {
        shot.camera.lookAtActor = piece.actors.front().id;
    }
    piece.shots.push_back(std::move(shot));
    // Kept in time order, because a shot inherits the *previous* shot's scene slot and "previous"
    // is a position in this vector. Adding one in the middle without sorting would silently change
    // which slot the shots after it inherit.
    std::stable_sort(piece.shots.begin(), piece.shots.end(),
                     [](const seq::Shot& l, const seq::Shot& r) {
                         return l.startSeconds < r.startSeconds;
                     });
    selection_ = Selection::Shot;
    selected_ = static_cast<int>(std::distance(
        piece.shots.begin(),
        std::find_if(piece.shots.begin(), piece.shots.end(), [&](const seq::Shot& s) {
            return s.startSeconds == std::max(0.0, seconds);
        })));
    touch();
}

void SequencePanel::addShotAtEnd(app::Engine& engine) {
    const seq::Sequence& piece = engine.sequence();
    // A new shot starts where the piece currently ends, so shots never overlap by accident --
    // which validate() would refuse anyway, loudly, on the next install.
    addShotAt(engine, piece.shots.empty() ? 0.0 : piece.shots.back().endSeconds());
}

void SequencePanel::addLyricAt(app::Engine& engine, double seconds) {
    seq::Sequence& piece = engine.sequence();
    seq::OverlayCue cue;
    cue.id = fmt::format("cue{:03}", piece.overlays.size() + 1);
    cue.content = "LYRIC";
    cue.style = "lyric";
    cue.startSeconds = std::max(0.0, seconds);
    cue.endSeconds = cue.startSeconds + 3.0;
    cue.anchor = glm::vec2(0.5f, 0.16f);
    cue.preset = seq::OverlayPreset::FadeInOut;
    cue.order = 10;
    piece.overlays.push_back(std::move(cue));
    selection_ = Selection::Overlay;
    selected_ = static_cast<int>(piece.overlays.size()) - 1;
    touch();
}

// ---- the selection set -------------------------------------------------------------------------

bool SequencePanel::isChosen(Selection kind, int index) const {
    if (selection_ == kind && selected_ == index) {
        return true; // the primary is always part of the selection
    }
    return std::any_of(chosen_.begin(), chosen_.end(), [&](const SelectedItem& i) {
        return i.kind == kind && i.index == index;
    });
}

void SequencePanel::chooseOne(Selection kind, int index) {
    chosen_.clear();
    selection_ = kind;
    selected_ = index;
    // The audio lane keeps its own index because a clip is addressed by it everywhere else in this
    // file; kept in step here so the two cannot disagree about what is selected.
    audioSelected_ = kind == Selection::Clip ? index : -1;
}

std::vector<SequencePanel::SelectedItem> SequencePanel::itemsIn(
    const app::Engine& engine, const StripLanes& lanes, float axisX, float width, double view,
    double span, float x0, float y0, float x1, float y1) const {
    // **Computed from the data and the lane geometry, never from anything that was drawn.** The
    // blocks on screen are themselves a function of those two things, so working from the same
    // inputs is what stops the band and the picture disagreeing about where a block is -- the exact
    // class of bug ADR-103 records, where the hit test and the drawing each did their own
    // arithmetic.
    const seq::Sequence& piece = engine.sequence();
    const float left = std::min(x0, x1);
    const float right = std::max(x0, x1);
    const float top = std::min(y0, y1);
    const float bottom = std::max(y0, y1);

    const auto toX = [&](double seconds) {
        return axisX + static_cast<float>((seconds - view) / span) * width;
    };
    // Two spans overlap if neither ends before the other starts. Touching counts: a band dragged
    // exactly onto a block's edge has selected it as far as anyone watching is concerned.
    const auto overlaps = [](float a0, float a1, float b0, float b1) {
        return a0 <= b1 && b0 <= a1;
    };
    const auto rowHit = [&](float laneTop, float laneHeight, double startSeconds, double endSeconds) {
        return overlaps(top, bottom, laneTop, laneTop + laneHeight) &&
               overlaps(left, right, toX(startSeconds), toX(endSeconds));
    };

    std::vector<SelectedItem> out;
    if (lanes.hasAudio) {
        const auto& clips = engine.audioClips();
        for (std::size_t i = 0; i < clips.size(); ++i) {
            // `durationSeconds == 0` means "the rest of the file", so the arithmetic spelling of a
            // clip's end is a zero-length span for almost every clip there is -- and a band that
            // tests it catches nothing. The same call the lane draws with.
            const double end = audio::clipEndSeconds(clips[i], engine.clipSource(clips[i].file).get());
            if (rowHit(lanes.audioTop(), lanes.audioLaneHeight, clips[i].startSeconds, end)) {
                out.push_back({Selection::Clip, static_cast<int>(i)});
            }
        }
    }
    for (std::size_t i = 0; i < piece.shots.size(); ++i) {
        if (rowHit(lanes.shotsTop(), lanes.laneHeight, piece.shots[i].startSeconds,
                   piece.shots[i].endSeconds())) {
            out.push_back({Selection::Shot, static_cast<int>(i)});
        }
    }
    // ADR-2901: the rows in the viewport, which are the rows a band can be seen to cross.
    const auto [firstRow, lastRow] = lanes.visibleRows();
    for (std::size_t r = firstRow; r < lastRow && r < rows_.size(); ++r) {
        if (rows_[r].kind != seq::GroupRow::Kind::Actor) {
            continue;
        }
        const float laneTop = std::max(lanes.rowTop(r), lanes.actorsTop());
        const float laneBottom = std::min(lanes.rowTop(r) + lanes.rowHeight(r), lanes.tracksBottom());
        // An actor is selected by touching its lane at all, not by touching one of its cues: the
        // lane is the object here, and a performer with no clips would otherwise be unselectable.
        if (laneBottom > laneTop && overlaps(top, bottom, laneTop, laneBottom) &&
            overlaps(left, right, axisX, axisX + width)) {
            out.push_back({Selection::Actor, rows_[r].actorIndex});
        }
    }
    if (lanes.hasOverlays) {
        for (std::size_t i = 0; i < piece.overlays.size(); ++i) {
            if (rowHit(lanes.overlaysTop(), lanes.laneHeight, piece.overlays[i].startSeconds,
                       piece.overlays[i].endSeconds)) {
                out.push_back({Selection::Overlay, static_cast<int>(i)});
            }
        }
    }
    // Sections are deliberately not selectable by band, for the reason they are not deletable by
    // key: a section is a landmark rather than an object, and sweeping a band across the strip
    // should not put the song's structure in the bin along with the shots.
    return out;
}

void SequencePanel::beginEdit(app::Engine& engine, bool touchesAudio) {
    if (edits == nullptr) {
        return;
    }
    auto change = std::make_unique<TimelineChange>();
    change->before = engine.sequence();
    change->clipsTouched = touchesAudio;
    if (touchesAudio) {
        change->clipsBefore.assign(engine.audioClips().begin(), engine.audioClips().end());
    }
    pendingEdit_ = std::move(change);
}

void SequencePanel::commitEdit(app::Engine& engine, std::string label) {
    if (!pendingEdit_) {
        return;
    }
    std::unique_ptr<TimelineChange> change = std::move(pendingEdit_);
    change->after = engine.sequence();
    if (change->clipsTouched) {
        change->clipsAfter.assign(engine.audioClips().begin(), engine.audioClips().end());
    }
    EditCommand command(std::move(label));
    command.timeline = std::move(change);
    edits->history().push(std::move(command));
}

// ---- the slice tool (ADR-356) --------------------------------------------------------------------
//
// Three functions, and the split between them is the point. `sliceBlocksFor` says where the blocks
// are, `ui::planSlice` decides, and `performSlice` mutates. Only the middle one holds the rule, only
// the last one can fail to be undoable, and neither reads a mouse -- so the cmd-click, the context
// menu and the inspector's button are three call sites of one operation rather than three
// operations that happen to have the same name.

std::vector<SliceBlock> SequencePanel::sliceBlocksFor(const app::Engine& engine, StripLane lane,
                                                      int actorRow) const {
    const seq::Sequence& piece = engine.sequence();
    std::vector<SliceBlock> blocks;
    switch (lane) {
    case StripLane::Shots:
        blocks.reserve(piece.shots.size());
        for (const seq::Shot& shot : piece.shots) {
            blocks.push_back({shot.startSeconds, shot.endSeconds()});
        }
        break;
    case StripLane::Sections:
        blocks.reserve(piece.sectionTimeline.sections.size());
        for (const song::Section& section : piece.sectionTimeline.sections) {
            blocks.push_back({section.startSeconds, section.endSeconds});
        }
        break;
    case StripLane::Audio:
        blocks.reserve(engine.audioClips().size());
        for (const audio::AudioClip& clip : engine.audioClips()) {
            blocks.push_back({clip.startSeconds,
                              audio::clipEndSeconds(clip, engine.clipSource(clip.file).get())});
        }
        break;
    case StripLane::Overlays:
        blocks.reserve(piece.overlays.size());
        for (const seq::OverlayCue& cue : piece.overlays) {
            blocks.push_back({cue.startSeconds, cue.endSeconds});
        }
        break;
    case StripLane::Actors: {
        if (actorRow < 0 || static_cast<std::size_t>(actorRow) >= piece.actors.size()) {
            break;
        }
        const seq::Actor& actor = piece.actors[static_cast<std::size_t>(actorRow)];
        const double endOfPiece = piece.duration();
        blocks.reserve(actor.clips.size());
        for (std::size_t i = 0; i < actor.clips.size(); ++i) {
            // A cue is an instant; the block is the stretch until the next one. The same span the
            // lane draws, computed the same way, because a slice that disagreed with the picture
            // about where a block ends is the drift ADR-103 is the record of.
            const double end = i + 1 < actor.clips.size() ? actor.clips[i + 1].timeSeconds : endOfPiece;
            blocks.push_back({actor.clips[i].timeSeconds, end});
        }
        break;
    }
    case StripLane::Ruler:
    case StripLane::None:
    default:
        break;
    }
    return blocks;
}

SlicePlan SequencePanel::planSliceAt(const app::Engine& engine, StripLane lane, double rawSeconds,
                                     int actorRow) const {
    // **The lane picks the grid, and the grid is one of the two the strip already has.** Not a third
    // snap of the slice tool's own: `snap` and `snapSection` are what the drags obey, and a cut that
    // landed somewhere neither of them would put a boundary would be a cut you could not then nudge
    // without it moving. See `ui::sliceGridFor` for why the section lane is the odd one out.
    const double snapped = sliceGridFor(lane) == SliceGrid::Section ? snapSection(engine, rawSeconds)
                                                                    : snap(engine, rawSeconds);
    const double minimum = lane == StripLane::Sections ? kMinSectionSeconds : kMinBlockSeconds;
    const std::vector<SliceBlock> blocks = sliceBlocksFor(engine, lane, actorRow);
    SlicePlan plan = planSlice(lane, blocks, rawSeconds, snapped, minimum, actorRow);
    if (plan.legal() && lane == StripLane::Actors && actorLocked(engine, actorRow)) {
        plan.refusal = SliceRefusal::TrackLocked; // ADR-3011
    }
    return plan;
}

bool SequencePanel::performSlice(app::Engine& engine, const SlicePlan& plan) {
    if (!plan.legal()) {
        status_ = sliceRefusalMessage(plan.refusal);
        return false;
    }
    seq::Sequence& piece = engine.sequence();
    const auto index = static_cast<std::size_t>(plan.index);
    bool cut = false;
    // One `beginEdit`/`commitEdit` bracket around the whole thing, whichever lane it lands in, so a
    // slice is exactly one Cmd+Z. `touchesAudio` comes off the plan rather than being spelled at
    // each of the five call sites below -- the audio lane re-mixes the piece and the other four must
    // say they did not.
    beginEdit(engine, plan.touchesAudio());
    switch (plan.kind) {
    case SliceKind::Shot:
        if (const auto made = seq::splitShot(piece.shots, index, plan.atSeconds, kMinBlockSeconds)) {
            selection_ = Selection::Shot;
            selected_ = static_cast<int>(*made);
            chosen_.clear();
            cut = true;
        }
        break;
    case SliceKind::Section:
        if (const auto made = song::splitSection(piece.sectionTimeline, plan.atSeconds,
                                                 kMinSectionSeconds)) {
            selection_ = Selection::Section;
            selected_ = static_cast<int>(*made);
            chosen_.clear();
            piece.refreshSectionMarkers();
            cut = true;
        }
        break;
    case SliceKind::AudioClip: {
        std::vector<audio::AudioClip> clips = engine.audioClips();
        if (index >= clips.size()) {
            break;
        }
        const double end = audio::clipEndSeconds(clips[index], engine.clipSource(clips[index].file).get());
        if (const auto made = audio::splitClip(clips, index, plan.atSeconds, end, kMinBlockSeconds)) {
            selection_ = Selection::Clip;
            selected_ = static_cast<int>(*made);
            audioSelected_ = static_cast<int>(*made);
            chosen_.clear();
            applyAudioClips(engine, std::move(clips));
            cut = true;
        }
        break;
    }
    case SliceKind::Overlay:
        if (const auto made = seq::splitOverlay(piece.overlays, index, plan.atSeconds, kMinBlockSeconds)) {
            selection_ = Selection::Overlay;
            selected_ = static_cast<int>(*made);
            chosen_.clear();
            cut = true;
        }
        break;
    case SliceKind::ActorClip: {
        if (plan.actorRow < 0 || static_cast<std::size_t>(plan.actorRow) >= piece.actors.size()) {
            break;
        }
        seq::Actor& actor = piece.actors[static_cast<std::size_t>(plan.actorRow)];
        if (seq::splitActorClip(actor, index, plan.atSeconds, piece.duration(), kMinBlockSeconds)) {
            selection_ = Selection::Actor;
            selected_ = plan.actorRow;
            chosen_.clear();
            cut = true;
        }
        break;
    }
    case SliceKind::None:
    default:
        break;
    }
    if (!cut) {
        // The plan said legal and the operation refused anyway. That is a disagreement between the
        // two, not a thing a person did, and it gets said rather than swallowed -- the whole reason
        // `planSlice` asks the same question the operations do is so this line never prints.
        status_ = "the slice was refused by the operation";
        abandonEdit();
        return false;
    }
    touch();
    commitEdit(engine, fmt::format("Slice {}", sliceKindName(plan.kind)));
    status_ = fmt::format("sliced the {} at {:.2f}s", sliceKindName(plan.kind), plan.atSeconds);
    return true;
}

void SequencePanel::applyAudioClips(app::Engine& engine, std::vector<audio::AudioClip> clips) {
    // A re-mix is a pass over every sample in the piece (ADR-103), which is why this is only ever
    // reached from a discrete act -- a menu item, a field committed -- and never from a drag.
    if (auto r = engine.setAudioClips(std::move(clips)); !r) {
        status_ = r.error().message;
    }
}

// The grips on a block's edges. Drawn only under the pointer or while that edge is being dragged:
// a lane of clips each wearing two permanent handles is a picket fence, and the affordance is
// wanted at the moment somebody reaches for it rather than at all times.
void SequencePanel::drawEdgeGrip(ImDrawList* draw, ImVec2 a, ImVec2 b, BlockZone zone, Drag active,
                                 bool isShot) {
    const bool leftLive = zone == BlockZone::LeftEdge ||
                          active == (isShot ? Drag::TrimShotStart : Drag::TrimOverlayStart);
    const bool rightLive = zone == BlockZone::RightEdge ||
                           active == (isShot ? Drag::TrimShotEnd : Drag::TrimOverlayEnd);
    if (!leftLive && !rightLive) {
        return;
    }
    const Palette& pal = palette();
    const float inset = 2.5f;
    const auto grip = [&](float x) {
        draw->AddRectFilled(ImVec2(x - 1.5f, a.y + inset), ImVec2(x + 1.5f, b.y - inset),
                            pal.borderStrong, 1.0f);
    };
    if (leftLive) {
        grip(a.x + 3.0f);
    }
    if (rightLive) {
        grip(b.x - 3.0f);
    }
}


// ---- inspectors --------------------------------------------------------------------------------

void SequencePanel::drawInspector(app::Engine& engine) {
    seq::Sequence& piece = engine.sequence();
    // The selected thing first, then the piece-wide collections. What a person is looking at should
    // be at the top of what they are looking at: Scenes and Performers belong to the whole piece and
    // do not change when the selection does, so they were pushing the thing that DID change off the
    // bottom of the panel.
    switch (selection_) {
    case Selection::Shot:
        if (selected_ >= 0 && selected_ < static_cast<int>(piece.shots.size())) {
            drawShotInspector(engine, piece.shots[static_cast<std::size_t>(selected_)]);
        }
        break;
    case Selection::Actor:
        if (selected_ >= 0 && selected_ < static_cast<int>(piece.actors.size())) {
            // ADR-3011: a track in a locked group is shown, not edited.
            const bool locked = actorLocked(engine, selected_);
            ImGui::BeginDisabled(locked);
            drawActorInspector(engine, piece.actors[static_cast<std::size_t>(selected_)]);
            ImGui::EndDisabled();
        }
        break;
    case Selection::Overlay:
        if (selected_ >= 0 && selected_ < static_cast<int>(piece.overlays.size())) {
            drawOverlayInspector(engine, piece.overlays[static_cast<std::size_t>(selected_)]);
        }
        break;
    case Selection::Section:
        if (selected_ >= 0 && selected_ < static_cast<int>(piece.sectionTimeline.sections.size())) {
            drawSectionInspector(engine, static_cast<std::size_t>(selected_));
        }
        break;
    case Selection::Clip: {
        // An audio clip has an inspector already -- the Audio... dialog, which owns adding,
        // removing, gain and audition. Repeating those controls here would be a second place to
        // edit one thing, so this says what is selected and what the two ways to act on it are.
        const auto& clips = engine.audioClips();
        if (audioSelected_ >= 0 && audioSelected_ < static_cast<int>(clips.size())) {
            const audio::AudioClip& clip = clips[static_cast<std::size_t>(audioSelected_)];
            ImGui::TextUnformatted(clip.name.empty() ? clip.file.filename().string().c_str()
                                                     : clip.name.c_str());
            ImGui::TextDisabled("audio clip -- %s to remove it, or open Audio... to set its gain.",
                                shortcut::kDelete);
            if (ImGui::SmallButton("Audio clips...")) {
                openAudioClips_ = true;
            }
        } else {
            ImGui::TextDisabled("the selected clip is gone.");
        }
        break;
    }
    case Selection::None:
        ImGui::TextDisabled("Click a section, a shot, a character lane or a lyric to edit it.");
        break;
    }
    ImGui::Spacing();
    drawSceneSlots(engine);
    drawPerformerRules(engine);
}

void SequencePanel::drawSectionInspector(app::Engine& engine, std::size_t index) {
    seq::Sequence& piece = engine.sequence();
    song::Section& section = piece.sectionTimeline.sections[index];
    ImGui::SeparatorText("Section");

    std::strncpy(labelBuffer_, section.label.c_str(), sizeof(labelBuffer_) - 1);
    labelBuffer_[sizeof(labelBuffer_) - 1] = '\0';
    ImGui::SetNextItemWidth(200);
    if (ImGui::InputText("name", labelBuffer_, sizeof(labelBuffer_))) {
        if (song::setSectionLabel(piece.sectionTimeline, index, labelBuffer_)) {
            piece.refreshSectionMarkers();
            touch();
        }
    }
    if (ImGui::IsItemHovered()) {
        tooltip("What events call this section. Leave it empty to use the type's name.");
    }

    // The type, from the `ShotLanguage` -- which is the person's vocabulary, built-ins and their own
    // together. This used to offer `analysis::allSectionFunctions()`: the DETECTOR's thirteen
    // categories, which is a different list for a different purpose. A person choosing what a
    // passage *is* is choosing from their own vocabulary, and "Ocean Ambience" has to be in it or
    // the custom-type feature has nowhere to appear.
    {
        const std::vector<const song::SectionType*> types = piece.shotLanguage.types();
        int current = 0;
        std::vector<const char*> names;
        names.reserve(types.size());
        for (std::size_t i = 0; i < types.size(); ++i) {
            names.push_back(types[i]->name.c_str());
            if (types[i]->id == section.type) {
                current = static_cast<int>(i);
            }
        }
        ImGui::SetNextItemWidth(200);
        if (!names.empty() &&
            ImGui::Combo("type", &current, names.data(), static_cast<int>(names.size()))) {
            if (song::setSectionType(piece.sectionTimeline, index,
                                     types[static_cast<std::size_t>(current)]->id,
                                     piece.shotLanguage)) {
                piece.refreshSectionMarkers();
                touch();
                sectionsEdited();
            }
        }
        if (ImGui::IsItemHovered() && current < static_cast<int>(types.size())) {
            tooltip("%s", types[static_cast<std::size_t>(current)]->description.c_str());
        }
    }

    // The treatment. Storing the ABSENCE of an override is what makes "change the type and the
    // treatment follows, unless I chose one" fall out of the model rather than needing a rule, so
    // the first entry clears the override rather than setting a value equal to the default.
    {
        const song::SectionType* type = piece.shotLanguage.type(section.type);
        const std::vector<const song::ShotIntent*> intents = piece.shotLanguage.intents();
        std::vector<std::string> owned;
        owned.emplace_back(type != nullptr
                               ? fmt::format("default ({})", type->defaultShotIntent)
                               : std::string("default"));
        int current = 0;
        for (std::size_t i = 0; i < intents.size(); ++i) {
            owned.push_back(intents[i]->name);
            if (section.shotIntent && *section.shotIntent == intents[i]->id) {
                current = static_cast<int>(i) + 1;
            }
        }
        std::vector<const char*> names;
        names.reserve(owned.size());
        for (const std::string& n : owned) {
            names.push_back(n.c_str());
        }
        ImGui::SetNextItemWidth(200);
        if (ImGui::Combo("shot", &current, names.data(), static_cast<int>(names.size()))) {
            const bool ok =
                current == 0
                    ? song::clearSectionShotIntent(piece.sectionTimeline, index)
                    : song::setSectionShotIntent(piece.sectionTimeline, index,
                                                 intents[static_cast<std::size_t>(current - 1)]->id,
                                                 piece.shotLanguage);
            if (ok) {
                touch();
                sectionsEdited();
            }
        }
        if (ImGui::IsItemHovered()) {
            tooltip("What this section should look like. 'default' follows the type, so "
                              "changing the type changes the treatment too.");
        }
        // ADR-921: what the treatment does to the cutting, said where the treatment is chosen -- the
        // one place an accelerating riser or a held suspension can be traced to from the picture.
        const song::ShotIntent& treatment = piece.shotLanguage.intentFor(section);
        ImGui::TextDisabled("cuts: %s", app::arcCutNote(treatment.arc));
        if (ImGui::IsItemHovered()) {
            tooltip("How Song Mode paces this section's shots, from its treatment's arc. The\n"
                    "Camera section's Direction rows (Edit) 'Shortest shot', 'Shortest build shot' and\n"
                    "'Longest shot' set the range; the treatment's cut rate and the music's density set where\n"
                    "in it this section sits. Every cut lands on a beat.");
        }
        // ...and how far the arc carries the cut rate across this section, read through the cue --
        // the treatment with its arc applied at a second, the same arithmetic the director's
        // `SongPlanSection::intentAt` uses (ADR-920).
        if (treatment.arc != song::Arc::Steady) {
            const std::vector<song::SectionCue> cues = song::cueSheet(piece.sectionTimeline, piece.shotLanguage);
            if (index < cues.size()) {
                const song::SectionCue& cue = cues[index];
                ImGui::TextDisabled("cut rate %.0f%% at its start, %.0f%% at its end",
                                    static_cast<double>(cue.intentAt(cue.startSeconds).cutFrequency) * 100.0,
                                    static_cast<double>(cue.intentAt(cue.endSeconds).cutFrequency) * 100.0);
            }
        }
    }
    // ADR-937: and what the treatment is, dial by dial -- editable when it is the project's own.
    drawTreatmentSettings(engine, index);

    // ADR-899: the number `section.energy` publishes while the playhead is in this section -- what a
    // route keyed to it reads -- and what the audio under the span measures (level-free), so a
    // section's sound can be read where the section is. Read-only: the energy is the timeline's
    // (detected, or typed into the project), the profile is the track's.
    ImGui::TextDisabled("section.energy %.2f", static_cast<double>(section.energy));
    if (ImGui::IsItemHovered()) {
        tooltip("What the section.energy signal carries in this section -- route it to scale anything\n"
                "by the section. Detected sections carry the analysis's energy; authored ones what\n"
                "their author typed.");
    }
    if (const analysis::AnalysisTrack* track = engine.track(); track != nullptr && !track->empty()) {
        const analysis::SpanProfile p = analysis::profileSpan(*track, section.startSeconds, section.endSeconds);
        if (p.measured()) {
            ImGui::TextDisabled("measured: energy %.2f, %.1f onsets/s, brightness %.0f Hz",
                                static_cast<double>(p.energy), static_cast<double>(p.onsetRate),
                                static_cast<double>(p.brightnessHz));
            if (ImGui::IsItemHovered()) {
                tooltip("The audio under this section, measured independently of loudness: the energy\n"
                        "composite (audio.energy), onsets per second (audio.onsetRate) and the mean\n"
                        "spectral centroid.");
            }
        }
    }

    // **Making a type, which until now had to be done by editing the project file.**
    //
    // The model has supported custom types since ADR-247 and the picker above lists them, but there
    // was no way to *create* one from the editor -- so "Ocean Ambience", the spec's own proof that
    // the architecture is not hard-coded around Verse and Chorus, was unreachable in the feature
    // built to hold it.
    //
    // Two fields and a treatment, which is what `SectionType` needs and no more. The id is derived
    // from the name rather than asked for: an id is a stable key a project file carries and a person
    // should not have to invent one, and `song::makeId` is the one place that derivation lives.
    if (ImGui::Button("+ New type...")) {
        newTypeName_[0] = '\0';
        newTypeDescription_[0] = '\0';
        newTypeIntent_ = 0;
        ImGui::OpenPopup("new-section-type");
    }
    if (ImGui::IsItemHovered()) {
        tooltip("Add a section type of your own -- \"Ocean Ambience\", \"Dream "
                          "Sequence\" -- and give it a default treatment.");
    }
    if (ImGui::BeginPopup("new-section-type")) {
        ImGui::SetNextItemWidth(220);
        ImGui::InputText("name", newTypeName_, sizeof(newTypeName_));
        ImGui::SetNextItemWidth(220);
        ImGui::InputText("description", newTypeDescription_, sizeof(newTypeDescription_));

        const std::vector<const song::ShotIntent*> intents = piece.shotLanguage.intents();
        std::vector<const char*> intentNames;
        intentNames.reserve(intents.size());
        for (const song::ShotIntent* intent : intents) {
            intentNames.push_back(intent->name.c_str());
        }
        ImGui::SetNextItemWidth(220);
        if (!intentNames.empty()) {
            ImGui::Combo("default shot", &newTypeIntent_, intentNames.data(),
                         static_cast<int>(intentNames.size()));
        }

        // The id is shown, not editable: a person should see the key their project will carry
        // without being asked to choose it, and seeing it is what makes "that name is already taken"
        // comprehensible when it happens.
        const std::optional<song::SectionTypeId> id = song::makeId(newTypeName_);
        const bool taken = id && piece.shotLanguage.hasType(*id);
        if (id) {
            ImGui::TextDisabled("id: %s%s", id->c_str(), taken ? "  (already exists)" : "");
        } else {
            ImGui::TextDisabled("id: --");
        }

        const bool ready = id && !taken && !intents.empty();
        ImGui::BeginDisabled(!ready);
        if (ImGui::Button("Create")) {
            song::SectionType type;
            type.id = *id;
            type.name = newTypeName_;
            type.description = newTypeDescription_;
            type.category = song::SectionCategory::Custom;
            type.defaultShotIntent = intents[static_cast<std::size_t>(newTypeIntent_)]->id;
            if (auto ok = piece.shotLanguage.defineType(std::move(type)); !ok) {
                status_ = ok.error().message;
            } else {
                // Applied to the section the inspector is on, because a person who just made a type
                // while looking at a section meant it for that section. If they did not, the picker
                // above takes it back in one click.
                (void)song::setSectionType(piece.sectionTimeline, index, *id, piece.shotLanguage);
                piece.refreshSectionMarkers();
                touch();
                sectionsEdited();
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // Times in full, because a boundary at 1:02.409117 is the thing this whole feature is about and
    // a display rounded to two places would hide the precision it is claiming to keep.
    ImGui::Text("%s -> %s   (%.3f s)", clock(section.startSeconds).c_str(),
                clock(section.endSeconds).c_str(), section.durationSeconds());
    ImGui::TextDisabled("%.6f -> %.6f s", section.startSeconds, section.endSeconds);

    // Provenance, which the film's model records per FIELD rather than per section: a boundary a
    // person dragged and a label they typed are different claims on a re-analysis, and ADR-247's
    // whole reconciliation rests on telling them apart.
    const std::vector<std::string> editedFields = song::sectionFieldNames(section.edited);
    std::string originText;
    if (section.authored) {
        originText = "authored";
    } else if (editedFields.empty()) {
        originText = "detected";
    } else {
        originText = "edited: ";
        for (std::size_t i = 0; i < editedFields.size(); ++i) {
            originText += (i == 0 ? "" : ", ") + editedFields[i];
        }
    }
    if (!section.authored && editedFields.empty()) {
        ImGui::TextDisabled("%s", originText.c_str());
    } else {
        ImGui::TextColored(ImVec4(0.96f, 0.88f, 0.58f, 1.0f), "%s -- kept when you analyze again",
                           originText.c_str());
    }
    // The detector's confidences are deliberately NOT shown here any more. They are a claim about
    // `analysis::SongStructure`'s sections, and this inspector now edits the film's -- which a person
    // may have moved, split or retyped since. A number carried across that boundary would be a
    // confidence about a span that no longer exists, which is worse than no number (ADR-215 makes
    // the same argument about a touched section).

    // The third face of one operation (ADR-356). It used to split here, in its own three lines, with
    // `snapSection` and no undo step; it now plans and performs exactly as Cmd+click and the context
    // menu do, so the playhead, the pointer and the menu cannot land a cut in three different places.
    if (ImGui::Button("Split at playhead")) {
        const SlicePlan plan =
            planSliceAt(engine, StripLane::Sections, engine.timelineClock().seconds, -1);
        if (performSlice(engine, plan)) {
            status_ = "split; the new section is yours, not the analyzer's";
        }
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(piece.sectionTimeline.sections.size() <= 1);
    if (ImGui::Button("Delete")) {
        if (song::removeSection(piece.sectionTimeline, index)) {
            selection_ = Selection::None;
            selected_ = -1;
            piece.refreshSectionMarkers();
            touch();
        }
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        tooltip("Its time goes to the section before it, so the song stays covered.");
    }
}

// The performer rules, as a list somebody can actually edit (ADR-216).
//
// These were authored by hand in the project JSON until now, which made the one control that
// consumes them permanently greyed out for anybody who had not read the file format. The rules are
// small -- a section kind, who, what, and the verb's object -- so this is a list rather than a
// system.
//
// **Every field is a picker where a picker is possible**, and that is the whole design. A free text
// box here would let somebody name an entity the scene does not have or a verb the action system
// cannot map, and both of those fail at RUN time with a log line nobody is reading. Choosing from
// what exists cannot produce either.
void SequencePanel::drawPerformerRules(app::Engine& engine) {
    seq::Sequence& piece = engine.sequence();
    // Open when this project HAS rules: a collapsed header is the right default for something
    // nobody has used, and the wrong one for something already in the file, where it hides the only
    // place those rules are visible.
    const ImGuiTreeNodeFlags flags =
        piece.sectionPerformance.empty() ? 0 : ImGuiTreeNodeFlags_DefaultOpen;
    if (!ImGui::CollapsingHeader("Performers", flags)) {
        return;
    }
    ImGui::TextDisabled("What the CAST does on a section boundary -- walk, turn, pose, react.\n"
                        "Separate from Song Mode, which directs cameras. Neither needs the other.");

    scene::Composition* composition = engine.composition();
    if (composition == nullptr) {
        ImGui::TextDisabled("no scene loaded");
        return;
    }

    // What this scene actually contains, so a rule cannot name something that is not there.
    std::vector<const char*> entityNames;
    for (const auto& entity : composition->entityWorld().entities()) {
        entityNames.push_back(entity->name().c_str());
    }
    if (entityNames.empty()) {
        ImGui::TextDisabled("this scene has no characters to direct");
        return;
    }

    static constexpr const char* kVerbs[] = {"wait", "move",    "face",    "pose",
                                             "interact", "equip", "unequip", "set"};
    const auto sections = signals::allMusicalSections();
    std::vector<const char*> sectionNames;
    sectionNames.reserve(sections.size());
    for (const signals::MusicalSection kind : sections) {
        sectionNames.push_back(signals::musicalSectionName(kind));
    }

    const auto indexOf = [](const std::vector<const char*>& list, std::string_view value) {
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (value == list[i]) {
                return static_cast<int>(i);
            }
        }
        return 0;
    };

    int removeAt = -1;
    for (std::size_t i = 0; i < piece.sectionPerformance.entries.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        seq::SectionPerformanceEntry& entry = piece.sectionPerformance.entries[i];

        int section = indexOf(sectionNames, signals::musicalSectionName(entry.kind));
        ImGui::SetNextItemWidth(110);
        if (ImGui::Combo("##section", &section, sectionNames.data(),
                         static_cast<int>(sectionNames.size()))) {
            entry.kind = sections[static_cast<std::size_t>(section)];
            touch();
        }
        ImGui::SameLine();

        int subject = indexOf(entityNames, entry.direction.subject);
        ImGui::SetNextItemWidth(110);
        if (ImGui::Combo("##subject", &subject, entityNames.data(),
                         static_cast<int>(entityNames.size()))) {
            entry.direction.subject = entityNames[static_cast<std::size_t>(subject)];
            touch();
        }
        ImGui::SameLine();

        int verb = indexOf({std::begin(kVerbs), std::end(kVerbs)}, entry.direction.verb);
        ImGui::SetNextItemWidth(90);
        if (ImGui::Combo("##verb", &verb, kVerbs, IM_ARRAYSIZE(kVerbs))) {
            entry.direction.verb = kVerbs[verb];
            // The argument means something different for the new verb, so keeping the old one would
            // produce a rule that reads sensibly and does nothing -- an activity name in a target
            // slot, or an entity name where an activity belongs.
            entry.direction.argument.clear();
            touch();
        }
        ImGui::SameLine();

        // **The argument follows the verb**, which is the difference between a form you can use and
        // one where you have to already know the answer. `move` and `face` travel toward a
        // character; `pose` names an activity the rig has; the rest are free or take nothing.
        const std::string& v = entry.direction.verb;
        if (v == "move" || v == "face") {
            int target = indexOf(entityNames, entry.direction.argument);
            ImGui::SetNextItemWidth(110);
            if (ImGui::Combo("##argument", &target, entityNames.data(),
                             static_cast<int>(entityNames.size()))) {
                entry.direction.argument = entityNames[static_cast<std::size_t>(target)];
                touch();
            }
        } else if (v == "pose") {
            // The activities this particular character has, not a fixed list: the packs differ, and
            // offering a clip a rig does not carry is how a rule silently does nothing.
            std::vector<const char*> activities;
            if (const entity::Entity* e = composition->entityWorld().find(entry.direction.subject)) {
                for (const auto& [activity, clip] : e->desc().clips) {
                    static_cast<void>(clip);
                    activities.push_back(activity.c_str());
                }
            }
            if (activities.empty()) {
                ImGui::TextDisabled("(no activities)");
            } else {
                int activity = indexOf(activities, entry.direction.argument);
                ImGui::SetNextItemWidth(110);
                if (ImGui::Combo("##argument", &activity, activities.data(),
                                 static_cast<int>(activities.size()))) {
                    entry.direction.argument = activities[static_cast<std::size_t>(activity)];
                    touch();
                }
            }
        } else if (v == "wait") {
            ImGui::TextDisabled("(nothing to aim at)");
        } else {
            char buffer[96];
            std::strncpy(buffer, entry.direction.argument.c_str(), sizeof(buffer) - 1);
            buffer[sizeof(buffer) - 1] = '\0';
            ImGui::SetNextItemWidth(110);
            if (ImGui::InputText("##argument", buffer, sizeof(buffer))) {
                entry.direction.argument = buffer;
                touch();
            }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("x")) {
            removeAt = static_cast<int>(i);
        }
        ImGui::PopID();
    }
    if (removeAt >= 0) {
        piece.sectionPerformance.entries.erase(piece.sectionPerformance.entries.begin() + removeAt);
        touch();
    }

    if (ImGui::Button("+ Add rule")) {
        seq::SectionPerformanceEntry entry;
        entry.kind = sections.front();
        entry.direction.subject = entityNames.front();
        entry.direction.verb = "pose";
        piece.sectionPerformance.entries.push_back(std::move(entry));
        touch();
    }
    if (!piece.sectionPerformance.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%zu rule(s) -- tick \"Generate performer actions\" when you import",
                            piece.sectionPerformance.entries.size());
    }
}

// ---- the treatment's dials (ADR-937) -----------------------------------------------------------
//
// Under the "shot" picker, for the treatment the section resolves to. The project's own treatments are
// edited in place: an edit replaces the definition in the project's shot language, so every section
// using it follows, the project's save writes it, and each gesture is one undo step (the whole
// sequence, shot language included, is what `beginEdit` photographs). A built-in is code: its dials are
// shown greyed, and "Edit a copy" makes a custom one for this section. Song Mode re-cuts when a gesture
// ends -- not on every frame of a drag, as `onSectionsEdited` asks.
void SequencePanel::drawTreatmentSettings(app::Engine& engine, std::size_t index) {
    seq::Sequence& piece = engine.sequence();
    if (index >= piece.sectionTimeline.sections.size()) {
        return;
    }
    const song::ShotIntent shown = piece.shotLanguage.intentFor(piece.sectionTimeline.sections[index]);
    const bool editable = ui::treatmentEditable(piece.shotLanguage, shown.id);
    const bool open = ImGui::TreeNode("treatment-settings", "treatment settings: %s", shown.name.c_str());
    if (ImGui::IsItemHovered()) {
        tooltip(editable ? "This project's own treatment. Its dials set how Song Mode cuts every section\n"
                           "that uses it; edits are saved with the project."
                         : "A built-in treatment: its dials are shown here. 'Edit a copy' makes one of\n"
                           "the project's own for this section, which you can then change.");
    }
    if (!open) {
        return;
    }
    if (editable) {
        const std::size_t users = ui::treatmentUsers(piece.sectionTimeline, piece.shotLanguage, shown.id);
        ImGui::TextDisabled("this project's own; an edit reaches the %zu section%s using it", users,
                            users == 1 ? "" : "s");
    } else {
        ImGui::TextDisabled("built in: shown, not edited");
        ImGui::SameLine();
        if (ImGui::SmallButton("Edit a copy")) {
            beginEdit(engine);
            const auto copied = ui::copyTreatmentForSection(piece.shotLanguage, piece.sectionTimeline, index);
            if (copied) {
                commitEdit(engine, "Edit a copy of " + shown.name);
                touch();
                sectionsEdited();
            } else {
                abandonEdit();
                status_ = copied.error().message;
            }
            ImGui::TreePop();
            return; // the section's treatment changed under this frame's `shown`
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Makes a copy of '%s' that belongs to this project, gives it to this section,\n"
                    "and opens its dials for editing. Other sections keep the built-in.",
                    shown.name.c_str());
        }
    }

    song::ShotIntent draft = shown;
    // One gesture, one undo step: the first change photographs the sequence, the edit lands at once
    // (so the cut notes above follow a drag), and the gesture's end records it and re-cuts.
    const auto settle = [&](bool changed, bool continuous) {
        if (changed && editable) {
            if (!pendingEdit_) {
                beginEdit(engine);
            }
            if (auto ok = ui::editTreatment(piece.shotLanguage, draft); !ok) {
                status_ = ok.error().message;
            }
            touch();
        }
        const bool finished = continuous ? ImGui::IsItemDeactivatedAfterEdit() : changed;
        if (finished && pendingEdit_) {
            commitEdit(engine, "Treatment " + draft.name);
            sectionsEdited();
        }
    };
    ImGui::BeginDisabled(!editable);
    if (treatmentEditing_ != shown.id) {
        treatmentEditing_ = shown.id;
        std::snprintf(treatmentName_, sizeof(treatmentName_), "%s", shown.name.c_str());
        std::snprintf(treatmentDescription_, sizeof(treatmentDescription_), "%s", shown.description.c_str());
    }
    ImGui::SetNextItemWidth(200);
    const bool renamed = ImGui::InputText("treatment name", treatmentName_, sizeof(treatmentName_));
    if (renamed) {
        draft.name = treatmentName_;
    }
    settle(renamed && !draft.name.empty(), true);
    ImGui::SetNextItemWidth(200);
    const bool described =
        ImGui::InputText("description", treatmentDescription_, sizeof(treatmentDescription_));
    if (described) {
        draft.description = treatmentDescription_;
    }
    settle(described, true);

    for (const ui::TreatmentDial& dial : ui::treatmentDials()) {
        ImGui::PushID(dial.key);
        ImGui::SetNextItemWidth(200);
        switch (dial.kind) {
        case ui::TreatmentDialKind::Amount: {
            settle(ImGui::SliderFloat(dial.label, &(draft.*dial.amount), 0.0f, 1.0f, "%.2f"), true);
            break;
        }
        case ui::TreatmentDialKind::Focus: {
            const std::span<const song::SubjectFocus> all = song::allSubjectFocuses();
            bool changed = false;
            if (ImGui::BeginCombo(dial.label, ui::focusLabel(draft.focus))) {
                for (const song::SubjectFocus f : all) {
                    if (ImGui::Selectable(ui::focusLabel(f), f == draft.focus) && f != draft.focus) {
                        draft.focus = f;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            settle(changed, false);
            break;
        }
        case ui::TreatmentDialKind::Framing: {
            // Two pickers, each offering only the sizes that keep tightest <= widest, so the pair can
            // never be made into one the treatment would refuse.
            bool changed = false;
            if (ImGui::BeginCombo("tightest shot", ui::framingLabel(draft.framing.tightest))) {
                for (const song::Framing f : song::allFramings()) {
                    if (f <= draft.framing.widest &&
                        ImGui::Selectable(ui::framingLabel(f), f == draft.framing.tightest) &&
                        f != draft.framing.tightest) {
                        draft.framing.tightest = f;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered()) {
                tooltip("%s", dial.tip);
            }
            ImGui::SetNextItemWidth(200);
            if (ImGui::BeginCombo("widest shot", ui::framingLabel(draft.framing.widest))) {
                for (const song::Framing f : song::allFramings()) {
                    if (f >= draft.framing.tightest &&
                        ImGui::Selectable(ui::framingLabel(f), f == draft.framing.widest) &&
                        f != draft.framing.widest) {
                        draft.framing.widest = f;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            settle(changed, false);
            break;
        }
        case ui::TreatmentDialKind::Cameras: {
            int fewest = draft.cameras.fewest;
            int most = draft.cameras.most;
            const bool a = ImGui::SliderInt("fewest cameras", &fewest, 1, 8);
            if (a) {
                draft.cameras.fewest = fewest;
                draft.cameras.most = most > 0 ? std::max(most, fewest) : most;
            }
            settle(a, true);
            if (ImGui::IsItemHovered()) {
                tooltip("%s", dial.tip);
            }
            ImGui::SetNextItemWidth(200);
            const bool b = ImGui::SliderInt("most cameras", &most, 0, 8, most <= 0 ? "all there are" : "%d");
            if (b) {
                draft.cameras.most = most > 0 ? std::max(most, draft.cameras.fewest) : 0;
            }
            settle(b, true);
            break;
        }
        case ui::TreatmentDialKind::Arc: {
            bool changed = false;
            if (ImGui::BeginCombo(dial.label, ui::arcLabel(draft.arc))) {
                for (const song::Arc arc : song::allArcs()) {
                    if (ImGui::Selectable(ui::arcLabel(arc), arc == draft.arc) && arc != draft.arc) {
                        draft.arc = arc;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            settle(changed, false);
            break;
        }
        }
        if (ImGui::IsItemHovered()) {
            tooltip("%s", dial.tip);
        }
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    ImGui::TreePop();
}

void SequencePanel::drawSceneSlots(app::Engine& engine) {
    seq::Sequence& piece = engine.sequence();
    if (!ImGui::CollapsingHeader("Scenes")) {
        return;
    }
    ImGui::TextDisabled("A slot is a node a shot can cut to. Switching is visibility, so every\n"
                        "slot stays loaded and a cut costs nothing.");
    scene::Composition* composition = engine.composition();
    for (std::size_t i = 0; i < piece.scenes.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        seq::SceneSlot& slot = piece.scenes[i];
        char id[96];
        std::strncpy(id, slot.id.c_str(), sizeof(id) - 1);
        id[sizeof(id) - 1] = '\0';
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputText("id", id, sizeof(id))) {
            slot.id = id;
            touch();
        }
        ImGui::SameLine();
        char node[96];
        std::strncpy(node, slot.node.c_str(), sizeof(node) - 1);
        node[sizeof(node) - 1] = '\0';
        ImGui::SetNextItemWidth(160);
        if (ImGui::InputText("node", node, sizeof(node))) {
            slot.node = node;
            touch();
        }
        ImGui::SameLine();
        const bool exists = composition != nullptr && composition->findNode(slot.nodeName()) != nullptr;
        if (exists) {
            ImGui::TextDisabled("ok");
        } else {
            ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), "no such node");
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("x")) {
            piece.scenes.erase(piece.scenes.begin() + static_cast<std::ptrdiff_t>(i));
            touch();
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
    }
    if (ImGui::Button("Add Slot")) {
        piece.scenes.push_back(seq::SceneSlot{.id = fmt::format("scene{}", piece.scenes.size() + 1)});
        touch();
    }
}

// A camera behaviour's controls, and **only the ones the chosen behaviour reads**.
//
// The mandate is explicit about this and it is right: a chase does not have an orbit radius, and
// showing one invites somebody to set it and wonder why nothing moved. So the shared controls are
// drawn once and the rest is a switch.
void SequencePanel::drawBehaviorInspector(app::Engine& engine, seq::Shot& shot) {
    seq::Sequence& piece = engine.sequence();
    seq::CameraBehavior& b = shot.camera.behavior;

    // Which behaviour. Separate from the preset buttons, because the preset is a stamp and this is
    // the shot's own state -- changing it here keeps the offsets you have tuned.
    {
        int kind = static_cast<int>(b.kind);
        const char* kinds[] = {"chase", "orbit", "pov"};
        if (ImGui::Combo("behavior", &kind, kinds, IM_ARRAYSIZE(kinds))) {
            b.kind = static_cast<seq::CameraBehaviorKind>(kind);
            touch();
        }
    }

    // The performer. The list is the piece's cast for the same reason `look at`'s is: a behaviour is
    // resolved at bake against `Actor::positionAt`, so it can only follow something whose position
    // is a function of time.
    {
        std::vector<const char*> names{"(none)"};
        int current = 0;
        for (std::size_t i = 0; i < piece.actors.size(); ++i) {
            names.push_back(piece.actors[i].id.c_str());
            if (piece.actors[i].id == b.actor) {
                current = static_cast<int>(i) + 1;
            }
        }
        if (ImGui::Combo("performer", &current, names.data(), static_cast<int>(names.size()))) {
            b.actor = current == 0 ? std::string{}
                                   : piece.actors[static_cast<std::size_t>(current - 1)].id;
            touch();
        }
        if (b.actor.empty()) {
            ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.45f, 1.0f),
                               "a %s camera needs a performer to be about",
                               seq::cameraBehaviorName(b.kind));
        }
    }

    switch (b.kind) {
    case seq::CameraBehaviorKind::Chase:
        // Spelled as the three words an operator would use, not as x/y/z: "four behind, two above"
        // is the instruction, and the axis convention is an implementation detail of it.
        if (ImGui::DragFloat("behind", &shot.camera.behavior.offset.z, 0.1f, -200.0f, 200.0f,
                             "%.2f m")) {
            touch();
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Negative is behind the performer, positive is in front of them.");
        }
        if (ImGui::DragFloat("above", &b.offset.y, 0.1f, -200.0f, 200.0f, "%.2f m")) {
            touch();
        }
        if (ImGui::DragFloat("lateral", &b.offset.x, 0.1f, -200.0f, 200.0f, "%.2f m")) {
            touch();
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Positive is the performer's right.");
        }
        if (ImGui::Checkbox("offset turns with the performer", &b.actorSpace)) {
            touch();
        }
        if (ImGui::IsItemHovered()) {
            tooltip("On: \"behind\" stays behind through a turn.\n"
                              "Off: the offset is world axes, so the camera holds a compass bearing\n"
                              "while the performer turns under it.");
        }
        {
            auto lag = static_cast<float>(b.lagSeconds);
            if (ImGui::DragFloat("lag", &lag, 0.01f, 0.0f, 5.0f, "%.2f s")) {
                b.lagSeconds = static_cast<double>(std::max(0.0f, lag));
                touch();
            }
            if (ImGui::IsItemHovered()) {
                tooltip("Stand where the performer WAS, this long ago.\n"
                        "A time lag, not a spring, so scrubbing to a frame and playing to it give the same camera. It "
                        "trails and catches up; it does not overshoot.");
            }
        }
        break;
    case seq::CameraBehaviorKind::Orbit:
        if (ImGui::DragFloat("radius", &b.radius, 0.1f, 0.1f, 1000.0f, "%.2f m")) {
            touch();
        }
        if (ImGui::DragFloat("height", &b.height, 0.1f, -200.0f, 200.0f, "%.2f m")) {
            touch();
        }
        if (ImGui::DragFloat("from angle", &b.startDegrees, 1.0f, -1440.0f, 1440.0f, "%.0f deg")) {
            touch();
        }
        if (ImGui::DragFloat("to angle", &b.endDegrees, 1.0f, -1440.0f, 1440.0f, "%.0f deg")) {
            touch();
        }
        if (ImGui::IsItemHovered()) {
            tooltip("The arc travelled over the shot. A full circle is 360 degrees\n"
                              "further than the start; the direction is the sign.\n"
                              "Evaluated from shot time, so the same frame is the same pose.");
        }
        if (ImGui::Checkbox("ease the arc", &b.easeInOut)) {
            touch();
        }
        break;
    case seq::CameraBehaviorKind::Pov:
        if (ImGui::DragFloat("eye height", &b.eyeOffset.y, 0.05f, -10.0f, 20.0f, "%.2f m")) {
            touch();
        }
        if (ImGui::DragFloat("forward", &b.eyeOffset.z, 0.05f, -10.0f, 10.0f, "%.2f m")) {
            touch();
        }
        if (ImGui::DragFloat("lateral ", &b.eyeOffset.x, 0.05f, -10.0f, 10.0f, "%.2f m")) {
            touch();
        }
        break;
    }

    // ---- aim: shared, because where a camera looks is a separate decision from where it is -------
    {
        int aim = static_cast<int>(b.aim);
        const char* aims[] = {"the performer", "where they are going", "a fixed point"};
        if (ImGui::Combo("aim at", &aim, aims, IM_ARRAYSIZE(aims))) {
            b.aim = static_cast<seq::CameraAim>(aim);
            touch();
        }
        if (b.aim == seq::CameraAim::Custom) {
            if (ImGui::DragFloat3("point", &b.aimPoint.x, 0.1f)) {
                touch();
            }
        } else if (ImGui::DragFloat3("aim offset", &b.aimOffset.x, 0.05f)) {
            touch();
        }
        auto ahead = static_cast<float>(b.lookAheadSeconds);
        if (ImGui::DragFloat("look ahead", &ahead, 0.01f, 0.0f, 5.0f, "%.2f s")) {
            b.lookAheadSeconds = static_cast<double>(std::max(0.0f, ahead));
            touch();
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Aim at where the performer will be, this far ahead.\n"
                              "Leads them into a turn instead of following them round it.");
        }
    }

    if (ImGui::DragFloat("clearance", &b.clearance, 0.05f, 0.0f, 50.0f, "%.2f m")) {
        touch();
    }
    if (ImGui::IsItemHovered()) {
        tooltip("Keep the camera at least this far above the ground.\n"
                "0 leaves it alone. Applied when the sequence is baked, so a chase that would cross a hill is lifted "
                "over it. Ground only, not trunks or rocks.");
    }
    if (ImGui::DragInt("samples", &shot.camera.samples, 1.0f, 2, 256)) {
        touch();
    }
    if (ImGui::IsItemHovered()) {
        tooltip("How many camera keys this shot bakes. A behaviour follows something that\n"
                          "moves, so it wants more than a move does.");
    }
}

void SequencePanel::drawShotInspector(app::Engine& engine, seq::Shot& shot) {
    seq::Sequence& piece = engine.sequence();
    ImGui::SeparatorText("Transitions");
    const char* transitions[] = {"cut", "fade in", "fade out"};
    int in = static_cast<int>(shot.in.kind);
    ImGui::SetNextItemWidth(100);
    if (ImGui::Combo("in", &in, transitions, IM_ARRAYSIZE(transitions))) {
        shot.in.kind = static_cast<seq::TransitionKind>(in);
        touch();
    }
    if (shot.in.kind != seq::TransitionKind::Cut) {
        ImGui::SameLine();
        auto seconds = static_cast<float>(shot.in.seconds);
        ImGui::SetNextItemWidth(90);
        if (ImGui::DragFloat("##inlen", &seconds, 0.02f, 0.0f, 10.0f, "%.2f s")) {
            shot.in.seconds = static_cast<double>(seconds);
            touch();
        }
    }
    int out = static_cast<int>(shot.out.kind);
    ImGui::SetNextItemWidth(100);
    if (ImGui::Combo("out", &out, transitions, IM_ARRAYSIZE(transitions))) {
        shot.out.kind = static_cast<seq::TransitionKind>(out);
        touch();
    }
    if (shot.out.kind != seq::TransitionKind::Cut) {
        ImGui::SameLine();
        auto seconds = static_cast<float>(shot.out.seconds);
        ImGui::SetNextItemWidth(90);
        if (ImGui::DragFloat("##outlen", &seconds, 0.02f, 0.0f, 10.0f, "%.2f s")) {
            shot.out.seconds = static_cast<double>(seconds);
            touch();
        }
    }

    ImGui::SeparatorText("Shot");
    char name[96];
    std::strncpy(name, shot.name.c_str(), sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    if (ImGui::InputText("name", name, sizeof(name))) {
        shot.name = name;
        touch();
    }

    auto start = static_cast<float>(shot.startSeconds);
    auto length = static_cast<float>(shot.durationSeconds);
    if (ImGui::DragFloat("start", &start, 0.05f, 0.0f, 100000.0f, "%.2f s")) {
        shot.startSeconds = snap(engine, static_cast<double>(start));
        touch();
    }
    if (ImGui::DragFloat("duration", &length, 0.05f, 0.25f, 100000.0f, "%.2f s")) {
        shot.durationSeconds = std::max(0.25, static_cast<double>(length));
        touch();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("-> %s", clock(shot.endSeconds()).c_str());

    // Scene slot.
    {
        std::vector<const char*> names{"(inherit)"};
        int current = 0;
        for (std::size_t i = 0; i < piece.scenes.size(); ++i) {
            names.push_back(piece.scenes[i].id.c_str());
            if (piece.scenes[i].id == shot.scene) {
                current = static_cast<int>(i) + 1;
            }
        }
        if (ImGui::Combo("scene", &current, names.data(), static_cast<int>(names.size()))) {
            shot.scene = current == 0 ? std::string{} : piece.scenes[static_cast<std::size_t>(current - 1)].id;
            touch();
        }
    }

    // Camera.
    ImGui::SeparatorText("Camera");
    int kind = static_cast<int>(shot.camera.kind);
    const char* kinds[] = {"inherit", "move", "keys", "behavior"};
    if (ImGui::Combo("kind", &kind, kinds, IM_ARRAYSIZE(kinds))) {
        shot.camera.kind = static_cast<seq::CameraKind>(kind);
        touch();
    }
    if (shot.camera.kind == seq::CameraKind::Move) {
        ImGui::TextDisabled("preset");
        for (const seq::CameraPreset preset : seq::allCameraPresets()) {
            ImGui::SameLine();
            if (ImGui::SmallButton(seq::cameraPresetName(preset))) {
                app::FocalTarget subject;
                subject.radius = std::max(shot.camera.move.subject.radius, 1.0f);
                subject.position = shot.camera.move.subject.position;
                subject.name = shot.camera.move.subject.name;
                if (const seq::Actor* actor = piece.actorNamed(shot.camera.lookAtActor)) {
                    subject.position = actor->positionAt(shot.startSeconds);
                    subject.name = actor->id;
                }
                const std::string keepLookAt = shot.camera.lookAtActor;
                shot.camera = seq::cameraFromPreset(preset, subject);
                shot.camera.lookAtActor = keepLookAt;
                // A behaviour needs a performer, and the shot usually already names one. Carrying
                // it over is the difference between a preset that works on the click and one that
                // lands refusing to validate until you notice a second empty field.
                if (shot.camera.kind == seq::CameraKind::Behavior &&
                    shot.camera.behavior.actor.empty()) {
                    shot.camera.behavior.actor =
                        !keepLookAt.empty() ? keepLookAt
                                            : (piece.actors.empty() ? std::string{}
                                                                    : piece.actors.front().id);
                }
                touch();
            }
        }
        ImGui::Spacing();
        if (ImGui::DragFloat3("subject", &shot.camera.move.subject.position.x, 0.1f)) {
            touch();
        }
        if (ImGui::DragFloat("radius", &shot.camera.move.subject.radius, 0.1f, 0.1f, 10000.0f)) {
            touch();
        }
        if (ImGui::DragFloat("focal mm", &shot.camera.move.composition.focalLength, 0.5f, 8.0f, 400.0f)) {
            touch();
        }
        if (ImGui::DragFloat("from", &shot.camera.move.startDistance, 0.1f, 0.1f, 100000.0f)) {
            touch();
        }
        if (ImGui::DragFloat("to", &shot.camera.move.endDistance, 0.1f, 0.1f, 100000.0f)) {
            touch();
        }
        // How far the camera swings around the subject across the shot, in degrees.
        //
        // The azimuth *pair* is what the shot actually stores and what `cameraAt` reads; a start and
        // an end angle in radians are not two numbers anybody wants to type. So the control is the
        // difference, in degrees, and the start angle stays wherever the preset put it -- which
        // keeps "where the camera stands" and "how far it travels" as separate decisions.
        //
        // Zero means a held viewpoint. Follow ships at zero for that reason; Wide, Close, Tracking
        // and Reveal ship with their own drift because the movement is the shot.
        {
            float drift = glm::degrees(shot.camera.move.endAzimuth - shot.camera.move.startAzimuth);
            if (ImGui::DragFloat("drift", &drift, 0.25f, -360.0f, 360.0f, "%.1f deg")) {
                shot.camera.move.endAzimuth =
                    shot.camera.move.startAzimuth + glm::radians(drift);
                touch();
            }
            if (ImGui::IsItemHovered()) {
                tooltip(
                    "How far the camera swings around the subject over the shot.\n"
                    "0 holds the viewpoint still; the aim can still follow a performer.\n"
                    "The eye moves at a constant distance and height.");
            }
        }
        if (ImGui::DragInt("samples", &shot.camera.samples, 1.0f, 2, 256)) {
            touch();
        }
    } else if (shot.camera.kind == seq::CameraKind::Behavior) {
        drawBehaviorInspector(engine, shot);
    } else if (shot.camera.kind == seq::CameraKind::Keys) {
        for (std::size_t i = 0; i < shot.camera.keys.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            seq::CameraKey& key = shot.camera.keys[i];
            auto t = static_cast<float>(key.timeSeconds);
            ImGui::SetNextItemWidth(70);
            if (ImGui::DragFloat("t", &t, 0.02f, 0.0f, static_cast<float>(shot.durationSeconds))) {
                key.timeSeconds = static_cast<double>(t);
                touch();
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(180);
            if (ImGui::DragFloat3("pos", &key.position.x, 0.1f)) {
                touch();
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(180);
            if (ImGui::DragFloat3("aim", &key.target.x, 0.1f)) {
                touch();
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) {
                shot.camera.keys.erase(shot.camera.keys.begin() + static_cast<std::ptrdiff_t>(i));
                touch();
                ImGui::PopID();
                break;
            }
            ImGui::PopID();
        }
        if (ImGui::Button("Key from viewport")) {
            // The one gesture that makes hand-authored camera work bearable: fly there, press this.
            seq::CameraKey key;
            key.timeSeconds = std::clamp(engine.timelineClock().seconds - shot.startSeconds, 0.0,
                                         shot.durationSeconds);
            key.position = engine.scene().camera.position;
            key.target = engine.scene().camera.target;
            shot.camera.keys.push_back(key);
            std::stable_sort(shot.camera.keys.begin(), shot.camera.keys.end(),
                             [](const seq::CameraKey& a, const seq::CameraKey& b) {
                                 return a.timeSeconds < b.timeSeconds;
                             });
            touch();
        }
    }

    if (shot.camera.kind != seq::CameraKind::Inherit) {
        std::vector<const char*> actors{"(none)"};
        int current = 0;
        for (std::size_t i = 0; i < piece.actors.size(); ++i) {
            actors.push_back(piece.actors[i].id.c_str());
            if (piece.actors[i].id == shot.camera.lookAtActor) {
                current = static_cast<int>(i) + 1;
            }
        }
        if (ImGui::Combo("look at", &current, actors.data(), static_cast<int>(actors.size()))) {
            shot.camera.lookAtActor =
                current == 0 ? std::string{} : piece.actors[static_cast<std::size_t>(current - 1)].id;
            touch();
        }
        if (!shot.camera.lookAtActor.empty()) {
            if (ImGui::DragFloat("eye height", &shot.camera.lookAtHeight, 0.05f, 0.0f, 100.0f)) {
                touch();
            }
            if (ImGui::SliderFloat("weight", &shot.camera.lookAtWeight, 0.0f, 1.0f)) {
                touch();
            }
        }
    }

    if (ImGui::Button("Delete shot")) {
        piece.shots.erase(piece.shots.begin() + selected_);
        selection_ = Selection::None;
        selected_ = -1;
        touch();
    }
}

void SequencePanel::drawActorInspector(app::Engine& engine, seq::Actor& actor) {
    seq::Sequence& piece = engine.sequence();
    ImGui::SeparatorText("Actor");
    char node[96];
    std::strncpy(node, actor.node.c_str(), sizeof(node) - 1);
    node[sizeof(node) - 1] = '\0';
    if (ImGui::InputText("node", node, sizeof(node))) {
        actor.node = node;
        touch();
    }
    scene::Composition* composition = engine.composition();
    const scene::CompositionNode* driven =
        composition != nullptr ? composition->findNode(actor.nodeName()) : nullptr;
    if (driven == nullptr) {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), "no node called '%s' in this scene",
                           actor.nodeName().c_str());
    }

    ImGui::TextDisabled("Position keys");
    for (std::size_t i = 0; i < actor.keys.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        seq::ActorKey& key = actor.keys[i];
        auto t = static_cast<float>(key.timeSeconds);
        ImGui::SetNextItemWidth(70);
        if (ImGui::DragFloat("t", &t, 0.05f, 0.0f, 100000.0f)) {
            key.timeSeconds = static_cast<double>(t);
            touch();
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(200);
        if (ImGui::DragFloat3("at", &key.position.x, 0.1f)) {
            touch();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("x")) {
            actor.keys.erase(actor.keys.begin() + static_cast<std::ptrdiff_t>(i));
            touch();
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
    }
    if (ImGui::Button("Key here")) {
        seq::ActorKey key;
        key.timeSeconds = engine.timelineClock().seconds;
        key.position = driven != nullptr ? driven->transform.position : glm::vec3(0.0f);
        actor.keys.push_back(key);
        std::stable_sort(actor.keys.begin(), actor.keys.end(),
                         [](const seq::ActorKey& a, const seq::ActorKey& b) {
                             return a.timeSeconds < b.timeSeconds;
                         });
        touch();
    }

    ImGui::TextDisabled("Animation cues");
    // The clip names the node's rig actually has, so a typo is impossible rather than merely
    // warned about.
    std::vector<std::string> states;
    if (driven != nullptr) {
        for (const scene::RigId id : driven->rigs) {
            if (id < engine.scene().rigs.size()) {
                for (const scene::AnimationState& state : engine.scene().rigs[id].player.states()) {
                    if (std::find(states.begin(), states.end(), state.name) == states.end()) {
                        states.push_back(state.name);
                    }
                }
            }
        }
    }
    for (std::size_t i = 0; i < actor.clips.size(); ++i) {
        ImGui::PushID(static_cast<int>(i + 1000));
        seq::ClipCue& cue = actor.clips[i];
        auto t = static_cast<float>(cue.timeSeconds);
        ImGui::SetNextItemWidth(70);
        if (ImGui::DragFloat("t", &t, 0.05f, 0.0f, 100000.0f)) {
            cue.timeSeconds = snap(engine, static_cast<double>(t));
            touch();
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(120);
        if (states.empty()) {
            char clipName[64];
            std::strncpy(clipName, cue.clip.c_str(), sizeof(clipName) - 1);
            clipName[sizeof(clipName) - 1] = '\0';
            if (ImGui::InputText("clip", clipName, sizeof(clipName))) {
                cue.clip = clipName;
                touch();
            }
        } else {
            std::vector<const char*> names;
            int current = 0;
            for (std::size_t s = 0; s < states.size(); ++s) {
                names.push_back(states[s].c_str());
                if (states[s] == cue.clip) {
                    current = static_cast<int>(s);
                }
            }
            if (ImGui::Combo("clip", &current, names.data(), static_cast<int>(names.size()))) {
                cue.clip = states[static_cast<std::size_t>(current)];
                touch();
            }
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        if (ImGui::DragFloat("rate", &cue.speed, 0.01f, 0.05f, 4.0f)) {
            touch();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("x")) {
            actor.clips.erase(actor.clips.begin() + static_cast<std::ptrdiff_t>(i));
            touch();
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
    }
    if (ImGui::Button("Delete actor")) {
        piece.actors.erase(piece.actors.begin() + selected_);
        selection_ = Selection::None;
        selected_ = -1;
        touch();
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Cue here")) {
        seq::ClipCue cue;
        cue.timeSeconds = snap(engine, engine.timelineClock().seconds);
        cue.clip = states.empty() ? std::string("Idle") : states.front();
        actor.clips.push_back(cue);
        std::stable_sort(actor.clips.begin(), actor.clips.end(),
                         [](const seq::ClipCue& a, const seq::ClipCue& b) {
                             return a.timeSeconds < b.timeSeconds;
                         });
        touch();
    }
}

void SequencePanel::drawOverlayInspector(app::Engine& engine, seq::OverlayCue& cue) {
    seq::Sequence& piece = engine.sequence();
    ImGui::SeparatorText(cue.kind == seq::OverlayKind::Shape ? "Graphic" : "Lyric");
    std::strncpy(textBuffer_, cue.content.c_str(), sizeof(textBuffer_) - 1);
    textBuffer_[sizeof(textBuffer_) - 1] = '\0';
    if (ImGui::InputTextMultiline("##text", textBuffer_, sizeof(textBuffer_),
                                  ImVec2(-1, ImGui::GetTextLineHeight() * 3.0f))) {
        cue.content = textBuffer_;
        touch();
    }
    auto start = static_cast<float>(cue.startSeconds);
    auto end = static_cast<float>(cue.endSeconds);
    if (ImGui::DragFloat("start", &start, 0.02f, 0.0f, 100000.0f, "%.2f s")) {
        cue.startSeconds = snap(engine, static_cast<double>(start));
        touch();
    }
    if (ImGui::DragFloat("end", &end, 0.02f, 0.0f, 100000.0f, "%.2f s")) {
        cue.endSeconds = std::max(cue.startSeconds + 0.1, snap(engine, static_cast<double>(end)));
        touch();
    }
    if (cue.kind == seq::OverlayKind::Text) {
        std::vector<const char*> styles;
        int current = 0;
        const auto names = seq::overlayStyleNames();
        for (std::size_t i = 0; i < names.size(); ++i) {
            styles.push_back(names[i].data());
            if (names[i] == cue.style) {
                current = static_cast<int>(i);
            }
        }
        if (ImGui::Combo("style", &current, styles.data(), static_cast<int>(styles.size()))) {
            cue.style = names[static_cast<std::size_t>(current)];
            touch();
        }
    }
    if (ImGui::DragFloat2("anchor", &cue.anchor.x, 0.005f, -1.0f, 2.0f)) {
        touch();
    }
    if (ImGui::DragFloat("size", &cue.size, 0.01f, 0.05f, 10.0f)) {
        touch();
    }
    if (ImGui::ColorEdit4("colour", &cue.color.r)) {
        touch();
    }
    int preset = static_cast<int>(cue.preset);
    const char* presets[] = {"none", "fade in", "fade out", "fade in/out", "scale pop", "slide up",
                             "slide down"};
    if (ImGui::Combo("preset", &preset, presets, IM_ARRAYSIZE(presets))) {
        cue.preset = static_cast<seq::OverlayPreset>(preset);
        touch();
    }
    if (ImGui::DragInt("order", &cue.order, 0.2f, -100, 100)) {
        touch();
    }
    if (ImGui::IsItemHovered()) {
        tooltip("Lower draws first, under everything above it.");
    }
    if (ImGui::Button("Delete")) {
        piece.overlays.erase(piece.overlays.begin() + selected_);
        selection_ = Selection::None;
        selected_ = -1;
        touch();
    }
}

// ---- plumbing ----------------------------------------------------------------------------------

void SequencePanel::installIfDirty(app::Engine& engine) {
    if (!dirty_) {
        return;
    }
    dirty_ = false;
    auto report = engine.installSequence();
    if (!report) {
        status_ = report.error().message;
        return;
    }
    status_.clear();
    for (const std::string& warning : report->warnings) {
        status_ = warning; // the most recent one; the rest are in the log and in projectWarnings
    }
}

// ---- song structure (ADR-215, ADR-216) ----------------------------------------------------------

void SequencePanel::startStructureAnalysis(app::Engine& engine, bool merge) {
    if (work_ != nullptr) {
        return;
    }
    auto track = engine.trackShared();
    if (track == nullptr || track->empty()) {
        status_ = "no analyzed audio to look at";
        return;
    }
    // Claimed before the job starts, not after it finishes. Otherwise the auto-import trigger sees
    // "revision changed, no structure yet" on the very next frame and queues a second analysis of
    // the same audio.
    structureRevision_ = engine.audioRevision();
    auto work = std::make_shared<StructureWork>();
    work->track = std::move(track);
    work->revision = structureRevision_;
    work->merge = merge;
    work_ = work;
    status_.clear();

    const auto body = [work](app::JobContext& ctx) -> Result<void> {
        ctx.setStages({"beats and features", "self-similarity", "sections"});
        ctx.beginStage(0);
        ctx.setOperation("reading the song");
        // One call, and no progress fraction reported from inside it: `detectStructure` does not
        // know how far through itself it is, and a number made up here would look exactly like a
        // measured one (job_system.hpp's rule).
        ctx.beginStage(2);
        auto found = analysis::detectStructure(*work->track);
        if (!found) {
            work->error = found.error().message;
            work->finished.store(true, std::memory_order_release);
            return std::unexpected(found.error());
        }
        work->result = std::move(*found);
        work->finished.store(true, std::memory_order_release);
        return {};
    };

    if (jobs == nullptr) {
        // No job system: a headless host or a test. Inline, and stated as such rather than silently
        // skipped -- an editor never takes this path.
        struct Inline final : app::JobContext {
            void setStages(std::vector<std::string>) override {}
            void beginStage(int) override {}
            void setStageProgress(float) override {}
            void setOperation(std::string) override {}
            void log(std::string) override {}
            [[nodiscard]] bool shouldCancel() const override { return false; }
            [[nodiscard]] bool waitWhilePaused() override { return true; }
        } context;
        (void)body(context);
        // Applied here rather than left for the next frame's poll: a caller with no job system is
        // almost always a test, and "it appears one frame later" is a difference between the two
        // paths that a test would have to know about.
        pollStructureAnalysis(engine);
        return;
    }
    workJob_ = jobs->submit(app::JobRequest{.type = "analysis.structure",
                                            .name = "song structure",
                                            .body = body,
                                            .cancellable = true});
}

void SequencePanel::pollStructureAnalysis(app::Engine& engine) {
    if (work_ == nullptr || !work_->finished.load(std::memory_order_acquire)) {
        return;
    }
    const std::shared_ptr<StructureWork> work = std::exchange(work_, nullptr);
    workJob_ = 0;
    if (!work->error.empty()) {
        status_ = work->error;
        return;
    }
    if (work->revision != engine.audioRevision()) {
        // The audio changed while this was running. Its answer is about a file that is no longer
        // open, and merging it would put another song's sections on this one.
        status_ = "the audio changed while the song was being analyzed; nothing applied";
        return;
    }
    seq::Sequence& piece = engine.sequence();
    // Two layers, updated from the same detection under two policies (ADR-247). `structure` is the
    // analyzer's report and follows ADR-215's per-section rule; `sectionTimeline` is the film and
    // follows ADR-247's per-field one, so a passage somebody retyped keeps its type *and* gets the
    // better boundaries. Neither is derived from the other after this point.
    //
    // The status line reports the *analysis* layer only, because the section lane below it edits
    // that layer and nothing in the UI can yet author the film. Once the lane moves onto the
    // authored model, this is where `song::ReanalysisReport::summary()` belongs -- it is the one
    // that will have something to say about kept work.
    const song::ReanalysisPolicy policy =
        work->merge ? song::ReanalysisPolicy::Merge : song::ReanalysisPolicy::Replace;
    song::applyAnalysis(piece.sectionTimeline, work->result, piece.shotLanguage, policy);
    if (work->merge) {
        const seq::ReanalysisReport report = seq::reanalyze(piece.structure, work->result);
        status_ = report.summary();
    } else {
        piece.structure = std::move(work->result);
        status_ = fmt::format("{} section(s) found", piece.structure.sections.size());
    }
    piece.refreshSectionMarkers();
    if (engine.track() != nullptr) {
        piece.setBeatMarkers(engine.beatGrid().beats.beatTimes); // ADR-1581: the beat clock's grid
    }
    // ADR-216: the generated Director events, if this project has a table and the box was ticked.
    //
    // After the markers are refreshed, because a generated event's trigger is a section NAME and the
    // markers are what carry those names -- generating before them would produce events keyed to the
    // previous analysis's sections.
    if (generateOnImport_ && !piece.sectionPerformance.empty()) {
        seq::GenerationOptions options;
        options.table = seq::tableFrom(piece.sectionPerformance);
        const seq::GeneratedDirection generated = seq::generatePerformanceEvents(piece.structure, options);
        // Replace what a previous generation left rather than accumulating: pressing Analyze twice
        // must not leave two events per section, and these are identified by their `director.` id
        // prefix precisely so a regeneration can find its own work.
        std::erase_if(piece.events, [&](const seq::SequenceEvent& e) {
            return e.id.rfind(options.idPrefix + ".", 0) == 0;
        });
        piece.events.insert(piece.events.end(), generated.events.begin(), generated.events.end());
        std::string note = fmt::format("{}, {} director event(s)", status_, generated.events.size());
        if (!generated.warnings.empty()) {
            // The declines, said out loud. "The table had no answer for bridge" is the single most
            // useful thing this can report while a table is being filled in, and an event count
            // alone cannot say it.
            note += " (" + generated.warnings.front();
            if (generated.warnings.size() > 1) {
                note += fmt::format(" and {} more", generated.warnings.size() - 1);
            }
            note += ")";
        }
        status_ = std::move(note);
    }
    touch();
}

double SequencePanel::snapSection(const app::Engine& engine, double seconds) const {
    if (sectionSnap_ == 0) {
        return seconds;
    }
    const std::vector<double>& beats = engine.beatGrid().beats.beatTimes; // ADR-1581
    if (beats.empty()) {
        return seconds;
    }
    if (sectionSnap_ == 1) {
        return seq::snapTime(seconds, seq::SnapMode::Beats, beats);
    }
    // Bars: the engine's meter (ADR-896), the one every bar in the engine is counted by -- so a
    // section boundary snapped to "a bar" lands on the downbeat `music.downbeat` fires on, not on
    // every fourth beat from whichever beat the tracker happened to find first. The returned value
    // is still a beat's own time.
    const std::vector<double> bars = engine.meter().barTimes(beats);
    return seq::snapTime(seconds, seq::SnapMode::Beats, bars);
}

double SequencePanel::snap(const app::Engine& engine, double seconds) const {
    const auto mode = static_cast<seq::SnapMode>(std::clamp(snapMode_, 0, 3));
    switch (mode) {
    case seq::SnapMode::Off:
        return seconds;
    case seq::SnapMode::Frames:
        return seq::snapTime(seconds, mode, {}, std::max(1.0, engine.renderSettings().fps));
    case seq::SnapMode::Beats: {
        return seq::snapTime(seconds, mode, engine.beatGrid().beats.beatTimes); // ADR-1581
    }
    case seq::SnapMode::Markers: {
        std::vector<double> points;
        for (const seq::Marker& marker : engine.sequence().markers) {
            if (marker.kind != seq::MarkerKind::Beat) {
                points.push_back(marker.timeSeconds);
            }
        }
        std::sort(points.begin(), points.end());
        return seq::snapTime(seconds, mode, points);
    }
    }
    return seconds;
}

const std::vector<double>& SequencePanel::beats(const app::Engine& engine) {
    // ADR-1581: the beat clock's grid (the mix's, or the beat feed's stem's), which changes with either.
    if (beatRevision_ != engine.feedsRevision()) {
        beatCache_ = engine.beatGrid().beats.beatTimes;
        beatRevision_ = engine.feedsRevision();
    }
    return beatCache_;
}

void SequencePanel::drawAudioClips(app::Engine& engine) {
    const std::vector<audio::AudioClip>& clips = engine.audioClips();
    ImGui::TextDisabled("%zu clip(s)", clips.size());
    if (const audio::MixReport& mix = engine.audioMix(); mix.clipsMixed > 1) {
        ImGui::SameLine();
        ImGui::TextDisabled("mixed to %.1f s at %u Hz in %.0f ms", mix.durationSeconds, mix.sampleRate,
                            mix.millis);
    }

    // Embedded Tempo diagnostics (ADR-394). The transport bar shows the tempo and a one-word
    // origin; the format and field belong here, with the rest of what the imported audio turned
    // out to be, rather than on a bar an artist reads at a glance.
    if (const audio::AudioTempo& embedded = engine.embeddedTempo(); embedded.available) {
        ImGui::TextDisabled("BPM %.2f / Source: %s / Format: %s / Field: %s", embedded.bpm,
                            std::string(audio::tempoProvenanceName(embedded.source)).c_str(),
                            embedded.metadataFormat.c_str(), embedded.metadataKey.c_str());
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Read from the file's own metadata at import, not estimated from the audio or guessed from the "
                "filename.\n\nIt gives seconds per beat (%.4f s). Beat phase, downbeat, bars, time signature, swing "
                "and tempo changes come from analysis.\n\n%s",
                embedded.secondsPerBeat(),
                embedded.integerSemantics
                    ? "This format stores BPM as an integer; a fractional value written into it is kept as written."
                    : "This format stores BPM as free text, so a fractional value is native to it.");
        }
    } else if (!engine.audioClips().empty()) {
        // Said, rather than left blank: "no tempo in the file" and "we did not look" are different
        // facts, and only one of them is true.
        ImGui::TextDisabled("No embedded tempo in the imported audio.");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("The container carries no BPM field. WAV, AIFF, FLAC and MP3 are read for one; MP4/M4A "
                              "and Ogg/Opus cannot be decoded.");
        }
    }
    ImGui::Separator();

    ImGui::SetNextItemWidth(-90.0f);
    ImGui::InputTextWithHint("##clippath", "path to an audio file", audioPath_, sizeof(audioPath_));
    ImGui::SameLine();
    ImGui::BeginDisabled(audioPath_[0] == '\0');
    if (ImGui::Button("Add", ImVec2(-1.0f, 0.0f))) {
        // At the playhead, which is where a person looking at the strip means. Appending at the end
        // would be right for a first clip and wrong for every one after it.
        std::vector<audio::AudioClip> next = clips;
        next.push_back(audio::AudioClip{.file = audioPath_, .startSeconds = engine.positionSeconds()});
        if (auto r = engine.setAudioClips(std::move(next)); !r) {
            status_ = r.error().message;
        } else {
            audioSelected_ = static_cast<int>(engine.audioClips().size()) - 1;
            audioPath_[0] = '\0';
        }
    }
    ImGui::EndDisabled();

    if (clips.empty()) {
        ImGui::TextWrapped("A project can be made of several files: a song and a spoken outro, two "
                           "cues with a gap. They are mixed into one piece; drag them on the strip to "
                           "move or trim them. Stems to analyse without playing go under Stems, below.");
        return;
    }

    // Edited through a copy and applied once, so one field change is one re-mix rather than one per
    // keystroke of a drag.
    std::vector<audio::AudioClip> next = clips;
    bool changed = false;
    for (std::size_t i = 0; i < next.size(); ++i) {
        audio::AudioClip& clip = next[i];
        ImGui::PushID(static_cast<int>(i));
        const bool chosen = audioSelected_ == static_cast<int>(i);
        const std::string label = (clip.name.empty() ? clip.file.filename().string() : clip.name) +
                                  (engine.clipSource(clip.file) == nullptr ? "  (missing)" : "");
        if (ImGui::Selectable(label.c_str(), chosen)) {
            audioSelected_ = static_cast<int>(i);
        }
        if (chosen) {
            ImGui::Indent();
            changed |= ImGui::Checkbox("Play", &clip.enabled);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(70.0f);
            auto gain = clip.gain;
            if (ImGui::DragFloat("gain", &gain, 0.01f, 0.0f, 4.0f, "%.2f")) {
                clip.gain = gain;
                changed = true;
            }
            auto seconds = [&](const char* name, double& value, double low, const char* tip) {
                auto v = static_cast<float>(value);
                ImGui::SetNextItemWidth(80.0f);
                if (ImGui::DragFloat(name, &v, 0.02f, static_cast<float>(low), 1e5f, "%.2f s")) {
                    value = std::max(low, static_cast<double>(v));
                    changed = true;
                }
                if (ImGui::IsItemHovered()) {
                    tooltip("%s", tip);
                }
            };
            seconds("start", clip.startSeconds, 0.0, "Where it sits on the timeline.");
            ImGui::SameLine();
            seconds("in", clip.inSeconds, 0.0, "How far into the file it starts.");
            ImGui::SameLine();
            seconds("length", clip.durationSeconds, 0.0, "0 plays to the end of the file.");
            seconds("fade in", clip.fadeInSeconds, 0.0,
                    "A cut between two takes clicks without one.");
            ImGui::SameLine();
            seconds("fade out", clip.fadeOutSeconds, 0.0, "Likewise at the other edge.");
            if (ImGui::SmallButton("Remove")) {
                next.erase(next.begin() + static_cast<std::ptrdiff_t>(i));
                audioSelected_ = -1;
                changed = true;
                ImGui::Unindent();
                ImGui::PopID();
                break;
            }
            ImGui::Unindent();
        }
        ImGui::PopID();
    }
    if (changed) {
        if (auto r = engine.setAudioClips(std::move(next)); !r) {
            status_ = r.error().message;
        }
    }
}

void SequencePanel::drawStems(app::Engine& engine) {
    ImGui::Spacing();
    ImGui::SeparatorText("Stems (analysis only)");
    if (ImGui::IsItemHovered()) {
        tooltip("Files analysed beside the mix, such as a drum stem or a bass stem, and published as stem.<key>.* for "
                "routes: level, rms, peak, onset, the five bands, brightness, width and the onset's register. Stems "
                "are never played or mixed; the clips above are what you hear. Line them up with the offset.");
    }
    const auto& stems = engine.stems();
    ImGui::SetNextItemWidth(-200.0f);
    ImGui::InputTextWithHint("##stempath", "path to a stem file", stemPath_, sizeof(stemPath_));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f);
    ImGui::InputTextWithHint("##stemlabel", "label (Drums)", stemLabel_, sizeof(stemLabel_));
    ImGui::SameLine();
    ImGui::BeginDisabled(stemPath_[0] == '\0');
    if (ImGui::Button("Add stem", ImVec2(-1.0f, 0.0f))) {
        std::vector<audio::StemSource> next;
        for (const auto& s : stems) {
            next.push_back(s.source);
        }
        const std::filesystem::path file = stemPath_;
        next.push_back({.key = "", .label = stemLabel_[0] != '\0' ? std::string(stemLabel_) : file.stem().string(),
                        .file = file});
        engine.setStems(std::move(next));
        stemSelected_ = static_cast<int>(engine.stems().size()) - 1;
        stemPath_[0] = stemLabel_[0] = '\0';
    }
    ImGui::EndDisabled();
    if (stems.empty()) {
        ImGui::TextDisabled("No stems. Routes on stem.* read 0 until there are.");
        return;
    }
    // Edited through a copy and applied once: a label or offset edit re-analyses nothing.
    std::vector<audio::StemSource> next;
    for (const auto& s : stems) {
        next.push_back(s.source);
    }
    bool changed = false;
    for (std::size_t i = 0; i < stems.size(); ++i) {
        const app::Engine::StemState& stem = stems[i];
        ImGui::PushID(static_cast<int>(i) + 1000);
        bool problem = !stem.report.ok();
        bool warned = false;
        for (const auto* list : {&stem.report.diagnostics, &stem.mix}) {
            for (const auto& d : *list) {
                warned |= d.severity == audio::StemSeverity::Warning;
                problem |= d.severity == audio::StemSeverity::Error;
            }
        }
        const std::string row = stem.source.label + "   stem." + stem.source.key + ".*" +
                                (problem ? "   (not analysed)" : warned ? "   (see warnings)" : "");
        const bool chosen = stemSelected_ == static_cast<int>(i);
        if (problem || warned) {
            ImGui::PushStyleColor(ImGuiCol_Text, problem ? ImVec4(1.0f, 0.45f, 0.4f, 1.0f) : ImVec4(1.0f, 0.75f, 0.35f, 1.0f));
        }
        if (ImGui::Selectable(row.c_str(), chosen)) {
            stemSelected_ = chosen ? -1 : static_cast<int>(i);
            std::snprintf(stemEdit_, sizeof(stemEdit_), "%s", stem.source.label.c_str());
            std::snprintf(stemKeyEdit_, sizeof(stemKeyEdit_), "%s", stem.source.key.c_str());
        }
        if (problem || warned) {
            ImGui::PopStyleColor();
        }
        if (stemSelected_ == static_cast<int>(i)) {
            ImGui::Indent();
            audio::StemSource& edit = next[i];
            ImGui::TextDisabled("%s", stem.source.file.filename().string().c_str());
            if (stem.report.decoded) {
                ImGui::SameLine();
                ImGui::TextDisabled("%u Hz, %u ch, %.2f s%s%s", stem.report.sampleRate, stem.report.channels,
                                    stem.report.durationSeconds, stem.report.format.empty() ? "" : ", ",
                                    stem.report.format.c_str());
            }
            ImGui::SetNextItemWidth(140.0f);
            ImGui::InputText("label", stemEdit_, sizeof(stemEdit_));
            if (ImGui::IsItemDeactivatedAfterEdit() && stemEdit_[0] != '\0') {
                edit.label = stemEdit_;
                changed = true;
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(110.0f);
            ImGui::InputText("key", stemKeyEdit_, sizeof(stemKeyEdit_));
            if (ImGui::IsItemHovered()) {
                tooltip("The signal names: stem.<key>.level, stem.<key>.onset, ... Renaming the label keeps them; "
                        "changing the key moves every route on this stem to the new names. Lower case, digits and _ "
                        "only.");
            }
            if (ImGui::IsItemDeactivatedAfterEdit() && std::string(stemKeyEdit_) != edit.key) {
                edit.key = stemKeyEdit_;
                changed = true;
            }
            auto offset = static_cast<float>(edit.offsetSeconds);
            ImGui::SetNextItemWidth(110.0f);
            ImGui::DragFloat("offset", &offset, 0.001f, -3600.0f, 3600.0f, "%.3f s");
            if (ImGui::IsItemHovered()) {
                tooltip("Where the stem's first sample sits on the timeline. Positive: it starts later. Set it from "
                        "the session the stems were bounced from; it is not detected.");
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                edit.offsetSeconds = static_cast<double>(offset);
                changed = true;
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4.5f);
            changed |= roleCombo("role", edit.role); // ADR-1630
            if (ImGui::IsItemHovered()) {
                tooltip("What the stem is. Every role publishes the same onsets, levels and register (stem.<key>.*); "
                        "role.<role>.* follows the first stem of each role, so a scene can name the drums without "
                        "knowing the key. Not detected from the key or the audio.");
            }
            ImGui::SameLine();
            float gain = edit.gainDb;
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4.5f);
            ImGui::DragFloat("gain", &gain, 0.1f, analysis::kMinTrimDb, analysis::kMaxTrimDb, "%+.1f dB",
                             ImGuiSliderFlags_AlwaysClamp);
            if (ImGui::IsItemHovered()) {
                tooltip("Trim before analysis. Lifts a quiet stem over the gate and into the hit and beat detectors. "
                        "Levels read against the stem's own loudness, so it does not make them bigger. A change "
                        "analyses the stem again.");
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                edit.gainDb = gain;
                changed = true;
            }
            for (const auto* list : {&stem.report.diagnostics, &stem.mix}) {
                for (const auto& d : *list) {
                    const ImVec4 colour = d.severity == audio::StemSeverity::Error     ? ImVec4(1.0f, 0.45f, 0.4f, 1.0f)
                                          : d.severity == audio::StemSeverity::Warning ? ImVec4(1.0f, 0.75f, 0.35f, 1.0f)
                                                                                       : ImVec4(0.6f, 0.6f, 0.65f, 1.0f);
                    ImGui::PushStyleColor(ImGuiCol_Text, colour);
                    ImGui::TextWrapped("%s", d.message.c_str());
                    ImGui::PopStyleColor();
                }
            }
            if (ImGui::SmallButton("Remove")) {
                next.erase(next.begin() + static_cast<std::ptrdiff_t>(i));
                stemSelected_ = -1;
                changed = true;
                ImGui::Unindent();
                ImGui::PopID();
                break;
            }
            ImGui::Unindent();
        }
        ImGui::PopID();
    }
    if (changed) {
        engine.setStems(std::move(next));
    }
    drawFeedsRow(engine); // ADR-1580/1581
}

const audio::WaveformSummary& SequencePanel::waveform(const app::Engine& engine) {
    const std::shared_ptr<const audio::AudioFile> file = engine.audioFile();
    if (file == nullptr) {
        waveCache_ = {};
        waveRevision_ = 0;
        return waveCache_;
    }
    // Keyed on the engine's audio revision, so a load or a re-mix rebuilds and scrubbing does not.
    // The summary is the one expensive thing on this panel and it must happen exactly as often as
    // the audio changes -- no more, and crucially no less.
    if (waveRevision_ != engine.audioRevision()) {
        const auto started = std::chrono::steady_clock::now();
        waveCache_ = audio::summarise(*file);
        waveRevision_ = engine.audioRevision();
        // Logged because it is the one pass over the whole file this panel makes, and because a
        // line that appears once per load rather than once per frame is the cheapest possible proof
        // that the cache is a cache.
        log::info("sequence: waveform for '{}' summarised in {:.1f} ms ({} buckets over {:.1f} s)",
                  engine.audioPath().filename().string(),
                  std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(),
                  waveCache_.bucketCount(), waveCache_.durationSeconds);
    }
    return waveCache_;
}

void SequencePanel::importLyrics(app::Engine& engine, const std::filesystem::path& path) {
    auto lines = seq::loadLyrics(path);
    if (!lines) {
        status_ = lines.error().message;
        return;
    }
    seq::LyricImport options;
    options.idPrefix = "lyric";
    auto cues = seq::lyricCues(*lines, options);
    seq::Sequence& piece = engine.sequence();
    // Replace a previous import rather than doubling it: an import is idempotent, because the
    // second thing anyone does after importing lyrics is import them again with a better offset.
    std::erase_if(piece.overlays, [&](const seq::OverlayCue& cue) {
        return cue.id.rfind(options.idPrefix, 0) == 0;
    });
    for (seq::OverlayCue& cue : cues) {
        piece.overlays.push_back(std::move(cue));
    }
    status_ = fmt::format("{} lyric line(s) from {}", lines->size(), path.filename().string());
    lyricPath_ = path.string();
    touch();
}

// ---- the track groups (ADR-2900) ------------------------------------------------------------------
//
// The rows are cached and rebuilt when the sequence, the groups or the folds change. Every organisation edit computes
// the new `timelineGroups` block with the pure operations in `seq/timeline_groups.hpp` and writes it whole: through the
// person's Session as one `document.patch` (one history entry, undone by putting the old block back; nothing is
// re-baked), or, with no Session, by the same capture the Session's edits are recorded with.

std::vector<std::string> SequencePanel::actorIds(const app::Engine& engine) const {
    std::vector<std::string> ids;
    ids.reserve(engine.sequence().actors.size());
    for (const seq::Actor& a : engine.sequence().actors) {
        ids.push_back(a.id);
    }
    return ids;
}

void SequencePanel::refreshRows(const app::Engine& engine) {
    const auto& actors = engine.sequence().actors;
    TrackRows::Key key{engine.sequenceRevision(), engine.timelineGroupsRevision(), engine.timelineCollapsedRevision(), actors.size(),
                       actors.empty() ? std::string{} : actors.front().id,
                       actors.empty() ? std::string{} : actors.back().id};
    // ADR-3000: a filter shows the tracks it keeps and the groups above them. What it keeps is measured every frame
    // (the playhead and the view move), but the rows are rebuilt only when that changes.
    if (!filter_.empty()) {
        const double end = engine.sequence().duration();
        const seq::TimelineItemsView itemsView = items_.view();
        index_.refresh(seq::TrackIndex::Key{engine.sequenceRevision(), engine.timelineGroupsRevision(),
                                            engine.revisions().project, actors.size(), key.firstActor, key.lastActor, end},
                       actors, engine.timelineGroups(), engine.timeline().tracks(), &itemsView);
        std::vector<std::string> selected;
        if (filter_.selectedOnly) {
            for (const seq::GroupMember& m : pickedMembers(engine)) {
                if (m.isTrack()) {
                    selected.push_back(m.id);
                }
            }
        }
        seq::FilterContext context{engine.transport().positionSeconds(), view_, view_ + lastSpan_, selected};
        std::vector<char> keep = index_.match(filter_, context);
        if (keep != filterKeep_ || !filtering_) {
            filterKeep_ = std::move(keep);
            filtering_ = true;
            ++filterRevision_;
        }
    } else if (filtering_) {
        filtering_ = false;
        filterKeep_.clear();
        ++filterRevision_;
    }
    key.filter = filterRevision_;
    key.view = engine.timelineViewRevision();
    key.items = itemsRevision_;
    if (rows_.current(key)) {
        return;
    }
    const std::vector<std::string> ids = actorIds(engine);
    // ADR-3012: the flat view draws the tracks in sequence order, as if there were no groups (none is changed).
    static const seq::TimelineGroups kNoGroups;
    const bool flat = engine.timelineView().flat;
    const seq::TimelineGroups& groups = flat ? kNoGroups : engine.timelineGroups();
    if (filtering_) {
        rows_.assign(key, seq::filteredGroupRows(groups, trackIds(ids), filterKeep_), ids.size());
        filterShown_ = 0;
        for (const char k : filterKeep_) {
            filterShown_ += k != 0 ? 1 : 0;
        }
        return;
    }
    rows_.refresh(key, groups, trackIds(ids), engine.timelineCollapsed(), engine.timelineView().open);
}

void SequencePanel::refreshItems(app::Engine& engine) {
    // ADR-3050: re-read on an authored edit (the parameter timeline and the routes have no revisions of their own) or
    // when a count moves (a load, a graph rebuild); the rows are rebuilt only when what they show changed.
    const std::uint64_t project = engine.revisions().project;
    const std::size_t params = engine.timeline().tracks().size();
    const std::size_t routes = engine.modulator().routes().size();
    if (project == itemsProject_ && params == itemsParams_ && routes == itemsRoutes_) {
        return;
    }
    itemsProject_ = project;
    itemsParams_ = params;
    itemsRoutes_ = routes;
    app::TimelineItems next = app::timelineItems(engine);
    if (!(next == items_)) {
        items_ = std::move(next);
        ++itemsRevision_;
    }
}

void SequencePanel::drawTrackFilter(app::Engine& engine) {
    // ADR-3000: find tracks. View state only: nothing here is saved in the project or is an edit.
    if (engine.sequence().actors.empty() && filter_.empty()) {
        return;
    }
    ImGui::PushID("track-filter");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Find");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220.0f);
    if (std::exchange(filterReset_, false) && ImGui::GetActiveID() == ImGui::GetID("##find-tracks")) {
        // Letting go of an edited field makes Dear ImGui write its text back on the next frame (its "deactivated
        // after edit" state); that text is the one being cleared, so the write-back goes too.
        ImGui::ClearActiveID();
        ImGui::GetCurrentContext()->InputTextDeactivatedState.ID = 0;
    }
    char text[256] = {};
    const std::size_t n = std::min(filter_.text.size(), sizeof(text) - 1);
    std::copy_n(filter_.text.data(), n, text);
    if (ImGui::InputText("##find-tracks", text, sizeof(text))) {
        filter_.text = text;
    }
    const auto toggle = [](const char* label, bool& on) {
        ImGui::SameLine();
        if (on) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        }
        const bool pressed = ImGui::Button(label);
        if (on) {
            ImGui::PopStyleColor();
        }
        if (pressed) {
            on = !on;
        }
    };
    toggle("Active now", filter_.activeAtPlayhead);
    toggle("Clips in view", filter_.clipsInRange);
    toggle("Selected", filter_.selectedOnly);
    if (!filter_.empty()) {
        ImGui::SameLine();
        if (ImGui::Button("Clear")) {
            filter_ = {};
            // ADR-3012: the track picked while searching stays in sight: its groups open and it scrolls into view.
            (void)revealSelected(engine);
        }
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%zu of %zu tracks", filterShown_, engine.sequence().actors.size());
    }
    ImGui::PopID();
}

// ---- ADR-3010/3012: the layout and its navigation ----------------------------------------------------------------------

TrackDensity SequencePanel::density(const app::Engine& engine) const {
    const TrackDensity studio =
        studioDensity != nullptr ? densityFromName(*studioDensity).value_or(TrackDensity::Normal) : TrackDensity::Normal;
    return effectiveDensity(engine.timelineView().density, studio);
}

void SequencePanel::setDensity(app::Engine& engine, TrackDensity d) {
    app::Engine::TimelineView view = engine.timelineView();
    view.density = std::string(densityName(d));
    engine.setTimelineView(std::move(view));
}

void SequencePanel::setTrackDensity(app::Engine& engine, const std::string& actor, std::optional<TrackDensity> d) {
    app::Engine::TimelineView view = engine.timelineView();
    if (d) {
        view.trackDensity[actor] = std::string(densityName(*d));
    } else {
        view.trackDensity.erase(actor);
    }
    engine.setTimelineView(std::move(view));
}

void SequencePanel::setFlat(app::Engine& engine, bool flat) {
    app::Engine::TimelineView view = engine.timelineView();
    view.flat = flat;
    engine.setTimelineView(std::move(view));
    rowPicked_.clear();
}

void SequencePanel::expandAll(app::Engine& engine) { engine.setTimelineCollapsed({}); }

void SequencePanel::collapseAll(app::Engine& engine) {
    std::vector<std::string> all;
    all.reserve(engine.timelineGroups().groups.size());
    for (const auto& [id, g] : engine.timelineGroups().groups) {
        all.push_back(id);
    }
    engine.setTimelineCollapsed(std::move(all));
    // ADR-3050: the Parameters and Routes sections fold with them (Expand all leaves them as they are).
    if (!engine.timelineView().open.empty()) {
        app::Engine::TimelineView view = engine.timelineView();
        view.open.clear();
        engine.setTimelineView(std::move(view));
    }
}

namespace {

// The group a toggle acts on: a picked group header, else the group that holds the selected track.
std::string groupToToggle(const app::Engine& engine, const std::vector<seq::GroupMember>& picked,
                          SequencePanel::Selection selection, int selected) {
    for (const seq::GroupMember& m : picked) {
        if (m.isGroup() && engine.timelineGroups().find(m.id) != nullptr) {
            return m.id;
        }
    }
    int actor = selection == SequencePanel::Selection::Actor ? selected : -1;
    if (actor < 0) {
        for (const seq::GroupMember& m : picked) {
            if (m.isActor()) {
                const auto& actors = engine.sequence().actors;
                for (std::size_t i = 0; i < actors.size(); ++i) {
                    if (actors[i].id == m.id) {
                        actor = static_cast<int>(i);
                    }
                }
                break;
            }
        }
    }
    if (actor >= 0 && static_cast<std::size_t>(actor) < engine.sequence().actors.size()) {
        const auto parent = engine.timelineGroups().parentOf(
            seq::GroupMember::actor(engine.sequence().actors[static_cast<std::size_t>(actor)].id));
        if (parent && !parent->empty()) {
            return *parent;
        }
    }
    return {};
}

} // namespace

bool SequencePanel::hasGroupToToggle(const app::Engine& engine) const {
    return !engine.timelineView().flat && !groupToToggle(engine, rowPicked_, selection_, selected_).empty();
}

bool SequencePanel::toggleSelectedGroup(app::Engine& engine) {
    if (engine.timelineView().flat) {
        return false;
    }
    const std::string group = groupToToggle(engine, rowPicked_, selection_, selected_);
    if (group.empty()) {
        return false;
    }
    const auto& collapsed = engine.timelineCollapsed();
    const bool folded = std::find(collapsed.begin(), collapsed.end(), group) != collapsed.end();
    setFolded(engine, group, !folded);
    // The group stays picked, so the same key opens it again.
    rowPicked_ = {seq::GroupMember::group(group)};
    return true;
}

bool SequencePanel::revealSelected(app::Engine& engine) {
    const auto& actors = engine.sequence().actors;
    std::string actor;
    if (selection_ == Selection::Actor && selected_ >= 0 && static_cast<std::size_t>(selected_) < actors.size()) {
        actor = actors[static_cast<std::size_t>(selected_)].id;
    } else {
        for (const seq::GroupMember& m : rowPicked_) {
            if (m.isActor()) {
                actor = m.id;
                break;
            }
        }
    }
    if (actor.empty()) {
        return false;
    }
    // Every group above it opens; a search that hides it is cleared.
    std::vector<std::string> collapsed = engine.timelineCollapsed();
    std::optional<std::string> at = engine.timelineGroups().parentOf(seq::GroupMember::actor(actor));
    for (int guard = 0; at && !at->empty() && guard < 256; ++guard) {
        std::erase(collapsed, *at);
        at = engine.timelineGroups().parentOf(seq::GroupMember::group(*at));
    }
    engine.setTimelineCollapsed(std::move(collapsed));
    if (!filter_.empty()) {
        filter_ = {};
    }
    revealActor_ = actor;
    return true;
}

bool SequencePanel::actorLocked(const app::Engine& engine, int actorIndex) const {
    const auto& actors = engine.sequence().actors;
    return actorIndex >= 0 && static_cast<std::size_t>(actorIndex) < actors.size() &&
           seq::actorLocked(engine.timelineGroups(), actors[static_cast<std::size_t>(actorIndex)].id);
}

void SequencePanel::drawLayoutControls(app::Engine& engine) {
    // On the find row when it fits, else on a row of its own.
    const auto next = [](float width) {
        ImGui::SameLine();
        if (ImGui::GetContentRegionAvail().x < width) {
            ImGui::NewLine();
        }
    };
    next(150.0f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Height");
    ImGui::SameLine();
    const TrackDensity current = density(engine);
    ImGui::SetNextItemWidth(100.0f);
    if (ImGui::BeginCombo("##track-height", densityLabel(current))) {
        for (const TrackDensity d : kTrackDensities) {
            if (ImGui::Selectable(densityLabel(d), d == current)) {
                setDensity(engine, d);
            }
        }
        ImGui::EndCombo();
    }
    const bool flat = engine.timelineView().flat;
    if (!engine.timelineGroups().groups.empty() || flat) {
        next(60.0f);
        if (flat) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        }
        const bool pressed = ImGui::Button("Flat");
        if (flat) {
            ImGui::PopStyleColor();
        }
        if (pressed) {
            setFlat(engine, !flat);
        }
        if (!flat) {
            next(90.0f);
            if (ImGui::Button("Expand all")) {
                expandAll(engine);
            }
            next(90.0f);
            if (ImGui::Button("Collapse all")) {
                collapseAll(engine);
            }
        }
    }
}

void SequencePanel::drawMoveToGroupMenu(app::Engine& engine, const std::vector<seq::GroupMember>& members) {
    const seq::TimelineGroups& groups = engine.timelineGroups();
    if (groups.groups.empty() || members.empty()) {
        return;
    }
    if (!ImGui::BeginMenu("Move to group")) {
        return;
    }
    const std::vector<std::string> ids = actorIds(engine);
    const auto moveTo = [&](const std::string& target) {
        const auto* children = groups.children(target);
        const std::size_t end = children != nullptr ? children->size() : 0;
        (void)applyGroups(engine, members.size() == 1 ? "Move track" : "Move tracks",
                          seq::moveMembers(groups, trackIds(ids), members, seq::GroupSlot{target, end}));
    };
    const bool atTop = std::all_of(members.begin(), members.end(), [&](const seq::GroupMember& m) {
        const auto parent = groups.parentOf(m);
        return !parent || parent->empty();
    });
    if (menuAction("Top level", nullptr, !atTop)) {
        moveTo("");
    }
    // Every group in tree order, indented; not one being moved or inside one, nor a locked one.
    const std::function<void(const std::vector<seq::GroupMember>&, int)> list = [&](const std::vector<seq::GroupMember>& in,
                                                                                    int depth) {
        for (const seq::GroupMember& m : in) {
            if (!m.isGroup()) {
                continue;
            }
            const seq::TrackGroup* g = groups.find(m.id);
            if (g == nullptr || depth > 32) {
                continue;
            }
            const bool inside = std::any_of(members.begin(), members.end(), [&](const seq::GroupMember& moving) {
                return moving.isGroup() && groups.isWithin(m.id, moving.id);
            });
            if (inside) {
                continue;
            }
            const bool here = std::all_of(members.begin(), members.end(), [&](const seq::GroupMember& moving) {
                return groups.parentOf(moving) == std::optional<std::string>(m.id);
            });
            const std::string label = fmt::format("{:{}}{}##{}", "", depth * 3, g->name, m.id);
            if (menuAction(label.c_str(), nullptr, !here && !seq::groupLocked(groups, m.id))) {
                moveTo(m.id);
            }
            list(g->children, depth + 1);
        }
    };
    list(groups.root, 0);
    ImGui::EndMenu();
}

void SequencePanel::drawGroupMenuExtras(app::Engine& engine, const seq::GroupRow& row) {
    const seq::TimelineGroups& groups = engine.timelineGroups();
    const seq::TrackGroup* group = groups.find(row.id);
    if (group == nullptr) {
        return;
    }
    const bool locked = row.locked;
    const bool parentLocked = !row.parent.empty() && seq::groupLocked(groups, row.parent);
    if (menuAction("New group beside", nullptr, !parentLocked)) {
        newGroup(engine, seq::GroupSlot{row.parent, row.indexInParent + 1}, {});
    }
    const std::vector<seq::GroupMember> tracks = groups.tracksIn(row.id);
    if (menuAction("Select tracks", nullptr, !tracks.empty())) {
        rowPicked_ = tracks;
        selection_ = Selection::None;
        selected_ = -1;
    }
    ImGui::Separator();
    // Decision 6: hiding a group's tracks changes the film (each actor's `visible`), so it is a sequence edit with an
    // undo entry that says so.
    bool allVisible = true;
    for (const seq::GroupMember& m : tracks) {
        for (const seq::Actor& a : engine.sequence().actors) {
            if (a.id == m.id && !a.visible) {
                allVisible = false;
            }
        }
    }
    if (menuAction(allVisible ? "Hide tracks" : "Show tracks", nullptr, !tracks.empty() && !locked)) {
        setGroupTracksVisible(engine, row.id, !allVisible);
    }
    if (menuToggle("Lock", group->locked, nullptr, !parentLocked)) {
        (void)applyGroups(engine, group->locked ? "Unlock group" : "Lock group",
                          seq::setGroupLocked(groups, row.id, !group->locked));
    }
    if (ImGui::BeginMenu("Colour")) {
        if (menuToggle("No colour", !group->color)) {
            (void)applyGroups(engine, "Change group colour", seq::setGroupColor(groups, row.id, std::nullopt));
        }
        for (std::size_t i = 0; i < seq::kGroupPalette.size(); ++i) {
            const std::uint32_t c = seq::kGroupPalette[i];
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float side = ImGui::GetTextLineHeight() * 0.8f;
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(at.x, at.y + side * 0.15f),
                                                      ImVec2(at.x + side, at.y + side * 1.15f),
                                                      static_cast<ImU32>(groupColourAbgr(c)), 2.0f);
            ImGui::SetCursorScreenPos(ImVec2(at.x + side + 6.0f, at.y));
            const std::string label(seq::kGroupPaletteNames[i]);
            if (menuToggle(label.c_str(), group->color && *group->color == c)) {
                (void)applyGroups(engine, "Change group colour", seq::setGroupColor(groups, row.id, c));
            }
        }
        ImGui::EndMenu();
    }
}

void SequencePanel::setGroupTracksVisible(app::Engine& engine, const std::string& group, bool visible) {
    const seq::TrackGroup* g = engine.timelineGroups().find(group);
    if (g == nullptr) {
        return;
    }
    const std::string name = g->name;
    beginEdit(engine);
    bool changed = false;
    for (const seq::GroupMember& m : engine.timelineGroups().tracksIn(group)) {
        for (seq::Actor& a : engine.sequence().actors) {
            if (a.id == m.id && a.visible != visible) {
                a.visible = visible;
                changed = true;
            }
        }
    }
    if (!changed) {
        abandonEdit();
        return;
    }
    touch();
    commitEdit(engine, fmt::format("{} the tracks in {}", visible ? "Show" : "Hide", name));
}

std::vector<seq::GroupMember> SequencePanel::pickedMembers(const app::Engine& engine) const {
    std::vector<seq::GroupMember> want = rowPicked_;
    if (want.empty()) {
        const auto addActor = [&](int index) {
            if (index >= 0 && static_cast<std::size_t>(index) < engine.sequence().actors.size()) {
                const seq::GroupMember m = seq::GroupMember::actor(engine.sequence().actors[static_cast<std::size_t>(index)].id);
                if (std::find(want.begin(), want.end(), m) == want.end()) {
                    want.push_back(m);
                }
            }
        };
        for (const SelectedItem& item : chosen_) {
            if (item.kind == Selection::Actor) {
                addActor(item.index);
            }
        }
        if (want.empty() && selection_ == Selection::Actor) {
            addActor(selected_);
        }
    }
    // Row order for what is drawn; a picked member folded out of view follows.
    std::vector<seq::GroupMember> out = selectedMembers(rows_.rows(), engine.timelineGroups(), want);
    for (const seq::GroupMember& m : want) {
        if (std::find(out.begin(), out.end(), m) == out.end() && rows_.rowOf(m) < 0) {
            out.push_back(m);
        }
    }
    return out;
}

bool SequencePanel::applyGroups(app::Engine& engine, const std::string& label, Result<seq::TimelineGroups> next) {
    if (!next) {
        status_ = next.error().message;
        return false;
    }
    if (*next == engine.timelineGroups()) {
        return true;
    }
    const nlohmann::json block = next->toJson();
    if (client != nullptr && availability != nullptr) {
        edit::DocumentEditor editor(*client);
        const edit::EditOutcome out =
            editor.patch(edit::wrappedGate(*availability, session::tool::document_patch), label,
                         nlohmann::json::array({{{"op", "add"}, {"path", "/timelineGroups"}, {"value", block}}}));
        if (!out.ok) {
            status_ = out.say;
            return false;
        }
        return true;
    }
    app::EditCapture capture;
    capture.begin(engine);
    // ADR-2972: the person's hand: what this edit changes becomes the owner's (`document.patch` does it for the person's
    // session above).
    const nlohmann::json owned = seq::stampArrangement(engine.timelineGroups(), *next, seq::Arranger::Owner).toJson();
    if (auto ok = engine.applyProjectBlocks({{"timelineGroups", owned}}); !ok) {
        status_ = ok.error().message;
        return false;
    }
    EditCommand command = capture.finish(engine, label);
    if (edits != nullptr && !command.empty()) {
        edits->history().push(std::move(command));
    }
    return true;
}

void SequencePanel::setFolded(app::Engine& engine, const std::string& group, bool folded) {
    if (group == seq::kSectionParams || group == seq::kSectionRoutes) {
        // ADR-3050: a section is folded until it is named in the view's open list.
        app::Engine::TimelineView view = engine.timelineView();
        const auto at = std::find(view.open.begin(), view.open.end(), group);
        if (folded == (at == view.open.end())) {
            return;
        }
        if (folded) {
            view.open.erase(at);
        } else {
            view.open.push_back(group);
        }
        engine.setTimelineView(std::move(view));
        return;
    }
    std::vector<std::string> collapsed = engine.timelineCollapsed();
    const auto at = std::find(collapsed.begin(), collapsed.end(), group);
    if (folded == (at != collapsed.end())) {
        return;
    }
    if (folded) {
        collapsed.push_back(group);
    } else {
        collapsed.erase(at);
    }
    engine.setTimelineCollapsed(std::move(collapsed));
}

void SequencePanel::newGroup(app::Engine& engine, seq::GroupSlot slot, const std::vector<seq::GroupMember>& take) {
    const seq::TimelineGroups& groups = engine.timelineGroups();
    if (!take.empty()) {
        // Where the first of them is.
        const int row = rows_.rowOf(take.front());
        if (row >= 0 && rows_[static_cast<std::size_t>(row)].parent.starts_with('@')) {
            slot = seq::GroupSlot{"", std::numeric_limits<std::size_t>::max()}; // ADR-3050: out of its section
        } else if (row >= 0) {
            slot = seq::GroupSlot{rows_[static_cast<std::size_t>(row)].parent,
                                  rows_[static_cast<std::size_t>(row)].indexInParent};
        } else if (const auto at = groups.slotOf(take.front())) {
            slot = *at;
        } else {
            slot = seq::GroupSlot{"", std::numeric_limits<std::size_t>::max()};
        }
    }
    const std::string id = seq::newGroupId(
        groups, static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const std::string name = fmt::format("Group {}", groups.groups.size() + 1);
    const std::vector<std::string> ids = actorIds(engine);
    const bool made = applyGroups(engine, take.empty() ? "New group" : "Group tracks",
                                  seq::createGroup(groups, trackIds(ids), id, name, slot, take));
    if (made) {
        rowPicked_ = {seq::GroupMember::group(id)};
        renaming_ = id;
        renameFocus_ = true;
        std::snprintf(renameBuffer_, sizeof(renameBuffer_), "%s", name.c_str());
    }
}

void SequencePanel::moveOutOfGroup(app::Engine& engine, const seq::GroupMember& member) {
    const seq::TimelineGroups& groups = engine.timelineGroups();
    const auto parent = groups.parentOf(member);
    if (!parent || parent->empty()) {
        return;
    }
    // Just after the group it was in, one level up.
    const auto outer = groups.slotOf(seq::GroupMember::group(*parent));
    if (!outer) {
        return;
    }
    const std::vector<std::string> ids = actorIds(engine);
    (void)applyGroups(engine, "Move out of group",
                      seq::moveMembers(groups, trackIds(ids), std::vector{member},
                                       seq::GroupSlot{outer->group, outer->index + 1}));
}

void SequencePanel::drawRenameField(app::Engine& engine) {
    if (renaming_.empty()) {
        return;
    }
    if (engine.timelineGroups().find(renaming_) == nullptr) {
        renaming_.clear();
        return;
    }
    if (renameW_ <= 0.0f) {
        // No header was laid out for it this frame. A rename that started this frame (a double-click is read after
        // the rows are drawn) gets its field on the next; one whose row has left the view ends.
        if (!renameFocus_) {
            renaming_.clear();
        }
        return;
    }
    const ImVec2 after = ImGui::GetCursorScreenPos();
    const float pad = std::max(0.0f, (renameH_ - ImGui::GetTextLineHeight()) * 0.5f - 1.0f);
    ImGui::SetCursorScreenPos(ImVec2(renameX_, renameY_));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(3.0f, pad));
    ImGui::SetNextItemWidth(renameW_);
    if (renameFocus_) {
        ImGui::SetKeyboardFocusHere();
        renameFocus_ = false;
    }
    const bool entered = ImGui::InputText("##group-name", renameBuffer_, sizeof(renameBuffer_),
                                          ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    const bool cancelled = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    const bool left = ImGui::IsItemDeactivated();
    ImGui::PopStyleVar();
    ImGui::SetCursorScreenPos(after);
    if (cancelled) {
        renaming_.clear();
        return;
    }
    if (entered || left) {
        std::string name = renameBuffer_;
        const auto notSpace = [](unsigned char c) { return std::isspace(c) == 0; };
        name.erase(name.begin(), std::find_if(name.begin(), name.end(), notSpace));
        name.erase(std::find_if(name.rbegin(), name.rend(), notSpace).base(), name.end());
        const std::string id = renaming_;
        renaming_.clear();
        if (!name.empty()) {
            (void)applyGroups(engine, "Rename group", seq::renameGroup(engine.timelineGroups(), id, name));
        }
    }
}

} // namespace avgen::ui
