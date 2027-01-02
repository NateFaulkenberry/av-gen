#pragma once

// ADR-3459: the projection's opening, over the window's own picture. A second Metal layer above the one the scene is drawn
// into, fed by a thread of its own with a queue of its own, so the logo keeps moving while the main thread loads the
// scene and the GPU's compiler works. The pictures are drawn on the CPU (core::OpeningArt) and only copied by the GPU:
// there is no shader of it that could itself be waited for. The scene goes on being drawn and presented underneath.
//
// The thread runs in real time, as audio threads do, or other work on the machine makes it late. So that it can never
// take their time: it asks the system for at most `kMostWorkMs` a picture, draws every second picture when that is not
// enough, sleeps in between, and ends with the layer.

#include <cstdint>
#include <memory>

namespace avgen::platform {

class OpeningLayer {
public:
    static constexpr double kMostWorkMs = 6.0;

    // `metalLayer`: the window's CAMetalLayer (Window::metalLayer). On the main thread. Null where there is no Metal; the
    // caller then mixes the opening into the picture itself. Black at once. `beganAt`: when the logo's clock
    // started (`now`'s seconds); a window that takes another's place goes on with the same one.
    [[nodiscard]] static std::unique_ptr<OpeningLayer> create(void* metalLayer, bool logo, double beganAt);
    ~OpeningLayer(); // takes it off the window; never waits for the display

    OpeningLayer(const OpeningLayer&) = delete;
    OpeningLayer& operator=(const OpeningLayer&) = delete;

    // The window's size in pixels; main thread, once a frame.
    void resize(std::uint32_t width, std::uint32_t height);
    // Host seconds (`now`'s): when the logo starts to go, and when the scene starts to come.
    void arrive(double logoGoesAt, double sceneComesAt);

    [[nodiscard]] static double now(); // the clock the times are in

    struct Counts {
        std::uint64_t drawn = 0;
        std::uint64_t late = 0;      // on the display later than the one before plus one and a half pictures
        double longestGapMs = 0.0;   // between two pictures on the display
        double longestDrawMs = 0.0;
    };
    [[nodiscard]] Counts counts() const;

private:
    struct Impl;
    explicit OpeningLayer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace avgen::platform
