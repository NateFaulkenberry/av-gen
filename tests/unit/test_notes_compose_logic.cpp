// ADR-2650 (notes go straight onto the picture): the inline note field's rules, without a window. What is checked:
//   - a mark opens the field; Enter adds the words, Esc drops the mark, a blur keeps words and drops an empty mark;
//   - beginning another mark keeps the open one first (click, type, click, type makes two notes);
//   - an existing note's words edit in the same field, and only a real change is recorded;
//   - a node answer after the add snaps the note, unless it is gone or the person snapped it meanwhile;
//   - the field hangs next to its mark through zoom and stays inside the pane;
//   - the viewer's left button marks (the divider and existing notes excepted), the other buttons pan; the keys.

#include "ui/workspace/notes_compose_logic.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using namespace avgen::ui::workspace;
using Catch::Approx;
using Kind = ComposeOutcome::Kind;

namespace {

NoteDraft pinAt(double x, double y) {
    NoteDraft d;
    d.kind = "pin";
    d.source = "result";
    d.x = x;
    d.y = y;
    d.outputJob = "job-1";
    d.time = 4.0;
    return d;
}

Note stored(std::string id, std::string text) {
    Note n;
    n.id = std::move(id);
    n.kind = "pin";
    n.text = std::move(text);
    n.x = 0.3;
    n.y = 0.4;
    n.source = "result";
    n.outputJob = "job-1";
    return n;
}

} // namespace

TEST_CASE("a mark opens the field and Enter adds its words", "[notes][compose]") {
    InlineComposer c;
    CHECK_FALSE(c.open());
    CHECK(c.begin(pinAt(0.6, 0.45)).kind == Kind::None); // nothing was open before
    CHECK(c.open());
    CHECK_FALSE(c.editing());
    c.setText("  the sky is too white here ");
    const ComposeOutcome out = c.finish(ComposeEnd::Enter);
    REQUIRE(out.kind == Kind::Add);
    CHECK(out.draft.text == "the sky is too white here"); // trimmed
    CHECK(out.draft.kind == "pin");
    CHECK(out.draft.x == Approx(0.6));
    CHECK(out.draft.outputJob == "job-1");
    CHECK(out.draft.time == 4.0);
    CHECK_FALSE(c.open());
    CHECK(c.finish(ComposeEnd::Enter).kind == Kind::None); // closed: nothing more
}

TEST_CASE("Esc drops the mark, a blur keeps words and drops an empty mark", "[notes][compose]") {
    InlineComposer c;
    (void)c.begin(pinAt(0.1, 0.1));
    c.setText("keep me?");
    CHECK(c.finish(ComposeEnd::Escape).kind == Kind::Drop);

    (void)c.begin(pinAt(0.1, 0.1));
    c.setText("keep me");
    const ComposeOutcome kept = c.finish(ComposeEnd::Blur);
    CHECK(kept.kind == Kind::Add);
    CHECK(kept.draft.text == "keep me");

    (void)c.begin(pinAt(0.1, 0.1));
    c.setText("   ");
    CHECK(c.finish(ComposeEnd::Blur).kind == Kind::Drop);
    (void)c.begin(pinAt(0.1, 0.1));
    CHECK(c.finish(ComposeEnd::Enter).kind == Kind::Drop); // Enter on no words adds nothing
}

TEST_CASE("click, type, click, type makes two notes", "[notes][compose]") {
    InlineComposer c;
    (void)c.begin(pinAt(0.2, 0.2));
    c.setText("first");
    const ComposeOutcome first = c.begin(pinAt(0.7, 0.7)); // the next mark keeps the open one
    REQUIRE(first.kind == Kind::Add);
    CHECK(first.draft.text == "first");
    CHECK(first.draft.x == Approx(0.2));
    CHECK(c.open());
    CHECK(c.text().empty());
    CHECK(c.draft().x == Approx(0.7));
    c.setText("second");
    const ComposeOutcome second = c.finish(ComposeEnd::Enter);
    CHECK(second.draft.text == "second");

    // An empty mark followed by another mark is simply replaced.
    (void)c.begin(pinAt(0.2, 0.2));
    CHECK(c.begin(pinAt(0.3, 0.3)).kind == Kind::Drop);
}

TEST_CASE("an existing note's words edit in the same field", "[notes][compose]") {
    InlineComposer c;
    const Note n = stored("n1", "too white");
    (void)c.beginEdit(n);
    CHECK(c.editing());
    CHECK(c.editId() == "n1");
    CHECK(c.text() == "too white");
    CHECK(c.draft().x == Approx(0.3)); // the field hangs from the note's own mark
    c.setText("too white on the kick");
    const ComposeOutcome out = c.finish(ComposeEnd::Enter);
    REQUIRE(out.kind == Kind::Edit);
    CHECK(out.editId == "n1");
    CHECK(out.text == "too white on the kick");

    (void)c.beginEdit(n);
    CHECK(c.finish(ComposeEnd::Enter).kind == Kind::Drop); // unchanged: nothing to record
    (void)c.beginEdit(n);
    c.setText("");
    CHECK(c.finish(ComposeEnd::Blur).kind == Kind::Drop); // no words: the note keeps its words
    (void)c.beginEdit(n);
    c.setText("something else");
    CHECK(c.finish(ComposeEnd::Escape).kind == Kind::Drop);

    // A new mark while editing saves the edit first.
    (void)c.beginEdit(n);
    c.setText("changed");
    const ComposeOutcome saved = c.begin(pinAt(0.5, 0.5));
    CHECK(saved.kind == Kind::Edit);
    CHECK(saved.text == "changed");
    CHECK_FALSE(c.editing());
}

TEST_CASE("the list's in-place edit", "[notes][compose]") {
    CHECK(editOutcome("a", "b", ComposeEnd::Enter) == std::optional<std::string>("b"));
    CHECK(editOutcome("a", " b ", ComposeEnd::Blur) == std::optional<std::string>("b"));
    CHECK_FALSE(editOutcome("a", "b", ComposeEnd::Escape));
    CHECK_FALSE(editOutcome("a", "a", ComposeEnd::Enter));
    CHECK_FALSE(editOutcome("a", "  ", ComposeEnd::Enter));
}

TEST_CASE("a node answer after the add snaps the note", "[notes][compose]") {
    Note n = stored("n1", "too white");
    CHECK(lateSnap(&n, "Sky_Dome") == std::optional<std::string>("Sky_Dome"));
    CHECK_FALSE(lateSnap(&n, ""));       // nothing was under it
    CHECK_FALSE(lateSnap(nullptr, "Sky_Dome")); // the note is gone
    n.node = "Sun";                      // the person snapped it meanwhile
    CHECK_FALSE(lateSnap(&n, "Sky_Dome"));
    n.node.clear();
    n.status = "deleted";
    CHECK_FALSE(lateSnap(&n, "Sky_Dome"));
}

TEST_CASE("the field hangs next to its mark and stays inside the pane", "[notes][compose]") {
    const ViewRect pane{100.0f, 50.0f, 800.0f, 450.0f};
    const ViewRect image = imageRect(pane, 1920.0f, 1080.0f, ViewTransform{});
    // A pin: the corner is its tip; the field sits right of and below it.
    const ScreenPoint tip = markCorner(image, pinAt(0.25, 0.25));
    CHECK(tip.x == Approx(image.x + 0.25f * image.w));
    CHECK(tip.y == Approx(image.y + 0.25f * image.h));
    const ScreenPoint a = composerAnchor(pane, tip, 300.0f, 60.0f);
    CHECK(a.x == Approx(tip.x + 10.0f));
    CHECK(a.y == Approx(tip.y + 10.0f));

    // A box: the corner is its lower-right, whichever way it was dragged.
    NoteDraft box;
    box.kind = "region";
    box.x = 0.6;
    box.y = 0.5;
    box.x2 = 0.2;
    box.y2 = 0.1;
    const ScreenPoint br = markCorner(image, box);
    CHECK(br.x == Approx(image.x + 0.6f * image.w));
    CHECK(br.y == Approx(image.y + 0.5f * image.h));

    // Near the right and bottom edges it flips to the left of and above the mark.
    const ScreenPoint corner{pane.x + pane.w - 20.0f, pane.y + pane.h - 10.0f};
    const ScreenPoint f = composerAnchor(pane, corner, 300.0f, 60.0f);
    CHECK(f.x == Approx(corner.x - 10.0f - 300.0f));
    CHECK(f.y == Approx(corner.y - 10.0f - 60.0f));
    // A pane narrower than the field: pinned to its left edge, never off it.
    const ScreenPoint n = composerAnchor(ViewRect{0.0f, 0.0f, 200.0f, 100.0f}, ScreenPoint{50.0f, 20.0f}, 300.0f, 60.0f);
    CHECK(n.x == Approx(0.0f));
    CHECK(n.y >= 0.0f);

    // Zoomed 4x about the pin, the field's anchor moves with the pin's tip.
    const ViewTransform z = zoomAt(ViewTransform{}, pane, 1920.0f, 1080.0f, tip.x + 40.0f, tip.y + 30.0f, 4.0f);
    const ViewRect big = imageRect(pane, 1920.0f, 1080.0f, z);
    const ScreenPoint tip2 = markCorner(big, pinAt(0.25, 0.25));
    CHECK(tip2.x == Approx(big.x + 0.25f * big.w));
    CHECK_FALSE(tip2.x == Approx(tip.x));
}

TEST_CASE("the viewer's left button pans, and marks with Space held; the right opens a menu, the middle does nothing", "[notes][compose][viewer]") {
    CHECK(viewerPress(PointerButton::Left, false, 300.0f, 0.0f, false) == ViewerPress::Pan);
    CHECK(viewerPress(PointerButton::Left, false, 300.0f, 0.0f, false, true) == ViewerPress::Mark);
    CHECK(viewerPress(PointerButton::Left, false, 300.0f, 0.0f, true) == ViewerPress::None); // a note's own click
    CHECK(viewerPress(PointerButton::Left, false, 300.0f, 0.0f, true, true) == ViewerPress::None);
    CHECK(viewerPress(PointerButton::Right, false, 300.0f, 0.0f, false) == ViewerPress::Menu);
    CHECK(viewerPress(PointerButton::Right, false, 300.0f, 0.0f, false, true) == ViewerPress::Menu);
    CHECK(viewerPress(PointerButton::Right, true, 300.0f, 300.0f, false) == ViewerPress::Menu);
    CHECK(viewerPress(PointerButton::Middle, true, 300.0f, 300.0f, false) == ViewerPress::None);
    CHECK(viewerPress(PointerButton::Middle, false, 300.0f, 0.0f, false, true) == ViewerPress::None);
    // In a wipe the divider keeps the left button within its grab distance, and only there (Space or not).
    CHECK(viewerPress(PointerButton::Left, true, 305.0f, 300.0f, false) == ViewerPress::Divider);
    CHECK(viewerPress(PointerButton::Left, true, 305.0f, 300.0f, false, true) == ViewerPress::Divider);
    CHECK(viewerPress(PointerButton::Left, true, 309.0f, 300.0f, false) == ViewerPress::Pan);
    CHECK(viewerPress(PointerButton::Left, true, 309.0f, 300.0f, false, true) == ViewerPress::Mark);
    CHECK(viewerPress(PointerButton::Left, false, 300.0f, 300.0f, false) == ViewerPress::Pan); // no divider outside a wipe
}

TEST_CASE("the viewer's and the viewport's keys", "[notes][compose][viewer]") {
    CHECK(viewerKey(NoteKey::F, false, false) == KeyAction::Fit);
    CHECK(viewerKey(NoteKey::One, false, false) == KeyAction::OneToOne);
    CHECK(viewerKey(NoteKey::Delete, false, true) == KeyAction::RemoveSelected);
    CHECK(viewerKey(NoteKey::Backspace, false, true) == KeyAction::RemoveSelected);
    CHECK(viewerKey(NoteKey::Delete, false, false) == KeyAction::None);
    CHECK(viewerKey(NoteKey::Escape, false, true) == KeyAction::ClearSelection);
    CHECK(viewerKey(NoteKey::Escape, false, false) == KeyAction::None);
    CHECK(viewerKey(NoteKey::Delete, true, true) == KeyAction::None); // typing: the field's
    CHECK(viewerKey(NoteKey::F, true, false) == KeyAction::None);
    CHECK(viewerKey(NoteKey::N, false, false) == KeyAction::None);
    CHECK(viewportKey(NoteKey::N, false) == KeyAction::ToggleTool);
    CHECK(viewportKey(NoteKey::N, true) == KeyAction::None);
    CHECK(viewportKey(NoteKey::F, false) == KeyAction::None);
}
