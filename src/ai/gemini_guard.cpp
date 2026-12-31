#include "ai/gemini_guard.hpp"

#include "ai/file_access.hpp"
#include "take/take_audio.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string_view>

#include <fcntl.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

const char* const kUndecided = "AV Gen could not check this call, so it is refused.";
const char* const kNotOffered = "AV Gen does not offer this tool. Use AV Gen's own tools, read_file or search_web.";
const char* const kNoPages = "This opens no page here. AV Gen's own web_read_page does, if you have it.";
const char* const kClosed = "AV Gen keeps that place closed. Read files in the project or in a folder the person listed; "
                            "files.list and files.search show what is there.";
const char* const kRecording = "A recording's audio may never be read. The other files of a take can be asked for with AV Gen's tools.";
const char* const kSecondName = "This file has a second name somewhere else on the disk, so it is not read. A separate copy can be.";

std::string shellQuote(const std::string& s) {
    std::string out = "'";
    for (const char c : s) {
        out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    }
    return out + "'";
}

fs::path resolved(const fs::path& p) {
    std::error_code ec;
    fs::path r = fs::weakly_canonical(p, ec);
    return ec ? fs::path{} : r;
}

// A conversation's id is one plain folder name.
bool plainId(const std::string& id) {
    return id.size() >= 8 && id.size() <= 64 &&
           std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) != 0 || c == '-'; });
}

// Whether the place `real` (links followed) is one the model may read.
std::string placeRefusal(const fs::path& real, const std::string& conversation, const GeminiGuardPolicy& policy) {
    const fs::path agy = resolved(policy.home / ".gemini");
    if (real.empty() || agy.empty()) {
        return kUndecided;
    }
    if (take::isTakeAudio(real)) {
        return kRecording;
    }
    if (pathWithin(real, agy)) {
        // The person's sign-in, settings and other chats are here. Only two folders of it are for the model.
        return pathWithin(real, agy / "antigravity-cli" / "mcp" / policy.server) ||
                       (plainId(conversation) && pathWithin(real, agy / "antigravity-cli" / "brain" / conversation))
                   ? std::string{}
                   : std::string(kClosed);
    }
    const bool inside = std::any_of(policy.folders.begin(), policy.folders.end(), [&](const fs::path& f) {
        const fs::path root = resolved(f);
        return !root.empty() && pathWithin(real, root);
    });
    const bool shut = std::any_of(policy.shut.begin(), policy.shut.end(), [&](const fs::path& s) {
        const fs::path root = resolved(s);
        return root.empty() || pathWithin(real, root);
    });
    return inside && !shut && !ClosedPlaces(policy.closed).holds(real) ? std::string{} : std::string(kClosed);
}

std::string readRefusal(const std::string& given, const std::string& conversation, const GeminiGuardPolicy& policy) {
    if (given.empty() || given.front() != '/' || given.find('\0') != std::string::npos) {
        return kClosed; // `~`, a file: address and a relative path all depend on who reads them
    }
    if (take::isTakeAudio(given)) {
        return kRecording;
    }
    // By name first: a file in a closed place is never opened, not even to look at it.
    if (std::string why = placeRefusal(resolved(given), conversation, policy); !why.empty()) {
        return why;
    }
    // Then the file itself, held open while it is judged: its path as the disk has it, and how many names it has.
    const int fd = ::open(given.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return {}; // not there, or not to be opened: agy will say so
    }
    struct stat st {};
    fs::path real;
#ifdef __APPLE__
    char name[MAXPATHLEN] = {};
    if (::fcntl(fd, F_GETPATH, name) == 0) {
        real = name;
    }
#else
    real = resolved(fs::path("/proc/self/fd") / std::to_string(fd));
#endif
    const bool known = ::fstat(fd, &st) == 0;
    ::close(fd);
    if (!known) {
        return kUndecided;
    }
    if (std::string why = placeRefusal(real, conversation, policy); !why.empty()) {
        return why;
    }
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
        return kClosed;
    }
    return S_ISREG(st.st_mode) && st.st_nlink > 1 ? std::string(kSecondName) : std::string{};
}

void answer(const std::string& refusal) {
    const json out = refusal.empty() ? json{{"decision", "allow"}} : json{{"decision", "deny"}, {"reason", refusal}};
    std::cout << out.dump(-1, ' ', false, json::error_handler_t::replace) << std::endl;
}

} // namespace

bool isGeminiServer(std::string_view name) {
    constexpr std::string_view kRole = "avgen-";
    return name == "avgen" || (name.starts_with(kRole) && name.size() > kRole.size() && name.size() < 40 &&
                               std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) != 0 || c == '-'; }));
}

json GeminiGuardPolicy::toJson() const {
    json out{{"home", home.string()}, {"folders", json::array()}, {"closed", closed}, {"shut", json::array()}, {"server", server}};
    for (const fs::path& f : folders) {
        out["folders"].push_back(f.string());
    }
    for (const fs::path& s : shut) {
        out["shut"].push_back(s.string());
    }
    return out;
}

bool parseGeminiGuardPolicy(const json& in, GeminiGuardPolicy& out) {
    const auto paths = [&](const char* key, auto& to) {
        const auto it = in.find(key);
        if (it == in.end() || !it->is_array()) {
            return false;
        }
        for (const json& p : *it) {
            if (!p.is_string() || p.get_ref<const std::string&>().empty() || p.get_ref<const std::string&>().front() != '/') {
                return false;
            }
            to.push_back(p.get<std::string>());
        }
        return true;
    };
    GeminiGuardPolicy policy;
    if (!in.is_object() || in.size() != 5 || !in.contains("home") || !in["home"].is_string() || !paths("folders", policy.folders) ||
        !paths("closed", policy.closed) || !paths("shut", policy.shut) ||
        !in.contains("server") || !in["server"].is_string() || !isGeminiServer(in["server"].get<std::string>())) {
        return false;
    }
    policy.server = in["server"].get<std::string>();
    policy.home = in["home"].get<std::string>();
    if (!policy.home.is_absolute()) {
        return false;
    }
    out = std::move(policy);
    return true;
}

std::string geminiGuardRefusal(const json& call, const GeminiGuardPolicy& policy) {
    const auto tool = call.is_object() ? call.find("toolCall") : call.end();
    if (tool == call.end() || !tool->is_object() || !tool->contains("name") || !(*tool)["name"].is_string()) {
        return kUndecided;
    }
    const std::string name = (*tool)["name"].get<std::string>();
    const json args = tool->value("args", json::object());
    if (!args.is_object()) {
        return kUndecided;
    }
    if (name == "search_web") {
        return {};
    }
    if (name == "call_mcp_tool") {
        const auto server = args.find("ServerName");
        return server != args.end() && *server == policy.server ? std::string{} : std::string(kNotOffered);
    }
    if (name != "read_file") {
        return name == "read_url_content" ? kNoPages : kNotOffered;
    }
    if (!args.contains("Path") || !args["Path"].is_string()) {
        return kUndecided;
    }
    // Nothing else in the call may name a place: a path agy starts to take under another name is not read unchecked.
    for (const auto& [key, value] : args.items()) {
        if (key != "Path" && value.is_string()) {
            const std::string& s = value.get_ref<const std::string&>();
            if (s.starts_with("/") || s.starts_with("~") || s.starts_with("file:") || s.find("..") != std::string::npos) {
                return kUndecided;
            }
        }
        if (key != "Path" && value.is_array()) {
            return kUndecided;
        }
    }
    const std::string conversation =
        call.contains("conversationId") && call["conversationId"].is_string() ? call["conversationId"].get<std::string>() : "";
    return readRefusal(args["Path"].get<std::string>(), conversation, policy);
}

int runGeminiGuard(int argc, char** argv) {
    (void)::alarm(kGeminiGuardSeconds); // it dies, and the shell around it says no
    try {
        GeminiGuardPolicy policy;
        std::ifstream file(argc == 3 ? argv[2] : "");
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (!file || !parseGeminiGuardPolicy(json::parse(text, nullptr, false), policy)) {
            answer(kUndecided);
            return 0;
        }
        const std::string call((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
        answer(geminiGuardRefusal(json::parse(call, nullptr, false), policy));
    } catch (...) {
        answer(kUndecided);
    }
    return 0;
}

std::string geminiGuardShellCommand(const fs::path& executable, const fs::path& policy) {
    const std::string no = json{{"decision", "deny"}, {"reason", kUndecided}}.dump();
    return shellQuote(executable.string()) + " " + kGeminiGuardCommand + " " + shellQuote(policy.string()) + " 2>/dev/null || echo " +
           shellQuote(no);
}

} // namespace avgen::ai
