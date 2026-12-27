#include "ai/read_guard.hpp"

#include "take/take_audio.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <string_view>

#ifdef __APPLE__
#include <fcntl.h>
#include <sys/param.h>
#include <unistd.h>
#endif

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

bool within(const fs::path& inner, const fs::path& outer) {
    auto a = inner.begin();
    for (auto b = outer.begin(); b != outer.end(); ++b, ++a) {
        if (b->empty()) {
            continue;
        }
        if (a == inner.end() || *a != *b) {
            return false;
        }
    }
    return true;
}

fs::path resolve(const fs::path& p) {
    std::error_code ec;
    fs::path r = fs::weakly_canonical(p, ec);
    if (ec) {
        return {};
    }
    std::string s = r.lexically_normal().string();
    while (s.size() > 1 && s.back() == '/') {
        s.pop_back();
    }
    return fs::path(s);
}

std::string shellQuote(const std::string& s) {
    std::string out = "'";
    for (const char c : s) {
        out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    }
    return out + "'";
}

const char* const kRecordingRefusal =
    "A recording's audio may never be read. The rest of a take (what was played, and when) can be read.";
const char* const kSearchRefusal =
    "This search would reach a recording's audio, which may never be read. Search one file, a folder without recordings, "
    "or one kind of file, for example with the glob *.json.";
const char* const kUndecided = "This could not be checked for a recording's audio, so it is refused.";

// The path as the disk names it: links followed, and letters as stored (the disk ignores their case). A path that does
// not exist keeps its own spelling.
fs::path onDisk(const fs::path& p) {
#ifdef __APPLE__
    const int fd = ::open(p.c_str(), O_EVTONLY | O_NONBLOCK);
    if (fd >= 0) {
        char name[MAXPATHLEN] = {};
        const bool named = ::fcntl(fd, F_GETPATH, name) == 0;
        ::close(fd);
        return named ? fs::path(name) : fs::path{};
    }
#endif
    return resolve(p);
}

bool namedTakes(const fs::path& folder) {
    std::string s = folder.filename().string();
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s == "takes";
}

// A file filter that cannot match a recording: `*.<ext>` or `**/*.<ext>`, or a known text file type.
bool narrowedAwayFromAudio(const json& input) {
    if (input.contains("glob")) {
        if (!input["glob"].is_string()) {
            return false;
        }
        std::string_view g = input["glob"].get_ref<const std::string&>();
        if (g.starts_with("**/")) {
            g.remove_prefix(3);
        }
        if (!g.starts_with("*.") || g.size() == 2) {
            return false;
        }
        std::string ext(g.substr(2));
        for (char& c : ext) {
            if (std::isalnum(static_cast<unsigned char>(c)) == 0) {
                return false;
            }
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return ext != "wav";
    }
    if (input.contains("type") && input["type"].is_string()) {
        for (const char* text : {"json", "md", "markdown", "txt", "toml", "yaml", "py", "cpp", "c", "js", "ts"}) {
            if (input["type"].get_ref<const std::string&>() == text) {
                return true;
            }
        }
    }
    return false;
}

// "" when nothing under `folder` is, or leads to, a recording's audio. Bounded: a folder too large to look through is
// not decided, and so refused.
std::string searchRefusal(const fs::path& folder) {
    constexpr std::size_t kMostEntries = 200000;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    std::error_code ec;
    fs::recursive_directory_iterator it(folder, ec);
    std::size_t seen = 0;
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (++seen > kMostEntries || (seen % 1024 == 0 && std::chrono::steady_clock::now() > until)) {
            return kUndecided;
        }
        if (take::isTakeAudio(it->path())) {
            return kSearchRefusal;
        }
        std::error_code linkEc;
        if (it->is_symlink(linkEc)) {
            const fs::path to = onDisk(it->path());
            if (take::isTakeAudio(to) || namedTakes(to) || namedTakes(to.parent_path())) {
                return kSearchRefusal;
            }
        }
    }
    return ec ? std::string(kUndecided) : std::string();
}

} // namespace

std::string takeAudioRefusal(const json& in) {
    if (!in.is_object() || !in.contains("tool_name") || !in["tool_name"].is_string() || !in.contains("tool_input") ||
        !in["tool_input"].is_object()) {
        return kUndecided;
    }
    const std::string tool = in["tool_name"].get<std::string>();
    const json& input = in["tool_input"];
    const std::string cwd = in.contains("cwd") && in["cwd"].is_string() ? in["cwd"].get<std::string>() : std::string{};
    if (tool != "Read" && tool != "Glob" && tool != "Grep") {
        return kUndecided;
    }
    const char* key = tool == "Read" ? "file_path" : "path";
    std::string target = tool == "Read" ? std::string() : cwd;
    if (input.contains(key)) {
        if (!input[key].is_string()) {
            return kUndecided;
        }
        target = input[key].get<std::string>();
    }
    if (target.empty()) {
        return kUndecided;
    }
    if (target == "~" || target.starts_with("~/")) {
        const char* home = std::getenv("HOME");
        if (home == nullptr || *home != '/') {
            return kUndecided;
        }
        target = std::string(home) + target.substr(1);
    } else if (target.front() == '~') {
        return kUndecided;
    }
    fs::path p(target);
    if (p.is_relative()) {
        if (cwd.empty() || cwd.front() != '/') {
            return kUndecided;
        }
        p = fs::path(cwd) / p;
    }
    std::error_code ec;
    const fs::file_status status = fs::status(p, ec);
    if (ec && status.type() != fs::file_type::not_found) {
        return kUndecided;
    }
    const fs::path real = onDisk(p);
    if (real.empty()) {
        return kUndecided;
    }
    if (take::isTakeAudio(p) || take::isTakeAudio(real)) {
        return kRecordingRefusal;
    }
    // Glob answers with names only. Grep reads what is inside: a folder is looked through first.
    if (tool == "Grep" && fs::is_directory(status) && !narrowedAwayFromAudio(input)) {
        return searchRefusal(real);
    }
    return {};
}

std::string takeGuardShellCommand(const fs::path& executable) {
    return shellQuote(executable.string()) + " " + kReadGuardCommand + " " + kReadGuardTakesOnly + " || exit 2";
}

std::string readGuardRefusal(const json& in, const fs::path& root) { return readGuardRefusal(in, std::vector<fs::path>{root}); }

std::string readGuardRefusal(const json& in, const std::vector<fs::path>& roots) {
    if (!in.is_object() || !in.contains("tool_name") || !in["tool_name"].is_string()) {
        return "the read guard could not read the call";
    }
    const std::string tool = in["tool_name"].get<std::string>();
    const json input = in.value("tool_input", json::object());
    if (!input.is_object()) {
        return "the read guard could not read the call";
    }
    const std::string cwd = in.contains("cwd") && in["cwd"].is_string() ? in["cwd"].get<std::string>() : std::string{};
    std::string target;
    if (tool == "Read") {
        if (!input.contains("file_path") || !input["file_path"].is_string()) {
            return "the read guard could not read the call";
        }
        target = input["file_path"].get<std::string>();
    } else if (tool == "Glob" || tool == "Grep") {
        target = input.contains("path") && input["path"].is_string() ? input["path"].get<std::string>() : cwd;
        // A pattern that names its own place could reach outside `path`.
        for (const char* key : {"pattern", "glob"}) {
            if (tool == "Grep" && std::string_view(key) == "pattern") {
                continue; // Grep's pattern is the text searched for, not a place
            }
            if (input.contains(key) && input[key].is_string()) {
                const std::string p = input[key].get<std::string>();
                if (!p.empty() && (p.front() == '/' || p.front() == '~' || p.find("..") != std::string::npos)) {
                    return "the art agent may only look inside the project folder";
                }
            }
        }
    } else {
        return "the read guard does not know the tool " + tool;
    }
    if (target.empty()) {
        return "the read guard could not read the call";
    }
    if (target.front() == '~') {
        return "the art agent may only read inside the project folder";
    }
    fs::path p(target);
    if (p.is_relative()) {
        if (cwd.empty() || cwd.front() != '/') {
            return "the read guard could not read the call";
        }
        p = fs::path(cwd) / p;
    }
    const fs::path real = resolve(p);
    if (const std::string why = takeAudioRefusal(in); !why.empty()) {
        return why; // ADR-3336
    }
    if (!real.empty()) {
        for (const fs::path& root : roots) {
            const fs::path base = resolve(root);
            if (!base.empty() && base.is_absolute() && within(real, base)) {
                return {};
            }
        }
    }
    return "the art agent may only read inside the project folder";
}

int runAgentReadGuard(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "the read guard needs the project folder\n";
        return 2;
    }
    if (std::string_view(argv[2]) == kReadGuardTakesOnly) {
        const std::string text((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
        const std::string why = takeAudioRefusal(json::parse(text, nullptr, false));
        if (!why.empty()) {
            std::cerr << why << "\n";
            return 2;
        }
        return 0;
    }
    std::vector<fs::path> roots;
    for (int i = 2; i < argc; ++i) {
        if (argv[i] == nullptr || argv[i][0] != '/') {
            std::cerr << "the read guard needs absolute folders\n";
            return 2;
        }
        roots.emplace_back(argv[i]);
    }
    const std::string text((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
    const json in = json::parse(text, nullptr, false);
    const std::string why = readGuardRefusal(in, roots);
    if (!why.empty()) {
        std::cerr << why << "\n";
        return 2;
    }
    return 0;
}

std::string readGuardShellCommand(const fs::path& executable, const fs::path& root, const std::vector<fs::path>& alsoReadable) {
    std::string out = shellQuote(executable.string()) + " " + kReadGuardCommand + " " + shellQuote(root.string());
    for (const fs::path& extra : alsoReadable) {
        out += " " + shellQuote(extra.string());
    }
    return out + " || exit 2";
}

} // namespace avgen::ai
