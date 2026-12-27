#pragma once

// ADR-3353: when Studio holds the Mac's power assertions. The rule is here, apart from the calls that make them, so it
// can be tested. Standard library only.

#include <cstdint>

namespace avgen::platform {

// What the machine can be asked for. `platform::makePowerHost` is the real one (platform/power.hpp).
class PowerHost {
public:
    virtual ~PowerHost() = default;
    virtual void blockScreenSaver(bool block) = 0; // the screen saver and display sleep
    virtual void personActive() = 0;               // as a move of the mouse: the idle time starts again
    virtual void keepSystemAwake(bool keep) = 0;   // no idle sleep and no App Nap; the display may sleep
};

struct PowerFacts {
    bool show = false;          // Perform, an output or projection window, or a Syphon or NDI share
    bool working = false;       // a render, a capture or an assistant request is running
    std::uint64_t played = 0;   // messages a person has sent from a MIDI device, a running count
    double seconds = 0.0;       // any steady clock
};

class PowerPolicy {
public:
    static constexpr double kPersonActiveEverySeconds = 30.0;

    explicit PowerPolicy(PowerHost& host) : host_(host) {}
    ~PowerPolicy() { release(); }
    PowerPolicy(const PowerPolicy&) = delete;
    PowerPolicy& operator=(const PowerPolicy&) = delete;

    void update(const PowerFacts& facts) {
        setBlocked(facts.show);
        setAwake(facts.show || facts.working);
        if (facts.played != played_) {
            played_ = facts.played;
            if (!told_ || facts.seconds - toldAt_ >= kPersonActiveEverySeconds) {
                told_ = true;
                toldAt_ = facts.seconds;
                host_.personActive();
            }
        }
    }
    void release() {
        setBlocked(false);
        setAwake(false);
    }

private:
    void setBlocked(bool block) {
        if (block != blocked_) {
            blocked_ = block;
            host_.blockScreenSaver(block);
        }
    }
    void setAwake(bool keep) {
        if (keep != awake_) {
            awake_ = keep;
            host_.keepSystemAwake(keep);
        }
    }

    PowerHost& host_;
    bool blocked_ = false;
    bool awake_ = false;
    bool told_ = false;
    double toldAt_ = 0.0;
    std::uint64_t played_ = 0;
};

} // namespace avgen::platform
