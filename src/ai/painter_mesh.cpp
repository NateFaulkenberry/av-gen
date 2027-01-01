#include "ai/painter_mesh.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <map>
#include <set>

namespace avgen::ai {

namespace {

constexpr std::size_t kLongestName = 48;

bool blank(char c) { return c == ' ' || c == '\t' || c == '\r'; }

std::string safeName(std::string_view given) {
    std::string out;
    for (const char c : given.substr(0, kLongestName)) {
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        out += plain ? c : '_';
    }
    return out.empty() || out.find_first_not_of('_') == std::string::npos ? std::string("material") : out;
}

// Letter case does not tell two files apart on a Mac's disk.
std::string folded(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return s;
}

} // namespace

Result<PainterMesh> cleanPainterMesh(std::string_view obj, std::string_view library) {
    PainterMesh out;
    out.obj.reserve(obj.size() + 64);
    out.obj = fmt::format("mtllib {}\n", library);
    std::map<std::string, std::string, std::less<>> given; // the file's own name -> ours
    std::set<std::string> taken;
    std::size_t faces = 0;
    std::string joined;
    for (std::size_t at = 0; at < obj.size();) {
        const std::size_t end = std::min(obj.find('\n', at), obj.size());
        std::string_view line = obj.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && blank(line.back())) {
            line.remove_suffix(1);
        }
        if (!line.empty() && line.back() == '\\') { // goes on in the next line
            joined.append(line.substr(0, line.size() - 1)) += ' ';
            continue;
        }
        if (!joined.empty()) {
            joined.append(line);
            line = joined;
        }
        while (!line.empty() && blank(line.front())) {
            line.remove_prefix(1);
        }
        const std::size_t gap = std::min(line.find_first_of(" \t"), line.size());
        const std::string_view word = line.substr(0, gap);
        std::string_view rest = line.substr(gap);
        while (!rest.empty() && blank(rest.front())) {
            rest.remove_prefix(1);
        }
        const bool numbers = word == "v" || word == "vt" || word == "vn";
        if (numbers || word == "f") {
            if (rest.empty() || rest.find_first_not_of(numbers ? "0123456789+-.eE \t" : "0123456789-/ \t") != std::string_view::npos) {
                return fail("the model is not a readable OBJ");
            }
            faces += word == "f" ? 1 : 0;
            out.obj.append(word).append(" ").append(rest) += '\n';
        } else if (word == "s") { // smoothing: a number or "off"
            if (rest == "off" || (!rest.empty() && rest.find_first_not_of("0123456789") == std::string_view::npos)) {
                out.obj.append("s ").append(rest) += '\n';
            }
        } else if (word == "o" || word == "g") {
            out.obj.append(word).append(" ").append(safeName(rest)) += '\n';
        } else if (word == "usemtl") {
            auto known = given.find(rest);
            if (known == given.end()) {
                const std::string base = safeName(rest);
                std::string name = base;
                for (int n = 2; !taken.insert(folded(name)).second; ++n) {
                    name = fmt::format("{}_{}", base, n);
                }
                out.names.push_back(name);
                out.materials += fmt::format("newmtl {}\nKd 0.8 0.8 0.8\n", name);
                known = given.emplace(std::string(rest), name).first;
            }
            out.obj += "usemtl " + known->second + '\n';
        }
        // Everything else is left out: a material library, a comment, a curve, what this does not know.
        joined.clear();
    }
    if (faces == 0) {
        return fail("the model has no faces");
    }
    return out;
}

} // namespace avgen::ai
