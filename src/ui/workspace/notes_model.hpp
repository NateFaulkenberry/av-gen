#pragma once

// Notes, without a window (C1; plan sections 5.2, 5.3, 11 Phase C1 and D1; ADR-2277 amendment, ADR-2368 amendment).
//
// A NOTE is a person's mark on the picture: a pin (a point), a region (a box) or a time (a moment or a range on the
// timeline), with the person's words. It is anchored to the picture it was made on (the viewport, or one result) by
// coordinates normalised to the image rectangle and by the moment the picture shows; it may snap to the node under its
// point; and it records the iteration it was made on. Notes persist in the project's Studio journal
// (`app/workspace_journal`, the `note` record), never in the scene file, and survive a reopen.
//
// `NotesModel` is the fold of the journal's notes plus the commands that change them. Each command changes the model
// and returns the journal record to append (the caller writes it), so a change is one appended line and the model never
// touches a file. Everything here is ImGui-free and engine-free: tests/unit/test_notes_model.cpp.
//
// Also here, as pure functions: whether a note shows at a moment (the overlay's rule), a node removed from the scene
// (a note says so), the pick on a result image (the smallest `render.probe` rectangle under a point), a result's
// moment from its manifest, and the revision briefing (the open notes as a compact block for the agent).

#include "app/workspace_journal.hpp"
#include "core/project_folder.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::workspace {

using Note = app::JournalNote;
[[nodiscard]] inline bool isDrawing(const Note& n) { return n.kind == "drawing"; }

// What a gesture on a picture made, before it is a note.
struct NoteDraft {
    std::string kind = "pin"; // "pin", "region", "time" or "drawing"
    std::string shape;        // a drawing: "line" or "arrow" (ADR-3271)
    std::vector<float> points; // a drawing: x0, y0, x1, y1, ... in image coordinates
    std::string source = "viewport"; // "viewport" or "result"
    double x = 0.0, y = 0.0, x2 = 0.0, y2 = 0.0; // normalised to the image rectangle
    std::optional<double> time;
    std::optional<double> timeEnd;
    std::string text;
    std::string node; // the node the point snapped to, or empty
    std::string outputJob;
    std::string outputFile;
    std::string outputSha;
    std::optional<bool> outputCurrent;
    std::optional<std::int64_t> outputFrame;   // a note on a clip frame (ADR-2730): the frame...
    std::optional<double> outputClipTime;      // ...and how far into the clip it is, in seconds
    std::optional<std::array<double, 3>> world; // a note on the 3D scene (Inspect): the world point it marks
};

// A press at (x0, y0) and a release at (x1, y1), both normalised (clamped into 0..1 here): a pin when the pointer
// travelled less than `minSpan` (normalised) in both directions, else the box between them, corners in any order.
// `source` and `time` go to the draft untouched.
[[nodiscard]] NoteDraft draftFromGesture(double x0, double y0, double x1, double y1, double minSpan, std::string source,
                                         std::optional<double> time);
// The point a snap asks about: a pin's point, a region's centre.
struct NotePoint {
    double x = 0.0;
    double y = 0.0;
};
[[nodiscard]] NotePoint snapPoint(const NoteDraft& draft);
[[nodiscard]] NotePoint snapPoint(const Note& note);

class NotesModel {
public:
    // The journal's notes become the model (or nothing, for no project).
    void reset(std::vector<Note> notes);

    [[nodiscard]] const std::vector<Note>& all() const { return notes_; }
    // Moves when a note is added or changed.
    [[nodiscard]] std::uint64_t revision() const { return revision_; }
    [[nodiscard]] const Note* find(std::string_view id) const;
    // Not deleted, in the order made.
    [[nodiscard]] std::vector<const Note*> live() const;
    // Status "open": what Request revision sends.
    [[nodiscard]] std::vector<const Note*> open() const;
    [[nodiscard]] std::size_t openCount() const;
    // The pin number: 1-based among the live notes, in the order made. 0 for an unknown or deleted note.
    // Drawings are not pins: they have no number (0).
    [[nodiscard]] int numberOf(std::string_view id) const;
    // The open drawings, in the order made.
    [[nodiscard]] std::vector<const Note*> openDrawings() const;
    // Records the picture a drawing was sent on, with its marks on it (project-relative path).
    [[nodiscard]] std::optional<nlohmann::json> setMarked(std::string_view id, std::string marked);
    // The live notes sent with `iteration` (status "sent").
    [[nodiscard]] std::vector<const Note*> sentWith(std::string_view iteration) const;

    // Commands. Each returns the journal record to append, or nothing when the note is not known (or, for `add`, the
    // draft has no kind it can keep). `id` for `add` is minted by the model from `idPrefix` (unique among the notes).
    [[nodiscard]] std::optional<nlohmann::json> add(const NoteDraft& draft, std::string_view idPrefix,
                                                    std::string iteration, std::string at,
                                                    std::string author = "person");
    [[nodiscard]] std::optional<nlohmann::json> setText(std::string_view id, std::string text);
    // Snap the note to `node` (any name), or unsnap it (empty `node`). The note is never moved by it.
    [[nodiscard]] std::optional<nlohmann::json> snap(std::string_view id, std::string node);
    [[nodiscard]] std::optional<nlohmann::json> unsnap(std::string_view id) { return snap(id, {}); }
    [[nodiscard]] std::optional<nlohmann::json> resolve(std::string_view id) { return setStatus(id, "resolved", {}); }
    [[nodiscard]] std::optional<nlohmann::json> reopen(std::string_view id) { return setStatus(id, "open", {}); }
    [[nodiscard]] std::optional<nlohmann::json> remove(std::string_view id) { return setStatus(id, "deleted", {}); }
    // Revision: every note in `ids` is sent with `iteration`. Settling: the notes sent with an iteration are resolved
    // (it addressed them) or reopened (it did not finish). Records, oldest first.
    // `message` (ADR-3272): the message they went with, when it was sent while the iteration ran. One that comes back unread
    // brings only its own notes back.
    [[nodiscard]] std::vector<nlohmann::json> markSent(const std::vector<std::string>& ids, const std::string& iteration,
                                                       const std::string& message = {});
    [[nodiscard]] std::vector<nlohmann::json> reopenSentWithMessage(std::string_view message);
    [[nodiscard]] std::vector<nlohmann::json> resolveSentWith(std::string_view iteration);
    [[nodiscard]] std::vector<nlohmann::json> reopenSentWith(std::string_view iteration);
    // ADR-3414: the project's folder was renamed or moved: the results the notes are on lie there now. Records, oldest first.
    [[nodiscard]] std::vector<nlohmann::json> projectMoved(const FolderMove& move);

private:
    [[nodiscard]] Note* mutableFind(std::string_view id);
    [[nodiscard]] std::optional<nlohmann::json> setStatus(std::string_view id, std::string status, std::string sentIn,
                                                          std::string sentMessage = {});
    std::vector<Note> notes_;
    std::size_t minted_ = 0;
    std::uint64_t revision_ = 1;
};

// ---- how a note reads ---------------------------------------------------------------------------------------------

enum class NodeLink : std::uint8_t { None, Snapped, Removed };
// Snapped while the node is in the scene; Removed when it was snapped and `exists` says it is gone (the note says
// "node removed"; it is never silently re-pointed); None for an unsnapped note.
[[nodiscard]] NodeLink nodeLink(const Note& note, const std::function<bool(const std::string&)>& exists);
// "Snare_Glow", "node removed" or "no node".
[[nodiscard]] std::string nodeLabel(const Note& note, const std::function<bool(const std::string&)>& exists);
// "pin", "region", "time", "drawing".
[[nodiscard]] const char* kindLabel(std::string_view kind);
// "12.0 s", "8.0-12.0 s", or "" when the note has no moment.
[[nodiscard]] std::string momentLabel(const Note& note);
// "viewport" or the result's file name.
[[nodiscard]] std::string whereLabel(const Note& note);
// Whether the overlay draws the note at `time`: a pin or region within `window` seconds of its moment; a time note
// within its range (widened by `window`). A note with no moment shows always.
[[nodiscard]] bool visibleAt(const Note& note, double time, double window = 1.0);
// Whether a note belongs to the viewport, or to the result `job`.
[[nodiscard]] bool onViewport(const Note& note);
[[nodiscard]] bool onResult(const Note& note, std::string_view job);

// ---- the pick on a result image -------------------------------------------------------------------------------------

struct ProbeRect {
    std::string node;
    double left = 0, top = 0, right = 0, bottom = 0; // 0..1 from the top-left
};
// `render.probe`'s `visible` list (items with `onScreen` and `frame`), in its order. Tolerant.
[[nodiscard]] std::vector<ProbeRect> parseProbeRects(const nlohmann::json& result);
// The node a point lands on: the smallest rectangle that contains it (the nearest thing in a stack of nested bounds);
// ties go to the first. Empty when no rectangle contains the point.
[[nodiscard]] std::string nodeAtPoint(const std::vector<ProbeRect>& rects, double x, double y);
// The moment a result's picture shows, in seconds, from its manifest (`request.start`, plus the file's frame over
// `request.fps` for a sequence). Nothing when the manifest does not say.
[[nodiscard]] std::optional<double> momentFromManifest(const nlohmann::json& manifest, std::optional<int> frame);

// ---- the revision briefing ------------------------------------------------------------------------------------------

// Where the pictures of a sent drawing are, project-relative: the copy with the marks on it and the clean original.
struct DrawingFiles {
    std::string marked;
    std::string original;
};
struct BriefingFacts {
    std::map<std::string, DrawingFiles> drawingFiles; // by note id (ADR-3271)
    std::function<bool(const std::string&)> nodeExists; // null: every node is taken to exist
    std::map<std::string, int> iterationNumbers;        // iteration id -> its number
    int parentNumber = 0;                               // the iteration this revision follows (0: none)
    std::string parentSummary;                          // what it said it did
};
// The open notes as a compact block for the agent: a header line, the previous iteration's summary, and one line per
// note: text, node (or "node removed"), moment, place in the frame, what it was made on and which iteration. Empty when
// there are no notes.
[[nodiscard]] std::string revisionBriefing(const std::vector<const Note*>& notes, const BriefingFacts& facts);
// What the request says when the person typed nothing.
inline constexpr const char* kRevisionDefaultRequest = "Address the attached notes";

} // namespace avgen::ui::workspace
