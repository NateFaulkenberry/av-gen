#pragma once

// The macOS sandbox around every `agy` Studio starts (ADR-3400): the wall that does not depend on agy. A sandbox-exec profile
// written for one launch; it is inherited by everything agy starts and cannot be left.
//
//   agy       reads its own folder, the project and the listed folders, this run's folder and the system's. Nothing else of
//             the home folder, of other accounts, other disks or the shared temporary and cache folders. The person's own agy
//             customisations and the older Gemini CLI's files stay closed.
//             writes this run's working folders, and in its own folder only what a run has been seen to write: chats, caches,
//             logs and its notes on this run's server. So nothing it writes is a rule, a hook or a skill of the person's agy.
//             reaches the web on port 443 (or the person's proxy), and localhost, where it serves itself on a port it picks.
//   the shell runs the hook. It can start Studio's program and nothing else, and reads, writes and connects to nothing.
//   Studio's own program, as hook and relay: what the hook must look at, and the one socket of this run.
//   /usr/bin/security: agy keeps its Google sign-in in the login keychain, so that one file is readable, never writable, and
//             every other keychain is closed. No AV Gen process opens it.
//   never     a recording's audio, the closed places, an application, a browser, a job left behind, another process's signals,
//             a second name for a file, a link
//
// Not closed: agy itself to other programs' ports on localhost (its own is not known beforehand); agy itself starting
// /usr/bin/security for another item than its own; other chats in its folder; system services; and the system's own folders
// and programs for reading.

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
    std::filesystem::path socket; // the attach endpoint's: the relay's one way out
    std::string server = "avgen"; // the name AV Gen's server has in this run
    std::vector<int> proxyPorts;  // of the proxies in the environment it gets, when there are any
    std::string mark;            // run_processes.hpp: how every process of the run is found again; empty: none
};

[[nodiscard]] Result<std::string> geminiSandboxProfile(const GeminiSandbox& sandbox);

// This user's temporary and cache folders as the system names them, whatever TMPDIR says; empty when there is none.
[[nodiscard]] std::filesystem::path systemTempFolder();
[[nodiscard]] std::filesystem::path systemCacheFolder();

} // namespace avgen::ai
