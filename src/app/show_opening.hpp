#pragma once

// ADR-3459: what happens between Start projection and the scene on the screen. The projection is black with the AV Gen
// logo until the scene is ready; then the logo goes and the scene comes. This is the decisions, without a window or a
// GPU: when the scene is ready, when to stop waiting, what the musician is told. Times are host seconds.
//
// Ready: everything the scene has asked the GPU for is built, nothing new has been asked for in a while, and the frames
// take an even time. A scene that is heavy but even is ready.

#include "app/live_profile.hpp"

#include <cstdint>
#include <string>

namespace avgen::app {

class ShowOpening {
public:
    enum class Phase : std::uint8_t {
        None,      // no opening: the scene, or nothing, is on the screen
        Preparing, // black, or the logo
        Arriving,  // the logo goes, the scene comes
    };

    // A limit is a last resort: the scene comes as it is, and the musician is told what is missing.
    static constexpr double kUnevenLimit = 10.0;     // all built, but the frames' times do not settle
    static constexpr double kIdleLimit = 30.0;       // something is missing, nothing is being built and nothing changes
    static constexpr double kOneBuildLimit = 90.0;   // the same, while the GPU's compiler is at work: one may take long
    static constexpr double kWholeLimit = 180.0;
    static constexpr double kEasyFrameMs = 8.0;      // frames under this are even whatever they do

    struct Facts {
        double now = 0.0;
        std::uint64_t begun = 0;  // builds begun and finished since the program started
        std::uint64_t ended = 0;
        std::uint64_t missing = 0; // what the scene waits for, begun or not
        double frameMs = 0.0;      // the last frame's cost
    };

    void begin(const Facts& facts, bool logo);
    void stop();
    // Once a frame.
    void update(const Facts& facts);

    [[nodiscard]] Phase phase() const { return phase_; }
    [[nodiscard]] bool running() const { return phase_ != Phase::None; }
    // True once, when the scene begins to come: the moment the transport, the song and a recording start.
    [[nodiscard]] bool takeSceneStarts();

    [[nodiscard]] bool sceneCame() const { return sceneCame_; }
    // What starts with the scene is not to start yet.
    [[nodiscard]] bool holds() const { return running() && !sceneCame_; }

    [[nodiscard]] bool logo() const { return logo_; }
    [[nodiscard]] double beganAt() const { return beganAt_; }
    // When the logo goes and the scene comes; infinity until it is decided.
    [[nodiscard]] double logoGoesAt() const { return logoGoesAt_; }
    [[nodiscard]] double sceneComesAt() const { return sceneComesAt_; }

    // For the musician, never on the projection.
    struct View {
        bool preparing = false;
        int done = 0, total = 0; // total 0: nothing to count
        std::string text;        // "Preparing, 12 of 31"; after a limit "Started, 3 not loaded yet"; else empty
        bool warning = false;
    };
    [[nodiscard]] View view() const;

private:
    void decide(double now);

    Phase phase_ = Phase::None;
    bool logo_ = true;
    double beganAt_ = 0.0;
    double logoGoesAt_ = 0.0;
    double sceneComesAt_ = 0.0;
    bool sceneCame_ = false;
    bool sceneStarts_ = false; // said to nobody yet

    std::uint64_t endedAtStart_ = 0;
    std::uint64_t done_ = 0;
    std::uint64_t total_ = 0;
    Facts last_;
    double unchanged_ = 0.0; // seconds since a build began or ended, as the frames saw them
    SteadyStateDetector even_{20, 0.05, 2, 40}; // from 60 frames without a build on
    bool early_ = false; // a limit ended the wait, and what it was waiting for has not come yet
};

} // namespace avgen::app
