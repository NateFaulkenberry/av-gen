#include "ai/read_guard.hpp"

#include <iostream>
#include <iterator>
#include <string_view>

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

} // namespace

std::string readGuardRefusal(const json& in, const fs::path& root) {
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
    const fs::path base = resolve(root);
    if (real.empty() || base.empty() || !base.is_absolute() || !within(real, base)) {
        return "the art agent may only read inside the project folder";
    }
    return {};
}

int runAgentReadGuard(int argc, char** argv) {
    if (argc != 3 || argv[2] == nullptr || argv[2][0] != '/') {
        std::cerr << "the read guard needs the project folder\n";
        return 2;
    }
    const std::string text((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
    const json in = json::parse(text, nullptr, false);
    const std::string why = readGuardRefusal(in, fs::path(argv[2]));
    if (!why.empty()) {
        std::cerr << why << "\n";
        return 2;
    }
    return 0;
}

std::string readGuardShellCommand(const fs::path& executable, const fs::path& root) {
    return shellQuote(executable.string()) + " " + kReadGuardCommand + " " + shellQuote(root.string()) + " || exit 2";
}

} // namespace avgen::ai
