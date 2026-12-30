// ADR-3378: the compositor's deadline, learned from when pictures were finished and when they were shown.
//
// The display here is a model of what was measured: a picture goes up at the first refresh at least `limitMs` after the
// GPU finished it, never at the same refresh as the one before. The GPU times are a real scene's, from a show at 30 fps
// on a 60 Hz display: two groups, about 9 and 16 ms, which no fixed margin serves at every limit.

#include "app/interactive_resolution.hpp"
#include "app/present_limit.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <deque>
#include <optional>

using namespace avgen;

namespace {

constexpr double kRefresh = 1000.0 / 60.0;

constexpr std::array kGpuMs = {
    9.2, 9.4, 13.1, 14.2, 15.6, 18.7, 16.3, 16.1, 16.2, 16.1, 16.1, 18.5, 16.1, 16.1, 16.8, 16.4,
    16.9, 17.3, 16.3, 16.5, 17.9, 17.2, 16.6, 17.4, 16.3, 16.8, 16.9, 18.1, 14.1, 7.7, 7.9, 10.1,
    9.3, 11.9, 14.0, 20.3, 8.0, 8.4, 9.2, 9.4, 10.9, 14.3, 16.3, 19.7, 18.3, 18.0, 17.8, 16.2,
    18.4, 15.1, 8.1, 9.2, 9.2, 10.5, 12.0, 14.2, 16.8, 14.6, 9.0, 7.9, 9.6, 10.5, 13.1, 12.2,
    19.0, 15.1, 10.3, 8.2, 9.8, 10.3, 10.8, 17.7, 15.8, 18.1, 18.2, 15.0, 8.4, 8.4, 9.7, 10.6,
    11.0, 14.6, 17.1, 16.7, 8.5, 8.1, 9.1, 10.0, 11.2, 13.0, 17.7, 15.5, 9.0, 8.9, 9.5, 10.0,
    12.2, 14.0, 19.8, 18.1, 17.8, 16.5, 8.5, 8.5, 9.7, 9.8, 12.6, 14.2, 20.7, 15.1, 8.4, 9.3,
    10.1, 10.5, 11.1, 16.1, 18.2, 15.3, 9.8, 8.6, 9.8, 11.0, 13.8, 15.2, 19.4, 19.0, 16.7, 8.1,
    9.0, 10.0, 11.9, 12.0, 15.2, 19.7, 15.6, 8.2, 8.7, 10.4, 9.5, 11.0, 17.3, 16.5, 17.0, 16.2,
    8.6, 8.2, 9.3, 13.3, 11.5, 14.8, 19.7, 16.9, 14.9, 8.3, 8.2, 9.9, 10.6, 11.2, 14.2, 16.5,
    15.1, 10.9, 8.8, 9.0, 9.3, 11.0, 15.0, 17.6, 14.6, 7.8, 8.9, 8.9, 9.7, 12.7, 15.5, 16.2,
    15.0, 9.9, 8.3, 9.1, 10.2, 10.9, 12.8, 16.4, 14.9, 7.7, 7.9, 10.6, 11.9, 11.1, 13.8, 15.8,
    16.5, 16.0, 13.6, 7.8, 7.6, 8.5, 8.8, 10.5, 14.1, 15.8, 14.7, 8.4, 7.4, 8.0, 8.9, 10.0,
    12.5, 16.3, 18.1, 16.6, 16.5, 18.7, 17.5, 20.5, 15.3, 16.0, 17.8, 18.6, 17.9, 19.6, 16.4, 17.2,
    16.0, 19.6, 14.3, 7.7, 7.0, 9.4, 8.5, 10.7, 11.1, 14.7, 7.2, 8.6, 9.7, 8.3, 10.3, 11.7,
};

struct Show {
    double even = 0.0;     // of the pictures after the first 10 s, how many were up for exactly their two refreshes, %
    double delayMs = 0.0;  // start -> on the display, mean
    double limitMs = 0.0;  // what was learned
    double highestMs = 0.0;
};

struct Display {
    double limitMs = 2.0;
    bool says = true;          // it reports when a picture was shown
    int hiccupEvery = 0;       // every n-th picture is a refresh late for no reason of ours
};

// 100 s of a show, through the real pacing. `fixedRoomMs` replaces what is learned.
Show play(const Display& display, double phaseMs, std::optional<double> fixedRoomMs = std::nullopt) {
    app::LiveLeadEstimate lead;
    app::PresentLimit limit;
    struct Late {
        std::uint64_t frame;
        double at;
    };
    std::deque<Late> ends, shows;
    double start = 1.0e8 * kRefresh + phaseMs; // days of uptime: the clock's real size
    double lastRefresh = 0.0;
    Show out;
    int counted = 0, even = 0;
    constexpr int kFrames = 3000, kSettle = 300;
    for (int i = 0; i < kFrames; ++i) {
        const auto frame = static_cast<std::uint64_t>(i) + 1;
        const double submit = 4.0 + 0.6 * std::fmod(static_cast<double>(i) * 0.618, 1.0);
        const double gpu = kGpuMs[static_cast<std::size_t>(i) % kGpuMs.size()];
        const double end = start + submit + gpu;
        double refresh = std::max(std::ceil((end + display.limitMs) / kRefresh), lastRefresh + 1.0);
        if (display.hiccupEvery > 0 && i % display.hiccupEvery == display.hiccupEvery - 1) {
            refresh += 1.0;
        }
        if (i > kSettle) {
            ++counted;
            even += refresh - lastRefresh == 2.0 ? 1 : 0;
            out.delayMs += refresh * kRefresh - start;
        }
        lastRefresh = refresh;
        // Told as the program is: the picture at once, the GPU's time two frames later, the display's time three.
        limit.drew(frame, frame + 7, start + submit);
        ends.push_back({frame, gpu});
        shows.push_back({frame + 7, refresh * kRefresh});
        if (ends.size() > 2) {
            limit.finished(ends.front().frame, ends.front().at);
            ends.pop_front();
        }
        if (shows.size() > 3) {
            if (display.says) {
                limit.shown(shows.front().frame, shows.front().at, kRefresh);
            }
            shows.pop_front();
        }
        out.highestMs = std::max(out.highestMs, limit.limitMs());
        lead.add(submit, gpu);
        start += 2.0 * kRefresh;
        if (lead.ready()) {
            start += app::liveVsyncShiftMs(start, lead.leadMs() + fixedRoomMs.value_or(limit.roomMs()),
                                           1.0e8 * kRefresh, kRefresh, 0.5);
        }
    }
    out.even = 100.0 * even / counted;
    out.delayMs /= counted;
    out.limitMs = limit.limitMs();
    return out;
}

// One picture at a time, every other refresh, finished `aheadMs` before the refresh it was shown at.
void feed(app::PresentLimit& limit, std::uint64_t& n, double aheadMs, int times = 1) {
    for (int i = 0; i < times; ++i) {
        ++n;
        const double shown = 1.0e6 + static_cast<double>(n) * 2.0 * kRefresh;
        limit.drew(n, n, shown - aheadMs - 10.0);
        limit.finished(n, 10.0);
        limit.shown(n, shown, kRefresh);
    }
}

} // namespace

TEST_CASE("a show is even whatever the display's own deadline is", "[pacing][live-quality][adr3378]") {
    for (const double limitMs : {0.0, 2.0, 5.0, 9.0, 12.0}) {
        for (const double phaseMs : {0.0, 4.0, 8.0, 12.0}) {
            CAPTURE(limitMs, phaseMs);
            const Show show = play({.limitMs = limitMs}, phaseMs);
            CHECK(show.even >= 97.0);
            CHECK(show.limitMs <= limitMs + 0.01);
            CHECK(show.limitMs >= limitMs - 3.0);
        }
    }
}

TEST_CASE("no fixed room is right for both a short and a long deadline, which is why it is learned",
          "[pacing][live-quality][adr3378]") {
    // The paired arm: the same display and frames, with the margin as it was and with 11 ms more.
    CHECK(play({.limitMs = 9.0}, 4.0, 0.0).even < 95.0);
    CHECK(play({.limitMs = 9.0}, 4.0, 11.0).even > 97.0);
    CHECK(play({.limitMs = 2.0}, 4.0, 11.0).even < 95.0);
}

TEST_CASE("learning the deadline delays the pictures by no more than a few milliseconds",
          "[pacing][live-quality][adr3378]") {
    for (const double limitMs : {0.0, 2.0, 5.0, 9.0, 12.0}) {
        CAPTURE(limitMs);
        CHECK(play({.limitMs = limitMs}, 8.0).delayMs < play({.limitMs = limitMs}, 8.0, 0.0).delayMs + 3.0);
    }
}

TEST_CASE("without display times the pace is what it was", "[pacing][live-quality][adr3378]") {
    const Display silent{.limitMs = 9.0, .says = false};
    const Show learned = play(silent, 4.0);
    const Show before = play(silent, 4.0, 0.0);
    CHECK(learned.even == before.even);
    CHECK(learned.delayMs == before.delayMs);
    CHECK(learned.highestMs == 0.0);
}

TEST_CASE("pictures the system holds up now and then do not raise the deadline", "[pacing][live-quality][adr3378]") {
    // One in a hundred a refresh late: about the ten seconds' worth of a busy Mac.
    const Show show = play({.limitMs = 2.0, .hiccupEvery = 100}, 4.0);
    CHECK(show.limitMs <= 3.0);
    CHECK(show.even >= 95.0);
}

TEST_CASE("the deadline rises only on late pictures, and is forgotten with the window", "[pacing][live-quality][adr3378]") {
    app::PresentLimit limit;
    std::uint64_t n = 0;
    feed(limit, n, 12.0, 40);
    CHECK_FALSE(limit.ready());
    CHECK(limit.roomMs() == 0.0);
    feed(limit, n, 12.0, 60);
    // All in time, 12 ms ahead: that is no proof that 12 are needed.
    CHECK(limit.ready());
    CHECK(limit.limitMs() == 0.0);
    CHECK(limit.roomMs() == app::PresentLimit::kMarginMs);
    // Finished 7 ms before a refresh and shown at the next.
    feed(limit, n, kRefresh + 7.0, 3);
    feed(limit, n, 12.0, 15);
    CHECK(limit.limitMs() == 0.0); // three may be chance
    feed(limit, n, kRefresh + 7.0, 6);
    feed(limit, n, 12.0, 15);
    CHECK(limit.limitMs() == Catch::Approx(7.0).margin(0.01));
    CHECK(limit.roomMs() == Catch::Approx(7.0 + app::PresentLimit::kMarginMs).margin(0.01));
    limit.reset();
    CHECK_FALSE(limit.ready());
    CHECK(limit.roomMs() == 0.0);
}

TEST_CASE("a picture that waited for the one before it, or was never shown, proves no deadline",
          "[pacing][live-quality][adr3378]") {
    app::PresentLimit limit;
    // One picture every refresh, each finished a refresh and 7 ms ahead: queued.
    for (std::uint64_t n = 1; n <= 300; ++n) {
        const double shown = 1.0e6 + static_cast<double>(n) * kRefresh;
        limit.drew(n, n, shown - kRefresh - 17.0);
        limit.finished(n, 10.0);
        limit.shown(n, shown, kRefresh);
    }
    CHECK_FALSE(limit.ready());
    CHECK(limit.roomMs() == 0.0);
    for (std::uint64_t n = 301; n <= 600; ++n) {
        limit.drew(n, n, 1.0e6 + static_cast<double>(n) * kRefresh);
        limit.finished(n, 10.0);
        limit.shown(n, 0.0, kRefresh);
    }
    CHECK_FALSE(limit.ready());
    // The paired arm: the same waits with a refresh between the pictures do.
    std::uint64_t n = 1000;
    feed(limit, n, kRefresh + 7.0, 100);
    CHECK(limit.limitMs() == Catch::Approx(7.0).margin(0.01));
}
