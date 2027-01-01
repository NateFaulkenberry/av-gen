#include "ai/art_sandbox.hpp"

#include "take/take_audio.hpp"

#include "ai/run_processes.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <set>
#include <system_error>

#include <pwd.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;

namespace {

// The resolved form the kernel matches against: absolute, symlinks followed for the part that exists, no `.` or `..`.
Result<fs::path> resolved(const fs::path& p, const char* what) {
    if (p.empty() || p.is_relative()) {
        return fail("art sandbox: the {} path '{}' is not absolute", what, p.string());
    }
    std::error_code ec;
    fs::path out = fs::weakly_canonical(p, ec);
    if (ec) {
        return fail("art sandbox: cannot resolve the {} path '{}': {}", what, p.string(), ec.message());
    }
    const std::string s = out.string();
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\' || u < 0x20 || u == 0x7f) {
            return fail("art sandbox: the {} path '{}' has a character the profile cannot quote", what, p.string());
        }
    }
    // A trailing separator would make `subpath` match nothing.
    if (out.has_relative_path() && out.filename().empty()) {
        out = out.parent_path();
    }
    return out;
}

bool within(const fs::path& p, const fs::path& root) {
    const auto [r, q] = std::mismatch(root.begin(), root.end(), p.begin(), p.end());
    return r == root.end();
}

// The folders and links the kernel goes through to reach `p`, links followed, `p` itself among them.
void onTheWay(const fs::path& p, std::set<fs::path>& out, int hops = 0) {
    fs::path at = "/";
    for (const fs::path& part : p.lexically_normal().relative_path()) {
        if (part.empty()) {
            continue;
        }
        at /= part;
        out.insert(at);
        std::error_code ec;
        if (fs::is_symlink(fs::symlink_status(at, ec)) && hops < 16) {
            const fs::path target = fs::read_symlink(at, ec);
            if (ec) {
                return;
            }
            onTheWay(target.is_absolute() ? target : at.parent_path() / target, out, hops + 1);
            at = fs::weakly_canonical(at, ec);
        }
    }
}

std::string quoted(const fs::path& p) { return fmt::format("\"{}\"", p.string()); }

} // namespace

std::vector<fs::path> artSandboxDenied(const fs::path& home) {
    return {home / ".claude", home / "Library" / "Keychains", fs::path("/Library/Keychains")};
}

Result<std::string> artSandboxProfile(const ArtSandbox& sandbox) {
    auto home = resolved(sandbox.home, "home");
    auto project = resolved(sandbox.project, "project");
    auto art = resolved(sandbox.art, "art");
    auto scratch = resolved(sandbox.scratch, "scratch");
    for (auto* r : {&home, &project, &art, &scratch}) {
        if (!*r) {
            return std::unexpected(r->error());
        }
    }
    if (!within(*art, *project)) {
        return fail("art sandbox: the art folder '{}' is not inside the project '{}'", art->string(), project->string());
    }
    std::vector<fs::path> denied;
    std::vector<fs::path> neverOpen = artSandboxDenied(*home);
    neverOpen.insert(neverOpen.end(), sandbox.neverOpen.begin(), sandbox.neverOpen.end());
    for (const fs::path& d : neverOpen) {
        auto r = resolved(d, "denied");
        if (!r) {
            return std::unexpected(r.error());
        }
        denied.push_back(*r);
    }
    for (const fs::path& d : denied) {
        for (const fs::path* writable : {&*art, &*scratch}) {
            if (within(*writable, d) || within(d, *writable)) {
                return fail("art sandbox: '{}' overlaps '{}', which is never opened", writable->string(), d.string());
            }
        }
    }
    // A read or exec root that holds the home folder would undo the home deny (a launcher whose interpreter is
    // /bin/sh names "/"): refused. The project alone may be anywhere: it is the person's choice, and the never-open
    // locations stay closed whatever it holds.
    const auto holdsHome = [&](const fs::path& p) { return within(*home, p); };
    std::vector<fs::path> reads{*project};
    for (const fs::path& r : sandbox.readRoots) {
        auto p = resolved(r, "read");
        if (!p) {
            return std::unexpected(p.error());
        }
        if (holdsHome(*p)) {
            return fail("art sandbox: the read root '{}' holds the home folder", p->string());
        }
        reads.push_back(*p);
    }
    std::vector<std::string> execs;
    for (const fs::path& e : sandbox.executables) {
        auto p = resolved(e, "executable");
        if (!p) {
            return std::unexpected(p.error());
        }
        if (holdsHome(*p)) {
            return fail("art sandbox: the executable root '{}' holds the home folder", p->string());
        }
        std::error_code ec;
        const bool folder = fs::is_directory(*p, ec);
        execs.push_back(fmt::format("({} {})", folder ? "subpath" : "literal", quoted(*p)));
        reads.push_back(*p);
    }

    // A prefix is matched as a string, so it is checked as one: it may not begin the art or scratch folder, and they may
    // not begin it.
    std::vector<std::string> prefixes;
    for (const fs::path& raw : sandbox.neverOpenPrefixes) {
        if (raw.empty() || raw.is_relative()) {
            return fail("art sandbox: the never-open prefix '{}' is not absolute", raw.string());
        }
        // Resolve the folder part (the kernel matches resolved paths) and keep the name part as written.
        auto folder = resolved(raw.parent_path(), "never-open prefix");
        if (!folder) {
            return std::unexpected(folder.error());
        }
        const std::string name = raw.filename().string();
        for (const char c : name) {
            const auto u = static_cast<unsigned char>(c);
            if (c == '"' || c == '\\' || u < 0x20 || u == 0x7f) {
                return fail("art sandbox: the never-open prefix '{}' has a character the profile cannot quote", raw.string());
            }
        }
        const std::string p = (*folder / name).string();
        for (const fs::path* writable : {&*art, &*scratch}) {
            const std::string w = writable->string();
            if (w.starts_with(p) || p.starts_with(w + "/")) {
                return fail("art sandbox: '{}' overlaps the never-open prefix '{}'", w, p);
            }
        }
        prefixes.push_back(p);
    }
    for (const int port : sandbox.localTcpPorts) {
        if (port < 1 || port > 65535) {
            return fail("art sandbox: the port {} is not a TCP port", port);
        }
    }

    std::string out;
    out += "(version 1)\n";
    out += ";; AV Gen art lane (ADR-2419). Generated for one run of the lane; never edited by hand.\n";
    out += "(allow default)\n";
    out += ";; No network, localhost included: the person's own Blender listens there.\n";
    out += "(deny network*)\n";
    if (!sandbox.localTcpPorts.empty()) {
        out += ";; ...but for the localhost ports the lane names (an app's licence server).\n";
        out += "(allow network-outbound";
        for (const int port : sandbox.localTcpPorts) {
            out += fmt::format(" (remote ip \"localhost:{}\")", port);
        }
        out += ")\n";
    }
    if (sandbox.denyGpu) {
        out += ";; No GPU: IOKit is how a process reaches it.\n";
        out += "(deny iokit-open)\n";
    }
    out += ";; Writes: the art folder and the scratch folder only.\n";
    out += "(deny file-write*)\n";
    out += "(allow file-write* (literal \"/dev/null\") (literal \"/dev/zero\") (literal \"/dev/dtracehelper\") "
           "(regex #\"^/dev/tty\") (regex #\"^/dev/fd/\"))\n";
    // Where people's files are: this home folder, other accounts, other disks and the folders every program shares. Neither
    // what is in a file there nor what is known about it (its size, its dates) is the run's, but for what the lane names; the
    // folders above those are only passed through.
    std::string personal = fmt::format(" (subpath {})", quoted(*home));
    for (const char* place : {"/Users", "/Volumes", "/private/tmp", "/private/var/tmp", "/private/var/folders"}) {
        personal += fmt::format(" (subpath \"{}\")", place);
    }
    std::string mayRead;
    std::set<fs::path> above;
    reads.push_back(*scratch);
    for (const fs::path& r : reads) {
        mayRead += fmt::format(" (subpath {})", quoted(r));
        onTheWay(r, above);
    }
    for (const auto* given : {&sandbox.readRoots, &sandbox.executables, &sandbox.names}) {
        for (const fs::path& p : *given) {
            onTheWay(p, above);
        }
    }
    std::erase_if(above, [](const fs::path& p) { return !resolved(p, "link").has_value(); }); // one the profile cannot quote
    out += ";; Reads: nothing of the person's but what the lane needs. (The operation names must match: an allow of\n";
    out += ";; file-read* does not undo a deny of file-read-data.)\n";
    out += "(deny file-read-data file-read-metadata" + personal + ")\n";
    out += "(allow file-read-data file-read-metadata" + mayRead + ")\n";
    if (!above.empty()) {
        out += "(allow file-read-metadata";
        for (const fs::path& p : above) {
            out += fmt::format(" (literal {})", quoted(p));
        }
        out += ")\n";
    }
    out += fmt::format("(allow file-read-data file-write* (subpath {}) (subpath {}))\n", quoted(*art), quoted(*scratch));
    out += ";; No second name for a file from elsewhere, no copy of one that needs no reading, and no link in the project: a\n";
    out += ";; link there would be followed later, by a program that may read more than this run.\n";
    out += "(deny file-link file-clone)\n(allow file-link file-clone" + mayRead + ")\n";
    out += fmt::format("(deny file-write-create (require-all (vnode-type SYMLINK) (subpath {})))\n", quoted(*art));
    out += ";; Exec: the server, its interpreter and Blender.\n";
    out += "(deny process-exec)\n";
    if (!execs.empty()) {
        out += "(allow process-exec";
        for (const std::string& e : execs) {
            out += " " + e;
        }
        out += ")\n";
    }
    out += ";; Starting: only by exec, above. An application opened through Launch Services, a launchd job or another\n";
    out += ";; application asked by an Apple event is no child of this run: it would have no sandbox and outlive the run.\n";
    out += "(deny lsopen)\n(deny job-creation)\n(deny appleevent-send)\n";
    out += ";; Signals: only to the run's own processes (the apps it started), never to the person's (ADR-3090).\n";
    out += "(deny signal)\n";
    out += "(allow signal (target same-sandbox))\n";
    out += ";; Never, whatever the rules above allow: Claude Code's folder, the Keychains and any app folder the lane names.\n";
    out += "(deny file-read-data file-read-metadata file-write*";
    for (const fs::path& d : denied) {
        out += fmt::format(" (subpath {})", quoted(d));
    }
    for (const std::string& p : prefixes) {
        out += fmt::format(" (prefix \"{}\")", p);
    }
    out += ")\n";
    out += ";; Never: a recording's audio (ADR-3336), in the project or anywhere else; nor another name for it.\n";
    out += fmt::format("(deny file-read-data file-link file-write* (regex #\"{}\"))\n", take::kTakeAudioSandboxRegex);
    out += fmt::format("(deny file-clone (literal {}) (regex #\"{}\"))\n", quoted(*project), take::kTakeFolderSandboxRegex);
    out += "(deny mach-lookup (global-name \"com.apple.SecurityServer\") (global-name \"com.apple.securityd\") "
           "(global-name \"com.apple.secd\") (global-name \"com.apple.security.agent\"))\n";
    out += ";; Preferences: an app saves them through the cfprefsd daemon, which writes ~/Library/Preferences itself, so no\n";
    out += ";; file rule above covers them. Closed here: a run's preference saves fail and nothing of the person's changes.\n";
    out += "(deny mach-lookup (global-name \"com.apple.cfprefsd.daemon\") (global-name \"com.apple.cfprefsd.agent\"))\n";
    if (!sandbox.runMark.empty()) {
        for (const char c : sandbox.runMark) {
            if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '.' && c != '-') {
                return fail("art sandbox: the run's mark '{}' has a character the profile cannot quote", sandbox.runMark);
            }
        }
        out += ";; This run's mark: a service nobody offers, denied here alone, by which Studio finds the run's processes.\n";
        out += runMarkRule(sandbox.runMark);
    }
    return out;
}

Result<std::string> personalWallProfile(const PersonalWall& wall) {
    fs::path given = wall.home;
    if (given.empty()) {
        const passwd* me = ::getpwuid(::getuid());
        given = me != nullptr && me->pw_dir != nullptr ? fs::path(me->pw_dir) : fs::path{};
    }
    const auto home = resolved(given, "home");
    const auto job = resolved(wall.job, "job");
    if (!home) {
        return std::unexpected(home.error());
    }
    if (!job) {
        return std::unexpected(job.error());
    }
    if (within(*home, *job)) {
        return fail("art sandbox: the job's folder '{}' holds the home folder", job->string());
    }
    std::string reads;
    for (const fs::path& r : wall.readRoots) {
        const auto p = resolved(r, "read");
        if (!p) {
            return std::unexpected(p.error());
        }
        if (within(*home, *p)) {
            return fail("art sandbox: the read root '{}' holds the home folder", p->string());
        }
        reads += fmt::format(" (subpath {})", quoted(*p));
    }
    const fs::path library = *home / "Library";
    const fs::path support = library / "Application Support";
    const auto all = [](const std::vector<fs::path>& places) {
        std::string out;
        for (const fs::path& p : places) {
            out += fmt::format(" (subpath {})", quoted(p));
        }
        return out;
    };
    constexpr const char* kTouch = "file-read-data file-write* file-link file-clone";
    std::string out = "(version 1)\n"
                      ";; AV Gen: an application as a normal launch, with the person's files closed (ADR-3457).\n"
                      "(allow default)\n";
    if (wall.denyNetwork) {
        out += "(deny network-outbound (remote ip))\n";
    }
    // The last rule that matches counts.
    out += fmt::format("(deny {}{})\n", kTouch, all({*home, "/Users", "/Volumes"}));
    out += fmt::format("(allow {}{})\n", kTouch, all({library, *home / "Documents" / "Adobe", "/Users/Shared/Adobe"}));
    out += fmt::format("(allow file-read-data (literal \"/Users\") (literal {}) (literal {}) (literal {}))\n", quoted(*home),
                       quoted(*home / "Documents"), quoted(*home / ".CFUserTextEncoding"));
    std::vector<fs::path> closed{support};
    for (const char* name : {"Mail", "Messages", "Safari", "Cookies", "Calendars", "Reminders", "Photos", "Mobile Documents",
                             "CloudStorage", "Containers", "Group Containers", "Google"}) {
        closed.push_back(library / name);
    }
    out += fmt::format("(deny {}{})\n", kTouch, all(closed));
    out += fmt::format("(allow {}{} (literal {}))\n", kTouch,
                       all({support / "Adobe", support / "com.adobe.dunamis", support / "CrashReporter"}), quoted(support));
    if (!reads.empty()) {
        out += "(allow file-read-data" + reads + ")\n";
    }
    out += fmt::format("(allow {}{})\n", kTouch, all({*job}));
    return out + runMarkRule(wall.runMark);
}

std::vector<std::string> sandboxedArgv(const fs::path& profile, const std::vector<std::string>& argv) {
    std::vector<std::string> out{kSandboxExec, "-f", profile.string()};
    out.insert(out.end(), argv.begin(), argv.end());
    return out;
}

bool artSandboxSupported() {
#if defined(__APPLE__)
    return ::access(kSandboxExec, X_OK) == 0;
#else
    return false;
#endif
}

} // namespace avgen::ai
