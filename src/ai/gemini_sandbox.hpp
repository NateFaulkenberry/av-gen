#pragma once

// The macOS sandbox around every `agy` Studio starts (ADR-3400): the wall that does not depend on agy. A sandbox-exec profile
// written for one launch; it is inherited by everything agy starts and cannot be left.
//
//   reads     nothing of the home folder but agy's own folder, the program, the project and the listed folders; nothing of
//             the temporary folder but this run's, and nothing of other accounts, other disks or the shared /tmp. The person's own agy customisations stay closed.
//   writes    agy's own folder, this run's working folders, and the system's cache folder. Never what Studio wrote for the run.
//   programs  agy, Studio's own executable (relay and hook), the shell a hook is run by, and /usr/bin/security
//   sign-in   agy keeps its Google sign-in in the login keychain, so that one file is readable to it: never writable, and
//             every other keychain is closed. No AV Gen process opens it.
//   never     a recording's audio, the closed places, an application, a browser, a job left behind, another process's signals
//
// Not closed: the network (agy talks to Google, and to itself on localhost), the rest of `~/.gemini`, which agy needs, and the
// system's own folders and programs (/System, /Library, /usr, /opt, /Applications) for reading.

#include "core/error.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace avgen::ai {

struct GeminiSandbox {
    std::filesystem::path home;
    std::filesystem::path run;        // this launch's folder; `work`, `tmp` and `log` in it are agy's to write
    std::filesystem::path executable; // agy
    std::filesystem::path helper;     // Studio's own executable
    std::vector<std::filesystem::path> folders; // the project and the readable folders
    std::vector<std::string> closed;            // file_access.hpp's closed places (an `avgen-art-*` entry included)
    std::filesystem::path temp;  // the user's temporary folder, closed but for this run
    std::filesystem::path cache; // the user's cache folder (DARWIN_USER_CACHE_DIR)
    std::string mark;            // run_processes.hpp: how every process of the run is found again; empty: none
};

[[nodiscard]] Result<std::string> geminiSandboxProfile(const GeminiSandbox& sandbox);

// This user's temporary and cache folders as the system names them, whatever TMPDIR says; empty when there is none.
[[nodiscard]] std::filesystem::path systemTempFolder();
[[nodiscard]] std::filesystem::path systemCacheFolder();

} // namespace avgen::ai
