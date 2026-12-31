// ADR-3296: filmed footage -- decoding, finding the person, the split into actions, and the reader that turns a clip into
// motion. The person in every picture here is drawn by this file; the reader is a small script in the reader's place, so
// nothing of GEM-X and no film of anybody is needed.

#include "ai/agent_roles.hpp"
#include "ai/tool_api.hpp"
#include "api/footage_tools.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "assets/video_writer.hpp"
#include "core/hash.hpp"
#include "footage/footage.hpp"
#include "footage/reader.hpp"
#include "footage/reader_install.hpp"
#include "footage/split.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <regex>
#include <sstream>
#include <thread>

using namespace avgen;
using namespace avgen::footage;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_footage_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

struct Canvas {
    std::uint32_t w, h;
    std::vector<std::uint8_t> px;
    Canvas(std::uint32_t w_, std::uint32_t h_) : w(w_), h(h_), px(std::size_t{w_} * h_ * 4, 255) {}
    using Colour = std::array<std::uint8_t, 3>;
    void set(int x, int y, Colour c) {
        if (x >= 0 && y >= 0 && x < static_cast<int>(w) && y < static_cast<int>(h)) {
            std::memcpy(&px[(std::size_t(y) * w + std::size_t(x)) * 4], c.data(), 3);
        }
    }
    void box(double x0, double y0, double x1, double y1, Colour c) {
        for (int y = int(y0); y < int(y1); ++y) {
            for (int x = int(x0); x < int(x1); ++x) {
                set(x, y, c);
            }
        }
    }
    void limb(double x0, double y0, double x1, double y1, double wide, Colour c) { // a line with round ends
        const double r = wide / 2.0;
        const double len = std::max(1e-6, (x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0));
        for (int y = int(std::min(y0, y1) - r); y <= int(std::max(y0, y1) + r); ++y) {
            for (int x = int(std::min(x0, x1) - r); x <= int(std::max(x0, x1) + r); ++x) {
                const double t = std::clamp(((x - x0) * (x1 - x0) + (y - y0) * (y1 - y0)) / len, 0.0, 1.0);
                if (std::hypot(x - x0 - t * (x1 - x0), y - y0 - t * (y1 - y0)) <= r) {
                    set(x, y, c);
                }
            }
        }
    }
};

// A drawn person, `raise` 0..1 how far the arms go up, standing at (cx, down) in a 360 x 640 picture.
void drawPerson(Canvas& c, double cx, double down, double raise) {
    const Canvas::Colour skin{214, 160, 130}, shirt{40, 70, 140}, trousers{40, 40, 50}, dark{25, 20, 20};
    for (const double s : {-1.0, 1.0}) {
        c.limb(cx + s * 18, 340 + down, cx + s * 22, 440 + down, 30, trousers);
        c.limb(cx + s * 22, 440 + down, cx + s * 24, 540 + down, 24, trousers);
        c.limb(cx + s * 24, 548 + down, cx + s * 34, 552 + down, 16, dark);
        const double ex = cx + s * (44 + 30 * raise), ey = 260 + down - 40 * raise;
        c.limb(cx + s * 34, 200 + down, ex, ey, 20, shirt);
        c.limb(ex, ey, cx + s * (50 + 60 * raise), 325 + down - 150 * raise, 16, skin);
    }
    for (const double s : {-1.0, 1.0}) { // round corners: the finder takes a square trunk for a drawing
        c.limb(cx + s * 20, 205 + down, cx + s * 20, 330 + down, 40, shirt);
    }
    c.box(cx - 20, 185 + down, cx + 20, 350 + down, shirt);
    c.limb(cx, 185 + down, cx, 165 + down, 20, skin);
    c.limb(cx, 136 + down, cx, 148 + down, 48, skin);
    for (int y = -27; y < 0; ++y) { // hair, on the upper half
        const double half = 26.0 * std::sqrt(1.0 - (y / 27.0) * (y / 27.0));
        c.box(cx - half, 133 + y + down, cx + half, 134 + y + down, {50, 30, 20});
    }
    for (const double s : {-1.0, 1.0}) {
        c.limb(cx + s * 9, 141 + down, cx + s * 9, 142 + down, 6, dark);
    }
    c.limb(cx - 8, 158 + down, cx + 8, 158 + down, 3, {150, 60, 60});
}

Canvas room(double shift = 0.0) {
    Canvas c(360, 640);
    c.box(0, 0, 360, 640, {196, 190, 180});
    for (int x = -60; x < 420; x += 60) {
        c.box(x + shift, 0, x + 3 + shift, 640, {150, 140, 130});
    }
    c.box(0, 540, 360, 640, {120, 100, 80});
    return c;
}

fs::path film(const fs::path& file, double seconds, const std::function<Canvas(double)>& at, double fps = 30.0) {
    assets::VideoSettings s;
    s.width = 360;
    s.height = 640;
    s.fps = fps;
    s.backend = "native";
    auto w = assets::openVideoWriter(file, s);
    REQUIRE(w.has_value());
    for (int k = 0; k < static_cast<int>(std::lround(seconds * fps)); ++k) {
        REQUIRE((*w)->writeFrame(at(k / fps).px).has_value());
    }
    REQUIRE((*w)->finish().has_value());
    return file;
}

// Still, arms up and down twice, still.
Canvas waving(double t, double down = 0.0) {
    Canvas c = room();
    drawPerson(c, 180, down, t > 2.0 && t < 4.0 ? std::abs(std::sin((t - 2.0) * std::numbers::pi)) : 0.0);
    return c;
}

// The quarter turn a phone writes into the file: the matrix of the track's header, changed in place.
void turn(const fs::path& file, int degrees) {
    std::string bytes = slurp(file);
    const std::size_t at = bytes.find("tkhd");
    REQUIRE(at != std::string::npos);
    REQUIRE(bytes[at + 4] == 0); // version 0
    const auto put = [&](int k, std::int32_t v) {
        for (int b = 0; b < 4; ++b) {
            bytes[at + 44 + std::size_t(k) * 4 + std::size_t(b)] = static_cast<char>((static_cast<std::uint32_t>(v) >> (24 - 8 * b)) & 0xff);
        }
    };
    const std::int32_t one = 1 << 16;
    const std::array<std::int32_t, 4> m = degrees == 90 ? std::array<std::int32_t, 4>{0, one, -one, 0}
                                          : degrees == 180 ? std::array<std::int32_t, 4>{-one, 0, 0, -one}
                                                           : std::array<std::int32_t, 4>{0, -one, one, 0};
    put(0, m[0]);
    put(1, m[1]);
    put(3, m[2]);
    put(4, m[3]);
    put(6, degrees == 90 ? 640 * one : degrees == 180 ? 360 * one : 0);
    put(7, degrees == 270 ? 360 * one : degrees == 180 ? 640 * one : 0);
    std::ofstream(file, std::ios::binary) << bytes;
}

double apart(const Picture& a, const Picture& b) { // the mean difference; a big number when the sizes differ
    if (a.width != b.width || a.height != b.height) {
        return 1000.0;
    }
    double sum = 0.0;
    for (std::size_t i = 0; i < a.rgba.size(); ++i) {
        sum += std::abs(int(a.rgba[i]) - int(b.rgba[i]));
    }
    return sum / static_cast<double>(a.rgba.size());
}

Look standing(double t) {
    Look l;
    l.person.seconds = t;
    l.person.found = true;
    l.person.people = 1;
    l.person.confidence = 0.9;
    l.person.box = {0.35, 0.1, 0.3, 0.8};
    const double x[] = {.5, .5, .5, .55, .45, .57, .43, .58, .42, .53, .47, .53, .47, .53, .47};
    const double y[] = {.15, .22, .5, .23, .23, .36, .36, .48, .48, .5, .5, .68, .68, .86, .86};
    for (std::size_t j = 0; j < kParts; ++j) {
        l.person.joints[j] = {x[j], y[j], 0.9};
    }
    return l;
}
void raise(Look& l, double up) {
    for (const Part p : {Part::WristL, Part::WristR, Part::ElbowL, Part::ElbowR}) {
        l.person.joints[static_cast<std::size_t>(p)].y -= up * (p == Part::WristL || p == Part::WristR ? 0.4 : 0.15);
    }
}

} // namespace

TEST_CASE("the split finds the movements and the rests, says which movements are alike, and where nothing is usable and why", "[footage][split]") {
    std::vector<Look> looks;
    for (int k = 0; k < 200; ++k) { // 20 s: arms up at 3 s and again at 9 s, a jump of the knees at 15 s
        const double t = k / 10.0;
        Look l = standing(t);
        for (const double at : {3.0, 9.0}) {
            if (t >= at && t < at + 2.0) {
                raise(l, std::sin((t - at) / 2.0 * std::numbers::pi));
            }
        }
        if (t >= 15.0 && t < 17.0) {
            for (const Part p : {Part::KneeL, Part::AnkleL}) {
                l.person.joints[static_cast<std::size_t>(p)].y -= 0.3 * std::sin((t - 15.0) / 2.0 * std::numbers::pi);
            }
        }
        looks.push_back(l);
    }
    const Split s = split(looks, 10.0, 0.5625);
    std::vector<Stretch> moves;
    for (const Stretch& q : s.stretches) {
        if (!q.still) {
            moves.push_back(q);
        }
    }
    REQUIRE(moves.size() == 3);
    CHECK(moves[0].from == Approx(2.7).margin(0.35));
    CHECK(moves[0].to == Approx(5.3).margin(0.35));
    CHECK(moves[0].like == std::vector<int>{moves[1].id});
    CHECK(moves[2].like.empty());
    CHECK(s.problems.empty());
    CHECK(s.cuts.empty());

    // The feet leave the picture while the arms are up the second time: that one cannot be used, the first still can.
    std::vector<Look> cropped = looks;
    for (int k = 88; k < 112; ++k) {
        for (const Part p : {Part::AnkleL, Part::AnkleR}) {
            cropped[std::size_t(k)].person.joints[std::size_t(p)].y = 1.02;
        }
    }
    const Split c = split(cropped, 10.0, 0.5625);
    REQUIRE(c.problems.size() == 1);
    CHECK(c.problems[0].why == "the feet are out of the picture");
    int unusable = 0;
    for (const Stretch& q : c.stretches) {
        unusable += q.usable ? 0 : 1;
        CHECK(q.usable == !(q.from < 11.0 && q.to > 9.2 && !q.still));
    }
    CHECK(unusable == 1);

    // A close-up that cuts the head off, while the finder still draws its box up to the edge.
    std::vector<Look> close = looks;
    for (int k = 60; k < 80; ++k) {
        close[std::size_t(k)].person.box.y = 0.007;
        close[std::size_t(k)].person.joints[std::size_t(Part::Neck)].y = 0.01;
    }
    const Split h = split(close, 10.0, 0.5625);
    REQUIRE(h.problems.size() == 1);
    CHECK(h.problems[0].why == "the head is out of the picture");

    // A person is found and none of the joints is: that is not somebody who stands still.
    std::vector<Look> wrapped = looks;
    for (Look& l : wrapped) {
        for (Joint& j : l.person.joints) {
            j.confidence = 0.0;
        }
    }
    const Split w = split(wrapped, 10.0, 0.5625);
    REQUIRE(w.problems.size() == 1);
    CHECK(w.problems[0].why == "the arms and legs cannot be made out");
    CHECK(std::ranges::none_of(w.stretches, &Stretch::usable));

    // A second person, a moving camera and nobody at all are said in words.
    for (int k = 20; k < 40; ++k) {
        looks[std::size_t(k)].person.people = 2;
        looks[std::size_t(k) + 60].camera = 0.05;
        looks[std::size_t(k) + 130].person.found = false;
    }
    std::string all;
    for (const Problem& p : split(looks, 10.0, 0.5625).problems) {
        all += p.why + ";";
    }
    CHECK(all.find("two people") != std::string::npos);
    CHECK(all.find("camera moves") != std::string::npos);
    CHECK(all.find("nobody") != std::string::npos);
}

TEST_CASE("the split says where somebody jumps and where a hand rests on something, and is not fooled by what only looks like it", "[footage][split]") {
    const auto lift = [](Look& l, double by, std::initializer_list<Part> only = {}) { // a share of the picture's height
        for (std::size_t j = 0; j < kParts; ++j) {
            if (only.size() == 0 || std::ranges::find(only, static_cast<Part>(j)) != only.end()) {
                l.person.joints[j].y -= by;
            }
        }
        if (only.size() == 0) {
            l.person.box.y -= by;
        }
    };
    const auto made = [&](const std::function<void(Look&, double)>& change) {
        std::vector<Look> looks;
        for (int k = 0; k < 120; ++k) {
            Look l = standing(k / 10.0);
            change(l, k / 10.0);
            looks.push_back(l);
        }
        Stretch all;
        for (const Stretch& s : split(looks, 10.0, 0.5625).stretches) {
            all.jumps.insert(all.jumps.end(), s.jumps.begin(), s.jumps.end());
            all.touches.insert(all.touches.end(), s.touches.begin(), s.touches.end());
        }
        return all;
    };
    const double tall = standing(0.0).person.box.h;
    const auto flight = [](double t, double from, double to) { return t > from && t < to ? 4.0 * (t - from) * (to - t) / ((to - from) * (to - from)) : 0.0; };

    const Stretch jumps = made([&](Look& l, double t) { lift(l, tall * 0.25 * (flight(t, 4.03, 4.58) + flight(t, 5.0, 5.5))); });
    REQUIRE(jumps.jumps.size() == 2);
    CHECK(jumps.jumps[0].from == Approx(4.03).margin(0.1));
    CHECK(jumps.jumps[0].to == Approx(4.58).margin(0.1));
    CHECK(jumps.jumps[0].height == Approx(0.25).margin(0.08));

    // On the toes for a while; one foot lifted; both feet lifted by somebody who sits; walking away from the camera.
    CHECK(made([&](Look& l, double t) { lift(l, t > 4.0 && t < 4.7 ? tall * 0.05 : 0.0); }).jumps.empty());
    CHECK(made([&](Look& l, double t) { lift(l, tall * 0.3 * flight(t, 4.0, 4.6), {Part::AnkleL, Part::KneeL}); }).jumps.empty());
    CHECK(made([&](Look& l, double t) { lift(l, tall * 0.3 * flight(t, 4.0, 4.6), {Part::AnkleL, Part::KneeL, Part::AnkleR, Part::KneeR}); }).jumps.empty());
    CHECK(made([&](Look& l, double t) { lift(l, tall * 0.05 * std::clamp(t - 4.0, 0.0, 4.0)); }).jumps.empty());

    CHECK(made([](Look&, double) {}).touches.empty()); // arms that hang
    const auto hand = [&](Part on, double dy) {
        return made([=](Look& l, double t) {
            Joint& wrist = l.person.joints[static_cast<std::size_t>(Part::WristL)];
            const Joint& there = l.person.joints[static_cast<std::size_t>(on)];
            if (t > 4.0 && t < 6.0) {
                wrist.x = there.x;
                wrist.y = there.y + dy;
            }
        });
    };
    const Stretch knee = hand(Part::KneeL, 0.0);
    REQUIRE(knee.touches.size() == 1);
    CHECK(knee.touches[0].on == "the hips or legs");
    CHECK(knee.touches[0].from == Approx(4.0).margin(0.25));
    CHECK(knee.touches[0].to == Approx(6.0).margin(0.25));
    CHECK(made([](Look& l, double t) { // hands on the hips, elbows out
              if (t > 4.0 && t < 6.0) {
                  l.person.joints[static_cast<std::size_t>(Part::ElbowL)].x = 0.68;
                  l.person.joints[static_cast<std::size_t>(Part::WristL)].y = 0.45;
              }
          }).touches.size() == 1);
    const Stretch floor = hand(Part::AnkleL, 0.01);
    REQUIRE_FALSE(floor.touches.empty()); // one for each part it goes on in
    for (const Touch& f : floor.touches) {
        CHECK(f.on == "the floor");
    }
    const Stretch face = hand(Part::Nose, 0.02);
    REQUIRE_FALSE(face.touches.empty());
    CHECK(face.touches[0].on == "the face");
}

TEST_CASE("no part of the split goes across a cut in an edited film", "[footage][split]") {
    std::vector<Look> looks;
    for (int k = 0; k < 100; ++k) { // one long movement, cut in the middle
        Look l = standing(k / 10.0);
        raise(l, 0.5 + 0.5 * std::sin(k / 2.0));
        l.change = k == 50 ? 1.1 : 0.2;
        looks.push_back(l);
    }
    const Split s = split(looks, 10.0, 0.5625);
    REQUIRE(s.cuts == std::vector<double>{5.0});
    REQUIRE(s.stretches.size() == 2);
    for (const Stretch& q : s.stretches) {
        CHECK((q.to < 5.0 || q.from >= 5.0));
    }
    // Pictures that all differ a lot are a fast movement, not a cut at every one.
    for (Look& l : looks) {
        l.change = 0.95;
    }
    CHECK(split(looks, 10.0, 0.5625).cuts.empty());
}

TEST_CASE("changed tells a cut from a movement, and cameraShift a moving camera from a moving person", "[footage][split]") {
    const auto picture = [](const Canvas& c) { return greyOf(Picture{0.0, c.w, c.h, c.px}, 160); };
    const Box body{0.3, 0.15, 0.4, 0.75};
    const Grey a = picture(waving(2.4));
    CHECK(changed(a, body, picture(waving(2.5)), body) < 0.5);
    Canvas other = room();
    drawPerson(other, 90, -60, 1.0);
    CHECK(changed(a, body, picture(other), Box{0.05, 0.05, 0.4, 0.75}) > 0.6);
    CHECK(cameraShift(a, body, picture(waving(2.6)), body) == 0.0);
    Canvas moved = room(12.0);
    drawPerson(moved, 180, 0, 0.6);
    CHECK(cameraShift(a, body, picture(moved), body) == Approx(12.0 / 360.0).margin(0.01));
}

#ifdef __APPLE__

TEST_CASE("footage is read upright whichever way the phone was held, at the times that were asked for", "[footage][video]") {
    const fs::path dir = freshDir("upright");
    const fs::path straight = film(dir / "straight.mov", 1.0, [](double t) { return waving(2.0 + t / 2.0); });
    const auto info = inspect(straight);
    REQUIRE(info.has_value());
    CHECK(info->width == 360);
    CHECK(info->height == 640);
    CHECK(info->rotation == 0);
    CHECK(info->seconds == Approx(1.0).margin(0.05));
    CHECK(info->fps == Approx(30.0).margin(0.5));
    CHECK(info->steady);
    for (const int degrees : {90, 180, 270}) {
        INFO(degrees);
        const fs::path turned = dir / ("turned" + std::to_string(degrees) + ".mov");
        fs::copy_file(straight, turned);
        turn(turned, degrees);
        const auto i = inspect(turned);
        REQUIRE(i.has_value());
        CHECK(i->rotation == degrees);
        CHECK(i->width == (degrees == 180 ? 360u : 640u));
        CHECK(i->height == (degrees == 180 ? 640u : 360u));
        // Both ways of reading give the same picture, and it is the turned one.
        const auto one = stills(turned, {0.5}, 640);
        REQUIRE(one.has_value());
        std::vector<Picture> read1;
        const auto n = read(turned, 0.5, 0.6, 30.0, 640, [&](std::size_t, const Picture& p) {
            read1.push_back(p);
            return true;
        });
        REQUIRE(n.has_value());
        REQUIRE_FALSE(read1.empty());
        CHECK(apart(one->front(), read1.front()) < 6.0);
        // By hand: where a corner of the upright film goes.
        const auto flat = stills(straight, {0.5}, 640);
        REQUIRE(flat.has_value());
        Picture want{0.0, i->width, i->height, std::vector<std::uint8_t>(flat->front().rgba.size())};
        for (std::uint32_t y = 0; y < 640; ++y) {
            for (std::uint32_t x = 0; x < 360; ++x) {
                const std::uint32_t u = degrees == 90 ? 639 - y : degrees == 180 ? 359 - x : y;
                const std::uint32_t v = degrees == 90 ? x : degrees == 180 ? 639 - y : 359 - x;
                std::memcpy(&want.rgba[(std::size_t{v} * want.width + u) * 4], &flat->front().rgba[(std::size_t{y} * 360 + x) * 4], 4);
            }
        }
        CHECK(apart(want, one->front()) < 6.0);
    }
    // At another rate: picture k is the one on screen at from + k / rate.
    const fs::path clock = film(dir / "clock.mp4", 2.0, [](double t) {
        Canvas c(360, 640);
        const auto v = static_cast<std::uint8_t>(20 + t * 100.0);
        c.box(0, 0, 360, 640, {v, v, v});
        return c;
    });
    std::vector<double> seen;
    const auto n = read(clock, 0.5, 1.5, 12.0, 160, [&](std::size_t, const Picture& p) {
        CHECK(std::max(p.width, p.height) <= 160);
        seen.push_back((p.rgba[(std::size_t{p.height / 2} * p.width + p.width / 2) * 4] - 20.0) / 100.0);
        return true;
    });
    REQUIRE(n.has_value());
    CHECK(*n == 12);
    for (std::size_t k = 0; k < seen.size(); ++k) {
        CHECK(seen[k] == Approx(0.5 + double(k) / 12.0).margin(0.06));
    }
    fs::remove_all(dir);
}

namespace {
// The decoder failing part way, as it did on a hosted CI runner (ADR-3381). Put back on the way out.
struct FailingReaders {
    FailingReaders(std::size_t afterSamples, int times) { failReadersForTest(afterSamples, times); }
    ~FailingReaders() { failReadersForTest(0, 0); }
};
} // namespace

TEST_CASE("a video whose decoder fails part way is read on from there, every picture once and the right one",
          "[footage][video][adr3381]") {
    const fs::path dir = freshDir("decoder");
    const fs::path clock = film(dir / "clock.mp4", 6.0, [](double t) {
        Canvas c(360, 640);
        const auto v = static_cast<std::uint8_t>(std::lround(20.0 + 200.0 * t / 6.0));
        c.box(0, 0, 360, 640, {v, v, v});
        return c;
    });
    std::vector<double> at;
    std::vector<int> bright;
    const auto take = [&](std::size_t k, const Picture& p) {
        CHECK(k == at.size());
        at.push_back(p.seconds);
        bright.push_back(p.rgba[(std::size_t{p.height / 2} * p.width + p.width / 2) * 4]);
        return true;
    };
    const auto whole = read(clock, 0.0, 6.0, 10.0, 320, take);
    REQUIRE(whole.has_value());
    const std::vector<int> expected = bright;
    REQUIRE(expected.size() == 60);
    for (const int times : {1, 3}) {
        at.clear();
        bright.clear();
        const FailingReaders failing(50, times);
        const auto again = read(clock, 0.0, 6.0, 10.0, 320, take);
        INFO(times << " failures: " << (again ? std::string() : again.error().message));
        REQUIRE(again.has_value());
        CHECK(*again == 60);
        CHECK(bright == expected);
    }
    fs::remove_all(dir);
}

TEST_CASE("a decoder that fails every time is given up on, and says where and why", "[footage][video][adr3381]") {
    const fs::path dir = freshDir("decoder-dead");
    const fs::path clip = film(dir / "clip.mp4", 2.0, [](double t) { return waving(t); });
    const FailingReaders failing(0, 1000);
    const auto r = read(clip, 0.0, 2.0, 10.0, 320, [](std::size_t, const Picture&) { return true; });
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("cannot be decoded at about") != std::string::npos);
    CHECK(r.error().message.find("Cannot Decode (test)") != std::string::npos);
    fs::remove_all(dir);
}

TEST_CASE("a file that is damaged, cut short or no video is an error in words, never a crash", "[footage][video][security]") {
    const fs::path dir = freshDir("damaged");
    const std::string whole = slurp(film(dir / "whole.mp4", 1.0, [](double t) { return waving(t); }));
    const auto save = [&](const char* name, const std::string& bytes) {
        std::ofstream(dir / name, std::ios::binary) << bytes;
        return dir / name;
    };
    CHECK_FALSE(inspect(save("text.mov", "this is not a video")).has_value());
    CHECK_FALSE(inspect(save("empty.mp4", "")).has_value());
    CHECK_FALSE(inspect(save("short.mp4", whole.substr(0, whole.size() / 2))).has_value());
    CHECK_FALSE(inspect(dir / "missing.mp4").has_value());
    std::string noise = whole;
    std::uint32_t r = 7;
    const std::size_t data = noise.find("mdat");
    REQUIRE(data != std::string::npos);
    for (std::size_t i = data + 200; i < std::min(noise.size() - 2000, data + 6000); ++i) {
        r = r * 1664525u + 1013904223u;
        noise[i] = static_cast<char>(r >> 24);
    }
    const fs::path bad = save("noise.mp4", noise);
    (void)read(bad, 0.0, 1.0, 10.0, 320, [](std::size_t, const Picture&) { return true; }); // pictures or an error: it ends
    (void)stills(bad, {0.2, 0.8}, 320);
    fs::remove_all(dir);
}

namespace {

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path project;
    explicit Rig(const std::string& name) : root(freshDir(name)) {
        fs::create_directories(root / "work");
        ::setenv("AVGEN_FILM_CACHE", (root / "cache").c_str(), 1);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.writeRoots = {root / "work"};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        const auto r = s->call("project.create", json{{"path", (root / "work" / "Film" / "").string()}, {"scene", "empty"}});
        REQUIRE(r.success);
        project = fs::path(r.result.at("folder").get<std::string>());
        fs::create_directories(project / "references");
    }
    ~Rig() {
        s.reset();
        setReaderStandIn(std::nullopt);
        setReaderFolder({});
        ::unsetenv("AVGEN_FILM_CACHE");
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    json finish(const api::CallResult& started) {
        if (!started.success) {
            return json{{"state", "refused"}, {"error", {{"code", ai::toolErrorCodeName(started.error->code)}, {"message", started.error->message}, {"recovery", started.error->recovery}}}};
        }
        const auto done = s->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 120000}});
        REQUIRE(done.success);
        return done.result;
    }
    json call(const char* tool, const json& args) { return finish(s->call(tool, args)); }
    // A whole installation of small files, with Perl in Python's place: `read` runs as the first script, and one that hands
    // its file on as the second.
    void standIn(const std::string& read) { standInAt(root / "reader", read, true); }
    static void standInAt(const fs::path& reader, const std::string& read, bool make, const std::string& install = {}) {
        const std::string weights = "weights";
        const std::string body = "body!";
        setReaderStandIn(ReaderStandIn{{{"w.ckpt", sha256Hex(weights), weights.size(), false}, {"b.npz", sha256Hex(body), body.size(), true}}, install, read,
                                       "open(I,'<',$ARGV[0]); my @a=<I>; open(O,'>',$ARGV[1]); print O 'HIERARCHY'.\"\\n\".join('',@a); close(O);\n"});
        if (make) {
            fs::create_directories(reader / "weights");
            fs::create_directories(reader / "body");
            fs::create_directories(reader / "env" / "bin");
            const fs::path gem = reader / "env" / "lib" / "python3" / "site-packages" / "gem" / "inference";
            fs::create_directories(gem);
            std::ofstream(reader / "weights" / "w.ckpt") << weights;
            std::ofstream(reader / "body" / "b.npz") << body;
            std::ofstream(gem / "body_video.py") << "";
            std::error_code ec;
            fs::create_symlink("/usr/bin/perl", reader / "env" / "bin" / "python", ec);
        }
        setReaderFolder(reader);
    }
};

std::vector<std::string> takesLeft() {
    std::vector<std::string> out;
    for (const auto& e : fs::directory_iterator(fs::temp_directory_path())) {
        const std::string n = e.path().filename().string();
        if (n.starts_with("avgen-take-" + std::to_string(getpid()))) {
            out.push_back(n);
        }
    }
    return out;
}

} // namespace

TEST_CASE("footage.look and footage.split describe a video in the project and leave the project itself alone", "[footage][tools]") {
    Rig rig("tools");
    film(rig.project / "references" / "my take; rm -rf.mp4", 6.0, [](double t) { return waving(t); });
    const std::string before = slurp(rig.project / "Film.json");
    REQUIRE_FALSE(before.empty());
    const json look = rig.call("footage.look", json{{"file", "references/my take; rm -rf.mp4"}, {"count", 6}});
    INFO(look.dump(2));
    REQUIRE(look.at("state") == "succeeded");
    CHECK(look.at("result").at("video").at("width") == 360);
    CHECK(look.at("result").at("video").at("seconds").get<double>() == Approx(6.0).margin(0.1));
    CHECK(look.at("result").at("times").size() == 6);
    CHECK(look.at("result").at("reader").at("ready") == false);
    const auto sheet = assets::loadImage(rig.project / look.at("result").at("relativePath").get<std::string>(), true);
    REQUIRE(sheet.has_value());
    CHECK(sheet->width > 1200);

    const json split = rig.call("footage.split", json{{"file", "references/my take; rm -rf.mp4"}});
    INFO(split.dump(2));
    REQUIRE(split.at("state") == "succeeded");
    const json& parts = split.at("result").at("parts");
    const auto move = std::ranges::find_if(parts, [](const json& p) { return p.at("kind") == "movement"; });
    REQUIRE(move != parts.end());
    CHECK(move->at("from").get<double>() == Approx(1.7).margin(0.5));
    CHECK(move->at("to").get<double>() == Approx(4.3).margin(0.5));
    CHECK(move->at("usable") == true);
    CHECK(split.at("result").at("sheets").size() == 1);
    // From a point inside the film, the times are still the film's.
    const json later = rig.call("footage.split", json{{"file", "references/my take; rm -rf.mp4"}, {"from", 1.0}});
    const json& again = later.at("result").at("parts");
    const auto same = std::ranges::find_if(again, [](const json& p) { return p.at("kind") == "movement"; });
    REQUIRE(same != again.end());
    CHECK(same->at("from").get<double>() == Approx(1.7).margin(0.5));

    CHECK(rig.call("footage.look", json{{"file", "../../../secret.mp4"}}).at("state") == "refused");
    CHECK(rig.call("footage.look", json{{"file", "references/none.mp4"}}).at("state") == "refused");
    CHECK(slurp(rig.project / "Film.json") == before);
}

TEST_CASE("footage.compare puts the take and the character side by side, each moment beside the one it belongs to", "[footage][tools][adr3298]") {
    Rig rig("compare");
    // Both films say what second it is by how bright they are.
    const auto clock = [](std::uint8_t least, double most) {
        return [=](double t) {
            Canvas c(360, 640);
            const auto v = static_cast<std::uint8_t>(std::lround(least + 200.0 * t / most));
            c.box(0, 0, 360, 640, {v, v, v});
            return c;
        };
    };
    film(rig.project / "references" / "take.mp4", 8.0, clock(20, 8.0));
    fs::create_directories(rig.project / "art" / "preview");
    film(rig.project / "art" / "preview" / "ann_wave.mp4", 3.0, clock(20, 3.0));
    const auto args = [](json match) { return json{{"file", "references/take.mp4"}, {"film", "art/preview/ann_wave.mp4"}, {"match", std::move(match)}}; };
    const auto brightness = [](const Picture& p, double at) { return static_cast<int>(p.rgba[(std::size_t{p.height / 2} * p.width + static_cast<std::size_t>(at * p.width)) * 4]); };
    // From 2 s of the video at its own speed, then a second of the film takes two of the video's.
    const json made = rig.call("footage.compare", args({{0.0, 2.0}, {1.0, 3.0}, {2.0, 5.0}}));
    INFO(made.dump(2));
    REQUIRE(made.at("state") == "succeeded");
    CHECK(made.at("result").at("film") == "art/preview/ann-wave-beside-take.mp4");
    CHECK(made.at("result").at("produced").at(0).at("path") == "art/preview/ann-wave-beside-take.mp4");
    const fs::path both = rig.project / "art" / "preview" / "ann-wave-beside-take.mp4";
    const auto info = inspect(both);
    REQUIRE(info.has_value());
    CHECK(info->height == 720);
    CHECK(info->width == 820); // two upright pictures and what is between them
    CHECK(info->seconds == Approx(3.0).margin(0.05));
    CHECK_FALSE(info->hasAudio);
    for (const auto& [t, take] : {std::pair{0.5, 2.5}, {1.5, 4.0}, {2.5, 5.5}}) {
        const auto seen = readAt(both, {t}, 1024, [&](std::size_t, const Picture& p) {
            INFO("at " << t);
            CHECK(std::abs(brightness(p, 0.25) - (20 + 200.0 * take / 8.0)) < 6);
            CHECK(std::abs(brightness(p, 0.75) - (20 + 200.0 * t / 3.0)) < 6);
            CHECK(brightness(p, 0.5) < 12);
            return true;
        });
        CHECK(seen.has_value());
    }
    for (const json& wrong : {json::array(), json{{0.0, 2.0}, {1.0, 1.0}}, json{{1.0, 2.0}, {1.0, 3.0}}, json{{-1.0, 0.0}}}) {
        CHECK(rig.call("footage.compare", args(wrong)).at("state") == "refused");
    }
    CHECK(rig.call("footage.compare", args({{0.0, 50.0}})).at("state") == "failed");
    json named = args({{0.0, 2.0}});
    named["name"] = "../../out";
    CHECK(rig.call("footage.compare", named).at("state") == "refused");
    for (const auto& e : fs::directory_iterator(rig.project / "art" / "preview")) {
        CHECK(e.path().string().find(".part") == std::string::npos);
    }
}

TEST_CASE("footage.compare and footage.split finish when the decoder fails once on the way", "[footage][tools][adr3381]") {
    Rig rig("decoder-tools");
    film(rig.project / "references" / "take.mp4", 6.0, [](double t) { return waving(t); });
    fs::create_directories(rig.project / "art" / "preview");
    film(rig.project / "art" / "preview" / "ann_wave.mp4", 3.0, [](double t) { return waving(t); });
    {
        const FailingReaders failing(20, 1);
        const json split = rig.call("footage.split", json{{"file", "references/take.mp4"}});
        INFO(split.dump(2));
        CHECK(split.at("state") == "succeeded");
    }
    const FailingReaders failing(20, 1);
    const json made = rig.call("footage.compare", json{{"file", "references/take.mp4"}, {"film", "art/preview/ann_wave.mp4"},
                                                       {"match", json{{0.0, 2.0}, {3.0, 5.0}}}});
    INFO(made.dump(2));
    CHECK(made.at("state") == "succeeded");
}

TEST_CASE("footage.read says where to set the reader up when it is missing, and refuses clips it cannot read", "[footage][tools]") {
    Rig rig("missing");
    film(rig.project / "references" / "take.mp4", 3.0, [](double t) { return waving(t); });
    const auto one = [](double from, double to, const char* name = "wave") { return json{{"file", "references/take.mp4"}, {"clips", json::array({json{{"name", name}, {"from", from}, {"to", to}}})}}; };
    setReaderFolder(rig.root / "nothing");
    const json none = rig.call("footage.read", one(0.0, 2.0));
    INFO(none.dump(2));
    CHECK(none.at("error").at("code") == "FAILED_PRECONDITION");
    CHECK(none.at("error").at("recovery").get<std::string>().find("Settings") != std::string::npos);
    CHECK(none.at("error").at("recovery").get<std::string>().find("you cannot do it for them") != std::string::npos);
    setReaderFolder({});
    rig.standIn("");
    CHECK(rig.call("footage.read", one(0.0, 0.2)).at("error").at("code") == "INVALID_ARGUMENTS");
    CHECK(rig.call("footage.read", one(0.0, 61.0)).at("error").at("code") == "INVALID_ARGUMENTS");
    CHECK(rig.call("footage.read", one(0.0, 2.0, "../wave")).at("error").at("code") == "INVALID_ARGUMENTS");
    CHECK_FALSE(fs::exists(rig.project / "art" / "footage" / "wave"));
}

TEST_CASE("footage.read runs the reader shut in: no network, nothing of the home, writes only in a folder that is gone afterwards", "[footage][tools][security]") {
    Rig rig("shut");
    film(rig.project / "references" / "take.mp4", 3.0, [](double t) { return waving(t); });
    const fs::path outside = rig.root / "outside.txt";
    const fs::path home = fs::path(std::getenv("HOME")) / (".avgen-footage-test-" + std::to_string(getpid()));
    std::ofstream(home) << "private";
    rig.standIn("use Socket; $|=1; print \"@@ 0.5 half\\n\";\n"
                "my ($w,$b,$v,$p,$o)=@ARGV; open(P,'<',$p) or die 'no people'; my $j=<P>; my $n=()=$j=~/box/g;\n"
                "my $out='frames '.$n.\"\\n\";\n"
                "$out.='video '.((-s $v)>1000?'yes':'no').\"\\n\";\n"
                "$out.='home '.(open(H,'<','" + home.string() + "')?'open':'shut').\"\\n\";\n"
                "$out.='outside '.(open(X,'>','" + outside.string() + "')?'open':'shut').\"\\n\";\n"
                "socket(my $s,PF_INET,SOCK_STREAM,0); my $c=connect($s,sockaddr_in(9,inet_aton('127.0.0.1'))); $out.='net '.($c?'open':(0+$!)).\"\\n\";\n"
                "$out.='nice '.getpriority(0,0).\"\\n\"; $out.='folder '.$ENV{AVGEN_TAKE_FOLDER}.\"\\n\"; open(O,'>',$o); print O $out; close(O);\n");
    const json done = rig.call("footage.read", json{{"file", "references/take.mp4"},
                                                    {"clips", json::array({json{{"name", "wave"}, {"from", 1.0}, {"to", 2.5}}, json{{"name", "late"}, {"from", 2.0}, {"to", 9.0}}})}});
    fs::remove(home);
    INFO(done.dump(2));
    REQUIRE(done.at("state") == "succeeded");
    const json& clips = done.at("result").at("clips");
    REQUIRE(clips.size() == 1);
    CHECK(clips[0].at("motion") == "art/footage/wave/motion.bvh");
    CHECK(clips[0].at("frames") == 45);
    CHECK(done.at("result").at("failed").at(0).at("name") == "late"); // one that cannot be read does not stop the other
    const std::string said = slurp(rig.project / "art" / "footage" / "wave" / "motion.bvh");
    INFO(said);
    CHECK(said.find("video yes") != std::string::npos);
    CHECK(said.find("frames 4") != std::string::npos); // nearly every one of 45
    CHECK(said.find("home shut") != std::string::npos);
    CHECK(said.find("outside shut") != std::string::npos);
    CHECK(said.find("net 1\n") != std::string::npos); // not permitted, rather than refused by the port
    // 15 below the test's own priority, which is not 0 everywhere (a hosted CI runner starts below it); 20 is the floor.
    const int own = getpriority(PRIO_PROCESS, 0);
    INFO("the test's own niceness " << own);
    CHECK(said.find("nice " + std::to_string(std::min(own + 15, 20)) + "\n") != std::string::npos);
    CHECK_FALSE(fs::exists(outside));
    CHECK(takesLeft().empty());
    const json note = json::parse(slurp(rig.project / "art" / "footage" / "wave" / "take.json"));
    CHECK(note.at("video") == "references/take.mp4");
    CHECK(note.at("from") == 1.0);
    // The same name again is a new folder: what was read is never written over.
    const json again = rig.call("footage.read", json{{"file", "references/take.mp4"}, {"clips", json::array({json{{"name", "wave"}, {"from", 1.0}, {"to", 2.0}}})}});
    CHECK(again.at("result").at("clips").at(0).at("motion") == "art/footage/wave-2/motion.bvh");
    CHECK(expectedRate(readerCache()) < 60.0); // it measured itself
    CHECK(done.dump().find("somebody else") == std::string::npos);
    film(rig.project / "references" / "two.mp4", 1.0, [](double) {
        Canvas c = room();
        drawPerson(c, 95, 0, 0.0);
        drawPerson(c, 265, 0, 0.0);
        return c;
    });
    const json two = rig.call("footage.read", json{{"file", "references/two.mp4"}, {"clips", json::array({json{{"name", "two"}, {"from", 0.0}, {"to", 1.0}}})}});
    INFO(two.dump(2));
    CHECK(two.dump().find("two: there is somebody else in the picture") != std::string::npos);
}

TEST_CASE("a read that is stopped, or fails, leaves no process and no picture", "[footage][tools]") {
    Rig rig("stopped");
    film(rig.project / "references" / "take.mp4", 2.0, [](double t) { return waving(t); });
    const fs::path mark = readerCache() / "pid";
    rig.standIn("open(P,'>',$ENV{HOME}.'/pid'); print P $$; close(P); while(1){sleep 1}\n");
    const json args{{"file", "references/take.mp4"}, {"clips", json::array({json{{"name", "wave"}, {"from", 0.0}, {"to", 1.0}}})}};
    const auto started = rig.s->call("footage.read", args);
    REQUIRE(started.success);
    CHECK(started.result.at("estimateSeconds").get<double>() > 0.0);
    for (int k = 0; k < 600 && slurp(mark).empty(); ++k) {
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
    const pid_t pid = static_cast<pid_t>(std::atoi(slurp(mark).c_str()));
    REQUIRE(pid > 0);
    CHECK(::kill(pid, 0) == 0);
    CHECK_FALSE(takesLeft().empty());
    REQUIRE(rig.s->call("job.cancel", json{{"id", *started.job}}).success);
    const json done = rig.finish(started);
    CHECK(done.at("state") == "cancelled");
    CHECK(::kill(pid, 0) != 0);
    CHECK(takesLeft().empty());
    CHECK_FALSE(fs::exists(rig.project / "art" / "footage" / "wave"));

    rig.standIn("print STDERR \"Traceback\\nValueError: the pose was lost\\n\"; exit 3;\n");
    const json failed = rig.call("footage.read", args);
    CHECK(failed.at("state") == "failed");
    CHECK(failed.at("error").at("message").get<std::string>().find("the pose was lost") != std::string::npos);
    CHECK(takesLeft().empty());
}

TEST_CASE("a read stands still while a live show runs and goes on after it", "[footage][tools]") {
    Rig rig("held");
    film(rig.project / "references" / "take.mp4", 1.0, [](double t) { return waving(t); });
    const fs::path ticks = readerCache() / "ticks";
    rig.standIn("$|=1; for my $k (1..20){ open(P,'>>',$ENV{HOME}.'/ticks'); print P 'x'; close(P); select(undef,undef,undef,0.1); } open(O,'>',$ARGV[4]); print O 'done'; close(O);\n");
    const auto started = rig.s->call("footage.read", json{{"file", "references/take.mp4"}, {"clips", json::array({json{{"name", "wave"}, {"from", 0.0}, {"to", 1.0}}})}});
    REQUIRE(started.success);
    for (int k = 0; k < 600 && slurp(ticks).size() < 3; ++k) {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    holdReading(true);
    std::this_thread::sleep_for(std::chrono::milliseconds{500});
    const std::size_t at = slurp(ticks).size();
    std::this_thread::sleep_for(std::chrono::milliseconds{800});
    CHECK(slurp(ticks).size() == at);
    CHECK(at < 20);
    holdReading(false);
    CHECK(rig.finish(started).at("state") == "succeeded");
    CHECK(slurp(ticks).size() == 20);
}

#endif

TEST_CASE("an installation is checked file by file, and what is wrong is said", "[footage][reader]") {
    const fs::path dir = freshDir("check");
    CHECK_FALSE(checkReader({}, false).ready);
    const ReaderCheck none = checkReader(dir, false);
    CHECK_FALSE(none.ready);
    CHECK(none.problems.size() == readerFiles().size() + 1); // and its Python
    fs::create_directories(dir / "weights");
    std::ofstream(dir / "weights" / "body_video_native77.yaml") << std::string(readerFiles()[0].bytes, 'x');
    const auto about = [&](bool contents) {
        for (const std::string& p : checkReader(dir, contents).problems) {
            if (p.starts_with("body_video_native77.yaml")) {
                return p;
            }
        }
        return std::string{};
    };
    CHECK(about(false).empty()); // the right size
    CHECK(about(true).find("contents are different") != std::string::npos);
    std::ofstream(dir / "weights" / "body_video_native77.yaml") << "short";
    CHECK(about(false).find("size is different") != std::string::npos);
    // The other layout, downloads and environment apart, is the same installation.
    fs::remove_all(dir);
    fs::create_directories(dir / "downloads" / "gem-x-weights");
    std::ofstream(dir / "downloads" / "gem-x-weights" / "body_video_native77.yaml") << "short";
    CHECK(about(false).find("size is different") != std::string::npos);
    fs::remove_all(dir);
}

#ifdef __APPLE__

namespace {

InstallState waited(const ReaderInstaller& i) {
    for (int k = 0; k < 600 && i.state().stage == InstallState::Stage::Running; ++k) {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    return i.state();
}

} // namespace

TEST_CASE("the reader is installed only after a yes, into a folder whose name is never read as a command; it can be stopped, and "
          "one that is not whole is not taken",
          "[footage][reader][install][security]") {
    using Stage = InstallState::Stage;
    const fs::path dir = freshDir("install");
    const fs::path to = dir / "a folder; touch pwned $(touch pwned2)";
    // The installer's place: it makes the same small installation, and says what it was given.
    const std::string make = "set -eu\nD=$1\necho \"@@ downloading w.ckpt\"\n[ \"$AVGEN_FILM_MOTION_LICENCES\" = agreed ]\n"
                             "mkdir -p \"$D/weights\" \"$D/body\" \"$D/env/bin\" \"$D/env/lib/python3/site-packages/gem/inference\"\n"
                             "printf weights > \"$D/weights/w.ckpt\"\nprintf 'body!' > \"$D/body/b.npz\"\n"
                             ": > \"$D/env/lib/python3/site-packages/gem/inference/body_video.py\"\nln -sf /usr/bin/perl \"$D/env/bin/python\"\n";
    Rig::standInAt(to, "", false, make);
    ReaderInstaller i;
    i.install(to, false); // no yes
    CHECK(i.state().stage == Stage::Idle);
    i.install("relative", true);
    CHECK(i.state().stage == Stage::Idle);
    CHECK_FALSE(fs::exists(to));
    i.install(to, true);
    const InstallState done = waited(i);
    INFO(done.message);
    CHECK(done.stage == Stage::Done);
    CHECK(done.progress == 1.0);
    CHECK(checkReader(to, true).ready);
    int entries = 0;
    for ([[maybe_unused]] const auto& e : fs::directory_iterator(dir)) {
        ++entries;
    }
    CHECK(entries == 1);

    i.check(dir, true); // nothing is there
    const InstallState none = waited(i);
    CHECK(none.stage == Stage::Failed);
    CHECK(none.message.find("w.ckpt is missing") != std::string::npos);
    i.check(to, true);
    CHECK(waited(i).stage == Stage::Done);

    Rig::standInAt(to, "", false, "echo \"Missing: uv\"; exit 2\n");
    i.install(to, true);
    CHECK(waited(i).message == "Missing: uv");

    Rig::standInAt(to, "", false, "echo $$ > \"$1/pid\"; sleep 600 & wait\n");
    i.install(to, true);
    for (int k = 0; k < 200 && slurp(to / "pid").empty(); ++k) {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    const pid_t pid = static_cast<pid_t>(std::atoi(slurp(to / "pid").c_str()));
    REQUIRE(pid > 0);
    i.stop();
    CHECK(waited(i).stage == Stage::Stopped);
    CHECK(::kill(-pid, 0) != 0); // the whole group
    setReaderStandIn(std::nullopt);
    setReaderFolder({});
    fs::remove_all(dir);
}

#endif

TEST_CASE("the reader's files are the ones the command-line installer fetches, and the app itself sets no stand-in", "[footage][reader][hygiene]") {
    const std::string install = slurp(fs::path(AVGEN_SOURCE_DIR) / "tools" / "film_motion" / "install.sh");
    REQUIRE_FALSE(install.empty());
    CHECK(install == installScript());
    for (const ReaderFile& f : readerFiles()) {
        INFO(f.name);
        CHECK(install.find("get " + std::string(f.sha256) + " \"$D/" + (f.body ? "body/" : "weights/") + f.name) != std::string::npos);
    }
    for (const auto& e : fs::recursive_directory_iterator(fs::path(AVGEN_SOURCE_DIR) / "src")) {
        if (e.is_regular_file() && e.path().parent_path().filename() != "footage" && e.path().parent_path().filename() != "e2e" && (e.path().extension() == ".cpp" || e.path().extension() == ".hpp" || e.path().extension() == ".mm")) {
            INFO(e.path().string());
            CHECK(slurp(e.path()).find("setReaderStandIn") == std::string::npos);
        }
    }
}

TEST_CASE("a close look shows every frame in turn, so a one-frame flash is in it, and a part of the picture shows a slow fade",
          "[footage][tools][adr3371]") {
    Rig rig("close");
    // 6 s at 30: a white square for frame 47 only, and beside it a square that comes up from black over the whole clip.
    {
        assets::VideoSettings s;
        s.width = 640;
        s.height = 360;
        s.fps = 30.0;
        s.backend = "native";
        auto w = assets::openVideoWriter(rig.project / "references" / "move.mp4", s);
        REQUIRE(w.has_value());
        for (int k = 0; k < 180; ++k) {
            Canvas c(640, 360);
            c.box(0, 0, 640, 360, {60, 60, 60});
            const auto up = static_cast<std::uint8_t>(k * 255 / 179);
            c.box(400, 90, 560, 270, {up, up, up});
            if (k == 47) {
                c.box(80, 90, 240, 270, {255, 255, 255});
            }
            REQUIRE((*w)->writeFrame(c.px).has_value());
        }
        REQUIRE((*w)->finish().has_value());
    }
    const auto red = [](const auto& image, std::uint32_t x, std::uint32_t y) {
        return static_cast<int>(image.data[(std::size_t{y} * image.width + x) * 4]);
    };

    const json run = rig.call("footage.look", json{{"file", "references/move.mp4"}, {"from", 44.0 / 30.0}, {"consecutive", true}});
    INFO(run.dump(2));
    REQUIRE(run.at("state") == "succeeded");
    CHECK(run.at("result").at("frames") == json({44, 45, 46, 47, 48, 49, 50, 51, 52}));
    CHECK(run.at("result").at("summary").get<std::string>().find("frames 44 to 52") != std::string::npos);
    const auto sheet = assets::loadImage(rig.project / run.at("result").at("relativePath").get<std::string>(), true);
    REQUIRE(sheet.has_value());
    CHECK(sheet->width == 3 * 646 + 6); // three to a row, each the video's own 640 wide
    for (std::uint32_t k = 0; k < 9; ++k) {
        INFO("frame " << 44 + k);
        const int at = red(*sheet, 6 + (k % 3) * 646 + 160, 6 + (k / 3) * 388 + 180);
        if (k == 3) {
            CHECK(at > 220);
        } else {
            CHECK(at < 100);
        }
    }

    const json spread = rig.call("footage.look", json{{"file", "references/move.mp4"}, {"count", 4},
                                                      {"part", {{"x0", 0.5}, {"y0", 0.0}, {"x1", 1.0}, {"y1", 1.0}}}});
    INFO(spread.dump(2));
    REQUIRE(spread.at("state") == "succeeded");
    const auto parts = assets::loadImage(rig.project / spread.at("result").at("relativePath").get<std::string>(), true);
    REQUIRE(parts.has_value());
    CHECK(parts->width == 4 * 486 + 6); // the part is taller than wide: 480 each, four to a row
    std::vector<int> levels;
    for (std::uint32_t k = 0; k < 4; ++k) {
        levels.push_back(red(*parts, 6 + k * 486 + 240, 6 + 270)); // the fading square's middle, 1.5 times its size
    }
    INFO(levels[0] << " " << levels[1] << " " << levels[2] << " " << levels[3]);
    for (int k = 1; k < 4; ++k) {
        CHECK(levels[k] > levels[k - 1] + 30);
    }

    // At most 12 to a close look, and a part that is empty is refused.
    const json many = rig.call("footage.look", json{{"file", "references/move.mp4"}, {"consecutive", true}, {"count", 60}});
    REQUIRE(many.at("state") == "succeeded");
    CHECK(many.at("result").at("frames").size() == 12);
    CHECK(rig.call("footage.look", json{{"file", "references/move.mp4"}, {"part", {{"x0", 0.6}, {"y0", 0.0}, {"x1", 0.4}, {"y1", 1.0}}}})
              .at("state") == "refused");
}

TEST_CASE("a look at the light tells flashing from a wave, and draws it over time", "[footage][tools][light-repeats]") {
    Rig rig("light");
    // 8 s at 30: four squares that light one after another every 2 s, then the same four all together four times a second.
    {
        assets::VideoSettings s;
        s.width = 640;
        s.height = 360;
        s.fps = 30.0;
        s.backend = "native";
        auto w = assets::openVideoWriter(rig.project / "references" / "lights.mp4", s);
        REQUIRE(w.has_value());
        for (int f = 0; f < 480; ++f) {
            Canvas c(640, 360);
            c.box(0, 0, 640, 360, {40, 40, 40});
            const double t = f / 30.0;
            for (int k = 0; k < 4; ++k) {
                const double since = t < 8.0 ? std::fmod(t + 2.0 - 0.3 * k, 2.0) : std::fmod(t, 0.25);
                const double fade = t < 8.0 ? 0.7 : 0.2;
                const auto up = static_cast<std::uint8_t>(40.0 + 160.0 * std::max(0.0, 1.0 - since / fade));
                c.box(k * 160, 90, (k + 1) * 160, 270, {up, up, up});
            }
            REQUIRE((*w)->writeFrame(c.px).has_value());
        }
        REQUIRE((*w)->finish().has_value());
    }
    json areas = json::array();
    for (int k = 0; k < 4; ++k) {
        areas.push_back(json{{"name", "lamp " + std::to_string(k)}, {"x0", 0.25 * k + 0.02}, {"y0", 0.3}, {"x1", 0.25 * k + 0.23}, {"y1", 0.7}});
    }
    const std::string before = slurp(rig.project / "Film.json");
    const json wave = rig.call("footage.look", json{{"file", "references/lights.mp4"}, {"from", 0.0}, {"to", 7.9}, {"areas", areas}});
    INFO(wave.dump(2));
    REQUIRE(wave.at("state") == "succeeded");
    const json& calm = wave.at("result").at("light");
    CHECK(calm.at("areas").at("verdict") == "in turn");
    CHECK(calm.at("areas").at("travelSeconds").get<double>() == Approx(0.9).margin(0.1));
    CHECK(calm.at("lightRepeats").at("over").empty());
    const auto picture = assets::loadImage(rig.project / wave.at("result").at("relativePath").get<std::string>(), true);
    REQUIRE(picture.has_value());
    CHECK(picture->width >= 1200);

    const json all = rig.call("footage.look", json{{"file", "references/lights.mp4"}, {"from", 8.1}, {"areas", areas}});
    INFO(all.dump(2));
    REQUIRE(all.at("state") == "succeeded");
    CHECK(all.at("result").at("light").at("areas").at("verdict") == "together");
    CHECK(all.at("result").at("light").at("lightRepeats").at("share").get<double>() > 40.0);
    CHECK(all.at("result").at("summary").get<std::string>().find("FLASHING") != std::string::npos);
    CHECK(slurp(rig.project / "Film.json") == before);

    const json whole = rig.call("footage.look", json{{"file", "references/lights.mp4"}, {"light", true}});
    REQUIRE(whole.at("state") == "succeeded");
    CHECK_FALSE(whole.at("result").at("light").contains("areas"));
    CHECK(whole.at("result").at("light").at("lightRepeats").at("over").at(0).at("start").get<double>() == Approx(7.0).margin(1.1));

    CHECK(rig.call("footage.look", json{{"file", "references/lights.mp4"}, {"areas", json::array({areas[0]})}}).at("state") == "refused");
    CHECK(rig.call("footage.look", json{{"file", "references/lights.mp4"}, {"light", true}, {"consecutive", true}}).at("state") == "refused");
}

TEST_CASE("the art agent may use the footage tools; times and durations are said plainly", "[footage][tools][ai]") {
    ai::ToolRegistry tools;
    api::registerAllTools(tools);
    for (const char* tool : {"footage.look", "footage.split", "footage.read"}) {
        INFO(tool);
        REQUIRE(tools.find(tool) != nullptr);
        const json none = json::object();
        CHECK(tools.find(tool)->definition.annotations.liveShowFor(&none).tier == ai::LiveShow::Never);
        for (const char* role : {"avgen", "engine", "art"}) {
            CHECK(ai::roleMayCall(role, tool, tools));
        }
    }
    CHECK(api::footageTime(127.46) == "2:07.5");
    CHECK(api::footageTime(59.97) == "1:00.0");
    CHECK(api::footageDuration(30.0) == "about 30 seconds");
    CHECK(api::footageDuration(700.0) == "about 12 minutes");
}
