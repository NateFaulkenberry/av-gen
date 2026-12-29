#pragma once

// AVGEN_SLOW_FRAME_MS: where one slow frame of the live loop went, with nothing left out.
//
// The phase profiler times the stages somebody thought of, and a slow frame can fall between them. Laps cut the whole
// frame at fixed points instead, so they always add up to it. Each lap has two times: how long it took, and how long the
// thread ran in it. A lap of 17 ms in which the thread ran 0.2 was a wait (for the system, a lock or a processor); one in
// which it ran 17 was work.

#include <fmt/format.h>

#include <chrono>
#include <ctime>
#include <string>
#include <vector>

namespace avgen::core {

class FrameLaps {
public:
    void begin(bool on) {
        on_ = on;
        laps_.clear();
        if (on_) {
            beginAt(wallMs(), threadMs());
        }
    }
    // The stretch since the last lap (or the beginning) was this.
    void lap(const char* name) {
        if (on_) {
            lapAt(name, wallMs(), threadMs());
        }
    }

    void beginAt(double wall, double thread) {
        laps_.clear();
        firstWall_ = lastWall_ = wall;
        firstThread_ = lastThread_ = thread;
    }
    void lapAt(const char* name, double wall, double thread) {
        laps_.push_back({name, wall - lastWall_, thread - lastThread_});
        lastWall_ = wall;
        lastThread_ = thread;
    }

    // "50.3 ms, the thread ran 4.2: frame cap 30.2 (ran 0.0), submit 16.4 (ran 0.1), the rest 3.7 (ran 4.1)".
    [[nodiscard]] std::string describe(double leastMs = 1.0) const {
        std::string out = fmt::format("{:.1f} ms, the thread ran {:.1f}:", lastWall_ - firstWall_, lastThread_ - firstThread_);
        double rest = 0.0, restRan = 0.0;
        for (const Lap& l : laps_) {
            if (l.wallMs >= leastMs) {
                out += fmt::format(" {} {:.1f} (ran {:.1f}),", l.name, l.wallMs, l.threadMs);
            } else {
                rest += l.wallMs;
                restRan += l.threadMs;
            }
        }
        return out + fmt::format(" the rest {:.1f} (ran {:.1f})", rest, restRan);
    }

private:
    struct Lap {
        const char* name;
        double wallMs, threadMs;
    };
    static double wallMs() {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    static double threadMs() {
        timespec t{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        return static_cast<double>(t.tv_sec) * 1.0e3 + static_cast<double>(t.tv_nsec) / 1.0e6;
    }

    bool on_ = false;
    std::vector<Lap> laps_;
    double firstWall_ = 0.0, lastWall_ = 0.0, firstThread_ = 0.0, lastThread_ = 0.0;
};

} // namespace avgen::core
