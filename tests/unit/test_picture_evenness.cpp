// ADR-3364: how evenly the pictures of a show were on the display, from the times the display gives.
#include "app/picture_evenness.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace avgen;
using Catch::Approx;

namespace {
constexpr double kRefresh = 1000.0 / 60.0;
constexpr double kTurn = 2.0 * kRefresh; // 30 pictures a second on a 60 Hz display

// The times of pictures that were each up for this many refreshes, after a first one at `from`.
std::vector<double> held(const std::vector<int>& refreshes, double from = 100.0) {
    std::vector<double> times{from};
    for (const int n : refreshes) {
        times.push_back(times.back() + n * kRefresh / 1000.0);
    }
    return times;
}
} // namespace

TEST_CASE("pictures up for one and three refreshes in turn are uneven though none is missing", "[pictures][adr3364]") {
    app::PictureEvenness even;
    even.shown(held(std::vector<int>(100, 2)), kTurn, kRefresh);
    CHECK(even.total().pictures == 100);
    CHECK(even.total().evenPercent() == Approx(100.0));
    CHECK(even.total().longestMs == Approx(kTurn));

    app::PictureEvenness judder; // the same 100 pictures in the same time
    std::vector<int> pattern;
    for (int i = 0; i < 50; ++i) {
        pattern.push_back(3);
        pattern.push_back(1);
    }
    judder.shown(held(pattern), kTurn, kRefresh);
    CHECK(judder.total().pictures == 100);
    CHECK(judder.total().seconds == Approx(even.total().seconds));
    CHECK(judder.total().tooLong == 50);
    CHECK(judder.total().tooShort == 50);
    CHECK(judder.total().missed == 0);
    CHECK(judder.total().evenPercent() == Approx(0.0).margin(1e-9));
}

TEST_CASE("a turn with no new picture is missed, and the longest wait is kept", "[pictures][adr3364]") {
    app::PictureEvenness e;
    e.shown(held({2, 2, 4, 2, 14, 2}), kTurn, kRefresh); // 67 ms: one missed; 233 ms: seven turns
    CHECK(e.total().pictures == 6);
    CHECK(e.total().tooLong == 2);
    CHECK(e.total().missed == 1 + 6);
    CHECK(e.total().longestMs == Approx(7.0 * kTurn));
}

TEST_CASE("the times may arrive in pieces, and one never shown is not a picture", "[pictures][adr3364]") {
    app::PictureEvenness e;
    const std::vector<double> times = held({2, 2, 2, 2});
    for (const double t : times) {
        e.shown(std::vector<double>{t}, kTurn, kRefresh);
        e.shown({}, kTurn, kRefresh);
    }
    CHECK(e.total().pictures == 4);
    CHECK(e.total().evenPercent() == Approx(100.0));

    // The window is covered for a minute: its pictures are never shown, and the minute is not one long picture.
    e.shown(std::vector<double>(1800, 0.0), kTurn, kRefresh);
    e.shown(held({2, 2}, times.back() + 60.0), kTurn, kRefresh);
    CHECK(e.total().pictures == 6);
    CHECK(e.total().missed == 0);
    // One picture replaced before it was seen is a real gap.
    e.shown(std::vector<double>{0.0}, kTurn, kRefresh);
    e.shown(std::vector<double>{times.back() + 60.0 + 8 * kRefresh / 1000.0}, kTurn, kRefresh);
    CHECK(e.total().pictures == 7);
    CHECK(e.total().missed == 1);
}

TEST_CASE("no times is said to be a covered window, a silent system or a window that cannot be asked", "[pictures][adr3364]") {
    app::PictureReport r;
    CHECK(r.times() == app::PictureTimes::Waiting);
    r.handover = {true, false, 60, 0, 0}; // handed over, and no word
    CHECK(r.times() == app::PictureTimes::Silent);
    r.handover = {false, false, 0, 0, 0};
    CHECK(r.times() == app::PictureTimes::Unsupported);

    // The system reports, and every picture was never shown.
    app::PictureEvenness e;
    e.shown(std::vector<double>(20, 0.0), kTurn, kRefresh);
    r.handover = {true, false, 60, 20, 20};
    r.neverShownInARow = e.neverShownInARow();
    CHECK(r.times() == app::PictureTimes::Covered);
    // It was measured until it was covered: the last numbers are no longer the window's.
    r.measured = true;
    CHECK(r.times() == app::PictureTimes::Covered);
    e.shown(held({2}), kTurn, kRefresh);
    r.neverShownInARow = e.neverShownInARow();
    CHECK(r.times() == app::PictureTimes::Measured);
    CHECK(std::string(r.whyNot()).empty());
    r.handover.covered = true; // the system's own word, before any picture is late
    CHECK(r.times() == app::PictureTimes::Covered);
}

TEST_CASE("the recent count forgets, the total does not, and a new window starts again", "[pictures][adr3364]") {
    app::PictureEvenness e;
    e.shown(held({3, 1, 3, 1}), kTurn, kRefresh);
    e.shown(held(std::vector<int>(600, 2), 100.0 + 8 * kRefresh / 1000.0), kTurn, kRefresh); // 20 s of even ones
    CHECK(e.total().tooLong == 2);
    CHECK(e.recent().tooLong == 0);
    CHECK(e.recent().evenPercent() == Approx(100.0));
    CHECK(e.recent().seconds == Approx(app::PictureEvenness::kRecentSeconds).margin(0.1));
    e.begin();
    CHECK(e.total().pictures == 0);
    e.shown(std::vector<double>{500.0}, kTurn, kRefresh); // not measured from the old window's last picture
    CHECK(e.total().pictures == 0);
}

TEST_CASE("with no frame cap a turn is the usual time between pictures", "[pictures][adr3364]") {
    app::PictureEvenness e;
    std::vector<int> pattern(60, 2);
    pattern.push_back(3);
    pattern.push_back(1);
    e.shown(held(pattern), 0.0, kRefresh);
    CHECK(e.turnMs() == Approx(kTurn));
    CHECK(e.total().tooLong == 1);
    CHECK(e.total().tooShort == 1);
}
