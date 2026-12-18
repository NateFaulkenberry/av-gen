// ADR-2930: what Studio shows a person is written for a person. A string literal in src/ui or src/app (comments and log
// calls aside) never names an ADR: the number means nothing outside the repository, and the same sentence is shown in a
// tooltip, a status line, a notice or the --help text.

#include <catch2/catch_test_macros.hpp>

#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

struct Literal {
    std::size_t begin = 0;
    std::size_t end = 0;
};

bool isIdentChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

// The string literals of a C++ source, skipping comments and character literals; a raw string is one literal.
std::vector<Literal> stringLiterals(const std::string& src) {
    std::vector<Literal> out;
    const std::size_t n = src.size();
    std::size_t i = 0;
    while (i < n) {
        const char c = src[i];
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            const std::size_t nl = src.find('\n', i);
            i = nl == std::string::npos ? n : nl;
        } else if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            const std::size_t close = src.find("*/", i + 2);
            i = close == std::string::npos ? n : close + 2;
        } else if (c == 'R' && i + 1 < n && src[i + 1] == '"' && (i == 0 || !isIdentChar(src[i - 1]))) {
            const std::size_t open = src.find('(', i + 2);
            const std::string delim = open == std::string::npos ? "" : src.substr(i + 2, open - i - 2);
            const std::size_t close = open == std::string::npos ? std::string::npos : src.find(")" + delim + "\"", open);
            if (close == std::string::npos) {
                ++i;
                continue;
            }
            const std::size_t end = close + delim.size() + 2;
            out.push_back({i, end});
            i = end;
        } else if (c == '"') {
            std::size_t j = i + 1;
            while (j < n && src[j] != '"') {
                j += src[j] == '\\' ? 2 : 1;
            }
            out.push_back({i, j + 1});
            i = j + 1;
        } else if (c == '\'') {
            std::size_t j = i + 1;
            while (j < n && src[j] != '\'' && src[j] != '\n') {
                j += src[j] == '\\' ? 2 : 1;
            }
            i = j + 1;
        } else {
            ++i;
        }
    }
    return out;
}

// The statement a literal belongs to, up to the literal: after the last ';', '{' or '}'.
bool inLogCall(const std::string& src, std::size_t at) {
    const std::size_t k = src.find_last_of(";{}", at == 0 ? 0 : at - 1);
    const std::size_t from = k == std::string::npos ? 0 : k + 1;
    return src.substr(from, at - from).find("log::") != std::string::npos;
}

} // namespace

TEST_CASE("No string literal in src/ui or src/app names an ADR", "[ui][copy]") {
    const fs::path root = fs::path(AVGEN_SOURCE_DIR) / "src";
    std::size_t files = 0;
    std::vector<std::string> offenders;
    for (const char* dir : {"ui", "app"}) {
        for (const auto& entry : fs::recursive_directory_iterator(root / dir)) {
            const std::string ext = entry.path().extension().string();
            if (!entry.is_regular_file() || (ext != ".cpp" && ext != ".hpp" && ext != ".mm")) {
                continue;
            }
            ++files;
            const std::string src = readFile(entry.path());
            if (src.find("ADR-") == std::string::npos) {
                continue;
            }
            for (const Literal& lit : stringLiterals(src)) {
                const std::string text = src.substr(lit.begin, lit.end - lit.begin);
                if (text.find("ADR-") == std::string::npos || inLogCall(src, lit.begin)) {
                    continue;
                }
                std::size_t line = 1;
                for (std::size_t p = 0; p < lit.begin; ++p) {
                    line += src[p] == '\n' ? 1 : 0;
                }
                offenders.push_back(fs::relative(entry.path(), root.parent_path()).string() + ":" +
                                    std::to_string(line) + "  " + text.substr(0, 90));
            }
        }
    }
    REQUIRE(files > 100); // the scan found the source tree
    INFO("A user-visible string names an ADR; say what the control does instead.");
    for (const std::string& o : offenders) {
        INFO(o);
    }
    CHECK(offenders.empty());
}

TEST_CASE("The Advanced workspace is described to a person", "[ui][copy]") {
    // The wording is the contract: a person reads this tooltip before the first time they open the workspace.
    const std::string src = readFile(fs::path(AVGEN_SOURCE_DIR) / "src/ui/shell/workspaces.cpp");
    CHECK(src.find("Every panel: world building, sequencing, graph, MIDI and diagnostics") != std::string::npos);
    CHECK(src.find("engineering panel") == std::string::npos);
}
