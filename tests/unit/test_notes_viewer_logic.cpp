// C1 (ADR-2360 amendment, notes in the result viewer): the notes' geometry over a pane, without a window. What is checked:
//   - a note is stored in image coordinates, so the same detail lands under the same pixel of the picture at every zoom,
//     pan and pane (wipe and side by side), and a screen gesture on a zoomed picture names the same image point back;
//   - the pointer counts as on the picture only inside both the pane and the image (a zoomed image extends past its pane;
//     in a wipe the other result's pane is not this picture's);
//   - the overlay's hit tests: a pin's disc and a box are hit where they are drawn, and a note scrolled out of the pane
//     cannot be hit.

#include "ui/workspace/notes_viewer_logic.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using namespace avgen::ui::workspace;
using Catch::Approx;

namespace {

Note pin(double x, double y) {
    Note n;
    n.kind = "pin";
    n.x = x;
    n.y = y;
    return n;
}

Note box(double x, double y, double x2, double y2) {
    Note n;
    n.kind = "region";
    n.x = x;
    n.y = y;
    n.x2 = x2;
    n.y2 = y2;
    return n;
}

const ViewRect kPane{100.0f, 50.0f, 800.0f, 450.0f};

} // namespace

TEST_CASE("a note stays on its detail through zoom and pan", "[notes][viewer]") {
    const Note n = pin(0.62, 0.45);
    // Zoom 1: the pin's tip is 62%/45% across the fitted image.
    const ViewRect fit = imageRect(kPane, 1920.0f, 1080.0f, ViewTransform{});
    const ScreenPoint a = pinTip(fit, n);
    CHECK(a.x == Approx(fit.x + 0.62f * fit.w));
    CHECK(a.y == Approx(fit.y + 0.45f * fit.h));

    // Zoomed 4x about the pin's own point, the tip stays under the same screen pixel the zoom was made at.
    const ViewTransform z = zoomAt(ViewTransform{}, kPane, 1920.0f, 1080.0f, a.x, a.y, 4.0f);
    const ViewRect big = imageRect(kPane, 1920.0f, 1080.0f, z);
    const ScreenPoint b = pinTip(big, n);
    CHECK(b.x == Approx(a.x).margin(0.5));
    CHECK(b.y == Approx(a.y).margin(0.5));
    CHECK(big.w == Approx(fit.w * 4.0f));

    // Panned: the tip moves with the picture, and the image point it maps back to is unchanged.
    const ViewTransform p = panBy(z, kPane, 1920.0f, 1080.0f, -120.0f, 40.0f);
    const ViewRect moved = imageRect(kPane, 1920.0f, 1080.0f, p);
    const ScreenPoint c = pinTip(moved, n);
    const auto [u, v] = toImagePoint(moved, c.x, c.y);
    CHECK(u == Approx(0.62f));
    CHECK(v == Approx(0.45f));
}

TEST_CASE("a gesture on a zoomed picture is stored in image coordinates", "[notes][viewer]") {
    const ViewTransform z = zoomAt(ViewTransform{}, kPane, 1600.0f, 900.0f, 500.0f, 275.0f, 3.0f);
    const ViewRect image = imageRect(kPane, 1600.0f, 900.0f, z);
    const ScreenPoint tip = pinTip(image, pin(0.40, 0.55));

    NoteDraft click = draftFromScreenGesture(image, tip.x, tip.y, tip.x, tip.y, 6.0f, "result", 12.5);
    CHECK(click.kind == "pin");
    CHECK(click.x == Approx(0.40).margin(1e-4));
    CHECK(click.y == Approx(0.55).margin(1e-4));
    CHECK(click.source == "result");
    REQUIRE(click.time.has_value());
    CHECK(*click.time == Approx(12.5));

    // The same detail at another zoom gives the same draft.
    const ViewRect fit = imageRect(kPane, 1600.0f, 900.0f, ViewTransform{});
    const ScreenPoint tip2 = pinTip(fit, pin(0.40, 0.55));
    const NoteDraft again = draftFromScreenGesture(fit, tip2.x, tip2.y, tip2.x, tip2.y, 6.0f, "result", 12.5);
    CHECK(again.x == Approx(click.x).margin(1e-4));
    CHECK(again.y == Approx(click.y).margin(1e-4));

    // A drag is a box with its corners in order, however it was dragged.
    const ScreenPoint a = pinTip(image, pin(0.30, 0.60));
    const ScreenPoint b = pinTip(image, pin(0.45, 0.50));
    const NoteDraft drag = draftFromScreenGesture(image, a.x, a.y, b.x, b.y, 6.0f, "result", std::nullopt);
    CHECK(drag.kind == "region");
    CHECK(drag.x == Approx(0.30).margin(1e-4));
    CHECK(drag.x2 == Approx(0.45).margin(1e-4));
    CHECK(drag.y == Approx(0.50).margin(1e-4));
    CHECK(drag.y2 == Approx(0.60).margin(1e-4));
}

TEST_CASE("a release past the picture's edge is clamped to it", "[notes][viewer]") {
    const ViewRect image = imageRect(kPane, 1600.0f, 900.0f, ViewTransform{});
    const NoteDraft d = draftFromScreenGesture(image, image.x + 10.0f, image.y + 10.0f, image.x + image.w + 300.0f,
                                               image.y + image.h + 300.0f, 6.0f, "result", std::nullopt);
    CHECK(d.kind == "region");
    CHECK(d.x2 == Approx(1.0));
    CHECK(d.y2 == Approx(1.0));
}

TEST_CASE("the pointer is on the picture only where it shows", "[notes][viewer]") {
    // Zoomed: the whole image is much bigger than the pane.
    const ViewTransform z = zoomAt(ViewTransform{}, kPane, 1600.0f, 900.0f, 500.0f, 275.0f, 4.0f);
    const ViewRect image = imageRect(kPane, 1600.0f, 900.0f, z);
    REQUIRE(image.w > kPane.w);
    CHECK(pointerOnPicture(kPane, image, 500.0f, 275.0f));
    CHECK_FALSE(pointerOnPicture(kPane, image, kPane.x - 5.0f, 275.0f));        // outside the pane, inside the image
    CHECK_FALSE(pointerOnPicture(kPane, image, 500.0f, kPane.y + kPane.h + 3.0f));

    // Letterboxed (zoom 1 on a tall picture): the bars are in the pane but not on the picture.
    const ViewRect tall = imageRect(kPane, 450.0f, 900.0f, ViewTransform{});
    CHECK(tall.w < kPane.w);
    CHECK_FALSE(pointerOnPicture(kPane, tall, kPane.x + 3.0f, 275.0f));
    CHECK(pointerOnPicture(kPane, tall, tall.x + tall.w * 0.5f, 275.0f));

    // A wipe: B's pane is the right of the divider; the pointer left of it is A's, not B's.
    const ViewRect left{kPane.x, kPane.y, kPane.w * 0.5f, kPane.h};
    const ViewRect right{kPane.x + kPane.w * 0.5f, kPane.y, kPane.w * 0.5f, kPane.h};
    const ViewRect shared = imageRect(kPane, 1600.0f, 900.0f, ViewTransform{});
    const float px = kPane.x + kPane.w * 0.25f;
    CHECK(pointerOnPicture(left, shared, px, 275.0f));
    CHECK_FALSE(pointerOnPicture(right, shared, px, 275.0f));
}

TEST_CASE("visiblePart is the image clipped to the pane", "[notes][viewer]") {
    const ViewTransform z = zoomAt(ViewTransform{}, kPane, 1600.0f, 900.0f, 500.0f, 275.0f, 4.0f);
    const ViewRect image = imageRect(kPane, 1600.0f, 900.0f, z);
    const ViewRect v = visiblePart(kPane, image);
    CHECK(v.x == Approx(kPane.x));
    CHECK(v.w == Approx(kPane.w));
    CHECK(v.h == Approx(kPane.h));
    CHECK(visiblePart(kPane, ViewRect{5000.0f, 5000.0f, 100.0f, 100.0f}).w == 0.0f);
}

TEST_CASE("the overlay hit tests are where the marks are drawn", "[notes][viewer]") {
    const ViewRect image = imageRect(kPane, 1600.0f, 900.0f, ViewTransform{});
    const float r = 11.0f;
    const Note p = pin(0.5, 0.5);
    const ScreenPoint tip = pinTip(image, p);
    const ScreenPoint disc = pinDisc(image, p, r);
    CHECK(disc.x == Approx(tip.x));
    CHECK(disc.y < tip.y); // the disc stands above the tip
    CHECK(pinHit(image, p, r, disc.x, disc.y));
    CHECK(pinHit(image, p, r, disc.x + r, disc.y));
    CHECK_FALSE(pinHit(image, p, r, disc.x + r * 3.0f, disc.y));
    CHECK_FALSE(pinHit(image, p, r, tip.x, tip.y + r * 2.0f));

    const Note b = box(0.2, 0.2, 0.4, 0.5);
    const ScreenPoint inside = pinTip(image, pin(0.3, 0.35));
    CHECK(regionHit(image, b, r, inside.x, inside.y));
    const ScreenPoint outside = pinTip(image, pin(0.6, 0.35));
    CHECK_FALSE(regionHit(image, b, r, outside.x, outside.y));
}

TEST_CASE("a pin scrolled out of the pane is not hittable", "[notes][viewer]") {
    const ViewTransform z = zoomAt(ViewTransform{}, kPane, 1600.0f, 900.0f, 120.0f, 70.0f, 6.0f);
    const ViewRect image = imageRect(kPane, 1600.0f, 900.0f, z);
    const Note far = pin(0.95, 0.95); // the far corner, off the pane at this zoom
    const ScreenPoint disc = pinDisc(image, far, 11.0f);
    CHECK_FALSE(kPane.contains(disc.x, disc.y));
    // The disc is geometrically hit, but the pointer cannot be there: it is not on the picture's visible part.
    CHECK_FALSE(pointerOnPicture(kPane, image, disc.x, disc.y));
}

TEST_CASE("pins in both panes of a side by side follow the one transform", "[notes][viewer]") {
    const ViewRect paneA{100.0f, 50.0f, 396.0f, 450.0f};
    const ViewRect paneB{504.0f, 50.0f, 396.0f, 450.0f};
    const ViewTransform z{2.0f, 0.3f, 0.6f};
    const ViewRect ia = imageRect(paneA, 1600.0f, 900.0f, z);
    const ViewRect ib = imageRect(paneB, 1600.0f, 900.0f, z);
    const Note n = pin(0.3, 0.6); // the transform's centre: it sits at the middle of each pane
    const ScreenPoint a = pinTip(ia, n);
    const ScreenPoint b = pinTip(ib, n);
    CHECK(a.x == Approx(paneA.x + paneA.w * 0.5f).margin(0.5));
    CHECK(b.x == Approx(paneB.x + paneB.w * 0.5f).margin(0.5));
    CHECK(a.y == Approx(b.y).margin(0.5));
}
