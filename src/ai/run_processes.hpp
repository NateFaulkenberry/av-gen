#pragma once

// Every process of one run of an art lane, wherever it went (ADR-3193).
//
// A run starts in a process group of its own, and killing the group stops it -- unless something it started left the group:
// a script needs one `os.setsid()` or a double fork for that, and an application's own helper may do it too. So each run is
// marked, and what carries the mark is the run's:
//
//   in a sandbox   the mark is a rule of the run's profile (`runMarkRule`): a service name of its own that the profile
//                  denies. A sandbox is inherited by every child and can never be left, so the kernel answers, for any
//                  process, whether it is in this run's sandbox. A process of the person's is in none, and another run's
//                  has another name.
//   without one    (Painter) the mark is an environment variable, `AVGEN_RUN=<mark>`, which children inherit. No code of
//                  an agent runs there, so nothing is trying to lose it.
//
// Finding them reads the process list only: no process is touched that does not carry the mark.

#include <sys/types.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

namespace avgen::ai {

inline constexpr const char* kRunMarkVariable = "AVGEN_RUN";

struct RunProcesses {
    std::string mark;             // empty: nothing is looked for
    bool byEnvironment = false;   // the mark is in the environment, not in a sandbox profile
    // Only programs in this folder (an application's bundle). For an application run as a normal launch, what it starts
    // may be shared with the person's other applications (Creative Cloud's services): those are not the run's to stop.
    std::filesystem::path within;
    pid_t except = -1;            // left running: the application a session keeps (Houdini)
};

// A new mark: letters, digits, dots and dashes, unique to one run on this machine and not guessable.
[[nodiscard]] std::string newRunMark();

// The line that puts `mark` into a sandbox profile. Empty for an empty mark.
[[nodiscard]] std::string runMarkRule(const std::string& mark);

// The living processes of the run, now.
[[nodiscard]] std::vector<pid_t> findRunProcesses(const RunProcesses& run);

// Kills them (SIGKILL) until none is found, for at most `limit`: one that forks while it is being looked for is found on
// the next look. True when none is left. A few milliseconds when there is nothing to stop. Any thread.
bool stopRunProcesses(const RunProcesses& run, std::chrono::milliseconds limit = std::chrono::seconds{3});

} // namespace avgen::ai
