#pragma once

// The art lane's sandbox (ADR-2419; the C2 plan, sections 4.2 and 6, risk R4).
//
// Studio runs `blender-mcp`, and the headless Blender it starts, under a macOS sandbox profile it writes for each run of
// the lane. The profile is the security boundary of the art agent: the agent writes Python that Blender runs, so what that
// Python can touch is what the profile allows.
//
//   writes   the project's `art/` folder and the lane's scratch folder only (and /dev/null and the terminal devices)
//   reads    nothing of a file under the person's home, another account's, another disk or the shared temporary folders,
//            except the project, the `blender-mcp` package and its interpreter, the Blender application and the scratch
//            folder; the rest of the disk stays readable (the system). What cannot be hidden (ADR-3449): opening a file
//            there answers "not allowed" when it exists and "no such file" when not, so a guessed name can be confirmed
//   links    no hard link or clone of a file it may not read, and no symbolic link in the project
//   exec     only the `blender-mcp` launcher, its interpreter and Blender
//   network  none at all, localhost included (the person's own Blender listens there for its MCP add-on), except the
//            localhost ports a lane names (Houdini's licence server)
//   signals  only to the run's own processes; never to Studio or any other process of the person's (ADR-3090)
//   launch   nothing through Launch Services, launchd or an Apple event: what those start is no child of the run's and
//            has no sandbox (ADR-3193)
//   never    `<home>/.claude`, `<home>/Library/Keychains` and `/Library/Keychains` (no read, no write, whatever any rule
//            above says), the Security server's Mach services (the Keychain's other door), the preferences daemon
//            cfprefsd (preference saves go through it, not through a file the run opens, and it writes the person's
//            real ~/Library/Preferences whatever HOME says), and any further folder a lane names (Houdini's own
//            preferences)
//   gpu      open, unless a lane asks for it closed (Houdini runs without it; Blender cannot, see below)
//
// What it cannot do: stop Blender using the GPU. Blender probes Metal at start-up and crashes when IOKit is denied, so
// CPU-only is the prelude's rule (ai/art_lane), not this wall (risk R5).
//
// `sandbox-exec` is deprecated by Apple but works on macOS 26; this file is the one place that knows about it, so a
// replacement changes nothing else (R4). Nothing here reads a file's contents, the environment or a credential.

#include "core/error.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace avgen::ai {

inline constexpr const char* kSandboxExec = "/usr/bin/sandbox-exec";

struct ArtSandbox {
    std::filesystem::path home;    // the person's home folder
    std::filesystem::path project; // the open project's folder: readable
    std::filesystem::path art;     // <project>/art: readable and writable
    std::filesystem::path scratch; // the lane's own folder: readable and writable (HOME, TMPDIR, Blender's user folders)
    // Folders (or files) whose contents may be read: the blender-mcp package, its interpreter, the Blender application.
    std::vector<std::filesystem::path> readRoots;
    // Programs by the names the run starts them with, where those may be links (`~/.local/bin/blender-mcp`, a virtual
    // environment's `python3`): each link on the way can be followed. Opens nothing by itself.
    std::vector<std::filesystem::path> names;
    // What may be executed: a file is matched exactly, a folder by everything under it.
    std::vector<std::filesystem::path> executables;
    // Localhost TCP ports the run may connect to (a licence server). Empty: no network at all.
    std::vector<int> localTcpPorts;
    // Deny IOKit, which is how a process reaches the GPU. Only for apps that run without it.
    bool denyGpu = false;
    // Further locations no rule can open (an app's own preference folder), on top of artSandboxDenied(home).
    std::vector<std::filesystem::path> neverOpen;
    // Name prefixes no rule can open: every path that starts with one ("<home>/Library/Preferences/com.adobe." closes
    // each com.adobe.* file there, loose files a folder rule cannot name).
    std::vector<std::filesystem::path> neverOpenPrefixes;
    // This run's mark (ai/run_processes), by which every process of it can be found and stopped. Empty: none.
    std::string runMark;
};

// The locations no rule can open, for `home`: `<home>/.claude`, `<home>/Library/Keychains`, `/Library/Keychains`.
[[nodiscard]] std::vector<std::filesystem::path> artSandboxDenied(const std::filesystem::path& home);

// The profile text (SBPL). Every path is made absolute and resolved (the kernel matches resolved paths: a symlinked
// interpreter is allowed under its real name). Refuses an empty or relative path, a path the profile language cannot
// quote safely (a double quote, a backslash or a control character), an art folder outside the project, a scratch or
// art folder inside one of the never-open locations, and a port outside 1..65535.
[[nodiscard]] Result<std::string> artSandboxProfile(const ArtSandbox& sandbox);

// The looser wall for an application that cannot run in the sandbox above, because its licence, its preferences and its own
// folders are the person's (Painter, Sampler; ADR-3457): a normal launch, but that nothing of the person's is opened. Closed
// for reading, writing and a second name: every home folder and other disk, and in the home's Library what programs other
// than the application keep for the person (Application Support, mail, messages, browsers, cloud folders, containers). Open:
// the rest of Library (preferences, caches, the Keychain, which the licence needs), Adobe's folders, the shared temporary
// folders, and what the run names. The rules are the ones the real Painter 12.2 and Sampler 6.1 finished a job under.
struct PersonalWall {
    std::filesystem::path home; // empty: the account's
    std::filesystem::path job;  // the run's own folder: readable and writable
    std::vector<std::filesystem::path> readRoots; // the application's bundle
    bool denyNetwork = false;   // no outbound network, localhost included
    std::string runMark;
};
[[nodiscard]] Result<std::string> personalWallProfile(const PersonalWall& wall);

// `sandbox-exec -f <profile> <argv...>`.
[[nodiscard]] std::vector<std::string> sandboxedArgv(const std::filesystem::path& profile, const std::vector<std::string>& argv);

// Whether this machine can run the sandbox at all (macOS with `sandbox-exec`). The art lane is off without it.
[[nodiscard]] bool artSandboxSupported();

} // namespace avgen::ai
