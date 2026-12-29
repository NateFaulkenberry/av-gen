// ADR-3274: how a pass is cut into bands, against simulated passes. No GPU.

#include "gpu/slice_plan.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <string>
#include <utility>
#include <vector>

using avgen::gpu::BandWalk;
using avgen::gpu::RowCost;
using avgen::gpu::SliceBook;
using avgen::gpu::SliceTuning;

namespace {

struct Drawn {
    std::uint32_t bands = 0;
    double longest = 0.0;
    double total = 0.0;
    double whole = 0.0;
    double peakRow = 0.0;
    bool stuck = false;
    std::uint32_t covered = 0;
    bool aligned = true;
    bool contiguous = true;
};

// A pass whose rows cost what `row` says, plus `fixed` for every band; the rest drawn at once when the walk allows it.
Drawn draw(std::uint32_t height, double known, const SliceTuning& t, double fixed,
           const std::function<double(std::uint32_t)>& row, RowCost cost_ = RowCost::Uneven) {
    BandWalk walk(height, known, t, cost_);
    Drawn d;
    const auto cost = [&](BandWalk::Band b) {
        double ms = fixed;
        for (std::uint32_t y = b.begin; y < b.end; ++y) {
            ms += row(y);
        }
        return ms;
    };
    while (!walk.finished()) {
        if (walk.restIsCheap()) {
            const auto b = walk.rest();
            d.contiguous = d.contiguous && b.begin == d.covered;
            d.covered = b.end;
            d.longest = std::max(d.longest, cost(b));
            break;
        }
        const auto b = walk.next();
        d.contiguous = d.contiguous && b.begin == d.covered && b.end > b.begin;
        d.aligned = d.aligned && b.begin % t.minRows == 0;
        d.covered = b.end;
        const double ms = cost(b);
        d.longest = std::max(d.longest, ms);
        walk.done(ms);
        if (walk.stuck()) {
            break;
        }
    }
    d.bands = walk.bands();
    d.total = walk.totalMs();
    d.whole = walk.wholeMs();
    d.peakRow = walk.peakRowMs();
    d.stuck = walk.stuck();
    return d;
}

} // namespace

TEST_CASE("A dear pass is cut so no band runs long, from the first frame", "[gpu][slices][adr3274]") {
    const SliceTuning t = SliceTuning::render();
    // 6 s in one piece at 4320 rows: what macOS stops
    const auto even = draw(4320, 0.0, t, 0.3, [](std::uint32_t) { return 6000.0 / 4320.0; });
    CHECK(even.covered == 4320);
    CHECK(even.contiguous);
    CHECK(even.aligned);
    CHECK(even.longest < t.sliceAboveMs);
    CHECK(even.whole > 5000.0);
    CHECK(even.whole < 6500.0);
    // the second frame knows the rows
    const auto again = draw(4320, even.peakRow, t, 0.3, [](std::uint32_t) { return 6000.0 / 4320.0; });
    CHECK(again.longest < 1.3 * t.targetMs);
    // rows that turn dear half way down: at most one band of the old size into them
    const auto cliff = draw(4320, 0.0, t, 0.3, [](std::uint32_t y) { return y < 2000 ? 0.05 : 1.5; });
    CHECK(cliff.covered == 4320);
    CHECK(cliff.longest < 400.0); // what has been stopped here
}

TEST_CASE("A cheap pass is not cut, and an unmeasured one costs a thin band to find out", "[gpu][slices][adr3274]") {
    const SliceTuning t = SliceTuning::render();
    const auto cheap = draw(1080, 0.0, t, 0.2, [](std::uint32_t) { return 2.0 / 1080.0; }, RowCost::Even);
    CHECK(cheap.covered == 1080);
    CHECK(cheap.bands == 1);

    SliceBook book;
    CHECK(book.decide("p", 1920, 1080, t) == SliceBook::How::Probe);
    CHECK(book.decide("p", 128, 128, t) == SliceBook::How::Whole); // too small to be worth a wait
    book.learnWhole("p", 1920.0 * 1080.0, 12.0);
    CHECK(book.decide("p", 1920, 1080, t) == SliceBook::How::Whole);
    // the same pass at sixteen times the pixels is not a pass that is known to be cheap
    CHECK(book.decide("p", 7680, 4320, t) == SliceBook::How::Bands);
    CHECK(*book.predict("p", 7680.0 * 4320.0) == Catch::Approx(192.0));
}

TEST_CASE("A pass's cost rises at once and falls slowly", "[gpu][slices][adr3274]") {
    SliceBook book;
    const double px = 1920.0 * 1080.0;
    book.learnWhole("p", px, 10.0);
    book.learnWhole("p", px, 80.0);
    CHECK(*book.predict("p", px) == Catch::Approx(80.0));
    book.learnWhole("p", px, 10.0);
    CHECK(*book.predict("p", px) == Catch::Approx(59.0));
    // one label over several sizes: a blur's small level does not speak for its large one
    book.learnWhole("p", px / 16.0, 0.1);
    CHECK(*book.predict("p", px) == Catch::Approx(59.0));
    // bands were measured on an idle queue: taken as they are
    book.learnBands("p", px, 20.0, 0.02, 1920.0);
    CHECK(*book.predict("p", px) == Catch::Approx(20.0));
    CHECK(book.peakRowMs("p", 3840, 540) == Catch::Approx(0.04));
}

TEST_CASE("A small pass does not make a large one of the same name look dear", "[gpu][slices][adr3274]") {
    // The levels of a glow share one name. The clock charges a pass with whatever overlapped it, so the smallest level can
    // read a tenth of a millisecond for a few pixels. Scaled up to the first level that was seconds, and the live window
    // waited 10 ms for the GPU to cut a pass of 0.05 ms.
    const SliceTuning live = SliceTuning::live();
    SliceBook book;
    book.learnWhole("glow", 272.0 * 153.0, 0.05);
    book.learnWhole("glow", 136.0 * 76.0, 0.03);
    book.learnWhole("glow", 4.0 * 2.0, 0.1);
    CHECK(book.decide("glow", 272, 153, live) == SliceBook::How::Whole);
    CHECK(*book.predict("glow", 272.0 * 153.0) == Catch::Approx(0.05));
    // the order the frame draws them in says nothing: the way back up ends on the large ones
    book.learnWhole("glow", 136.0 * 76.0, 0.03);
    book.learnWhole("glow", 272.0 * 153.0, 0.06);
    CHECK(*book.predict("glow", 272.0 * 153.0) == Catch::Approx(0.06));
}

TEST_CASE("A pass that is dear at its own size stays dear whatever its other sizes cost", "[gpu][slices][adr3274]") {
    const SliceTuning t = SliceTuning::render();
    SliceBook book;
    book.learnWhole("p", 1920.0 * 1080.0, 1.0);
    book.learnWhole("p", 480.0 * 270.0, 200.0);
    CHECK(book.decide("p", 480, 270, t) == SliceBook::How::Bands);
    // a size nobody has drawn: the dearer of what its neighbours say
    CHECK(book.decide("p", 960, 540, t) == SliceBook::How::Bands);
    book.learnWhole("p", 1920.0 * 1080.0, 60.0);
    CHECK(book.decide("p", 3840, 2160, t) == SliceBook::How::Bands);
}

TEST_CASE("A size never drawn is not taken to be cheap", "[gpu][slices][adr3274]") {
    using How = SliceBook::How;
    const SliceTuning t = SliceTuning::render();
    SliceBook book;
    book.learnWhole("p", 960.0 * 540.0, 0.3);
    REQUIRE(book.decide("p", 960, 540, t) == How::Whole);
    // a render begun at 1080p after a small preview, a jump to 4K and to 8K: a thin band first, however cheap the small one was
    for (const auto& [w, h] : {std::pair{1920u, 1080u}, std::pair{3840u, 2160u}, std::pair{7680u, 4320u}}) {
        CAPTURE(w, h);
        CHECK(book.decide("p", w, h, t) == How::Probe);
    }
    // ... and it stays so until that size itself was measured: another size's time does not end it
    book.learnWhole("p", 1920.0 * 1080.0, 1.2);
    CHECK(book.decide("p", 1920, 1080, t) == How::Whole);
    CHECK(book.decide("p", 3840, 2160, t) == How::Probe);
    // a stamp the driver never wrote reads 0 ms and measures nothing
    book.learnWhole("p", 3840.0 * 2160.0, 0.0);
    CHECK(book.decide("p", 3840, 2160, t) == How::Probe);
    book.learnBands("p", 3840.0 * 2160.0, 700.0, 0.4, 3840.0);
    CHECK(book.decide("p", 3840, 2160, t) == How::Bands);
    // back at the small size, and smaller than any: nothing dear is hidden by the cheap ones
    CHECK(book.decide("p", 1920, 1080, t) == How::Whole);
    CHECK(book.decide("p", 2700, 1500, t) == How::Bands);
    CHECK(book.decide("p", 480, 270, t) == How::Probe);

    // The live window's scale moves in mid-show and each wait there is 11 ms: a new size is drawn whole only where four
    // times the expected cost would still not be cut.
    const SliceTuning live = SliceTuning::live();
    SliceBook show;
    show.learnWhole("cheap", 1280.0 * 720.0, 2.0);
    show.learnWhole("fair", 1280.0 * 720.0, 12.0);
    CHECK(show.decide("cheap", 1920, 1080, live) == How::Whole);
    CHECK(show.decide("fair", 1920, 1080, live) == How::Probe);
    CHECK(show.decide("cheap", 3840, 2160, live.underPressure()) == How::Probe);
    CHECK(show.decide("new", 1920, 1080, live) == How::Probe);
}

TEST_CASE("Work that is the same in every band is not paid many times over", "[gpu][slices][adr3274]") {
    // 60 ms of vertex work under 200 ms of pixels: small bands would redo the vertices without end
    const SliceTuning t = SliceTuning::render();
    const auto d = draw(2160, 0.0, t, 60.0, [](std::uint32_t) { return 200.0 / 2160.0; });
    CHECK(d.covered == 2160);
    CHECK(d.longest < t.sliceAboveMs);
    CHECK(d.bands < 20);
    // ... and fewer once its rows are known
    CHECK(draw(2160, d.peakRow, t, 60.0, [](std::uint32_t) { return 200.0 / 2160.0; }).bands < 10);
}

TEST_CASE("A pass that cannot be cut is said to be so", "[gpu][slices][adr3274]") {
    const SliceTuning t = SliceTuning::render();
    const auto d = draw(1080, 0.0, t, 1500.0, [](std::uint32_t) { return 0.1; });
    CHECK(d.stuck);
    CHECK(d.bands == 1);
    CHECK_FALSE(draw(1080, 0.0, t, 300.0, [](std::uint32_t) { return 0.1; }).stuck);
}

TEST_CASE("The live window cuts only what would hold the display up", "[gpu][slices][adr3274]") {
    const SliceTuning live = SliceTuning::live();
    SliceBook book;
    book.learnWhole("scene", 2.0e6, 60.0);
    CHECK(book.decide("scene", 2000, 1000, live) == SliceBook::How::Whole);
    CHECK(book.decide("scene", 2000, 1000, live.underPressure()) == SliceBook::How::Bands);
    CHECK(book.decide("scene", 2000, 1000, SliceTuning::render()) == SliceBook::How::Whole);
    book.learnWhole("scene", 2.0e6, 120.0);
    CHECK(book.decide("scene", 2000, 1000, live) == SliceBook::How::Bands);
    CHECK(book.decide("scene", 2000, 1000, SliceTuning::render()) == SliceBook::How::Whole);
    CHECK(book.decide("scene", 2000, 1000, SliceTuning::render().underPressure()) == SliceBook::How::Bands);
    // a waited submission takes 11 ms there whatever it holds: that is not the pass's cost
    const auto d = draw(1200, 0.0, live, 11.0, [](std::uint32_t) { return 2.0 / 1200.0; }, RowCost::Even);
    CHECK(d.bands == 1);
    CHECK(d.whole < 90.0);
}

TEST_CASE("Empty rows say nothing about the rows below them", "[gpu][slices][adr3367]") {
    // sky over something heavy: 42% of the picture is free, and 600 ms are in the rest
    for (const SliceTuning& t : {SliceTuning::render(), SliceTuning::live()}) {
        const double wait = t.waitMs > 5.0 ? t.waitMs : 0.3;
        for (const std::uint32_t height : {540u, 1080u, 2160u, 4320u}) {
            CAPTURE(height, wait);
            const auto row = [height](std::uint32_t y) { return y < 0.42 * height ? 0.0 : 600.0 / (0.58 * height); };
            const auto first = draw(height, 0.0, t, wait, row);
            CHECK(first.covered == height);
            CHECK(first.contiguous);
            CHECK(first.aligned);
            CHECK(first.longest < 170.0); // pieces have been stopped from 400 ms (ADR-3274)
            CHECK(first.whole > 500.0); // learned as dear, so the next frame cuts it too
            // the next frame knows its dearest row, and the sky does not make it forget
            const auto next = draw(height, first.peakRow, t, wait, row);
            CHECK(next.covered == height);
            CHECK(next.longest < 170.0);
            CHECK(next.bands <= 26); // the live window's 60 ms is one 32-row step of these rows at 1080
        }
    }
    // 360 rows, the size the march was at: a band is 32 rows or more, so 64 heavy ones are the least to hope for
    const auto small = draw(360, 0.0, SliceTuning::render(), 0.3, [](std::uint32_t y) { return y < 150 ? 0.0 : 600.0 / 210.0; });
    CHECK(small.longest < 200.0);
}

TEST_CASE("A frame of cheap passes gains its pieces once, and none after", "[gpu][slices][adr3367]") {
    // The passes of a plain 1080p frame at the realtime tier. No single one is over 9 ms.
    struct Pass {
        const char* label;
        std::uint32_t width, height;
        double ms;
        RowCost rows;
    };
    const std::vector<Pass> frame = {
        {"shadow", 2048, 2048, 1.5, RowCost::Uneven},     {"depth-prepass", 1920, 1080, 1.0, RowCost::Uneven},
        {"linear-depth", 1920, 1080, 0.2, RowCost::Even}, {"ao", 960, 540, 1.0, RowCost::Uneven},
        {"scene", 1920, 1080, 9.0, RowCost::Uneven},      {"volume-march", 960, 540, 4.0, RowCost::Uneven},
        {"volume-composite", 1920, 1080, 0.4, RowCost::Even}, {"post/bloom", 960, 540, 0.4, RowCost::Even},
        {"post/lens", 1920, 1080, 0.4, RowCost::Even},    {"tonemap", 1920, 1080, 0.3, RowCost::Even},
    };
    const SliceTuning t = SliceTuning::render();
    SliceBook book;
    // Waited pieces: one before each pass that is cut, and one a band.
    const auto pieces = [&] {
        std::uint32_t n = 0;
        for (const Pass& p : frame) {
            if (book.decide(p.label, p.width, p.height, t) == SliceBook::How::Whole) {
                continue;
            }
            const Drawn d = draw(p.height, book.peakRowMs(p.label, p.width, p.height), t, 0.3,
                                 [&](std::uint32_t) { return p.ms / p.height; }, p.rows);
            n += 1 + d.bands;
            book.learnBands(p.label, static_cast<double>(p.width) * p.height, d.whole, d.peakRow, p.width);
        }
        return n;
    };
    const std::uint32_t first = pieces();
    CAPTURE(first);
    CHECK(first <= 85); // 81: a sixteenth of each uneven pass at a time. It was 20 before ADR-3367
    CHECK(pieces() == 0); // every frame after the first, as before
    CHECK(pieces() == 0);
}
