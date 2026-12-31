#include "shaders/shader_safety.hpp"

#include "shaders/surface_shader.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <map>
#include <regex>
#include <set>
#include <string_view>

namespace avgen::shaders {

namespace {

using nlohmann::json;

enum class TokenKind : std::uint8_t { Ident, Number, Punct };

struct Token {
    TokenKind kind = TokenKind::Punct;
    std::string text;
    std::size_t line = 1; // of the text tokenised (body line for the body)
    std::size_t column = 1;
};

bool identStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_'; }
bool identChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

// WGSL tokens with comments removed (line and block comments, block comments nest). '<<' and '>>' are never joined, so
// a template's closing '>>' reads as two closers.
std::vector<Token> tokenize(std::string_view text) {
    std::vector<Token> out;
    std::size_t line = 1;
    std::size_t lineStart = 0;
    std::size_t i = 0;
    const auto push = [&](TokenKind kind, std::size_t from, std::size_t to) {
        out.push_back(Token{kind, std::string(text.substr(from, to - from)), line, from - lineStart + 1});
    };
    while (i < text.size()) {
        const char c = text[i];
        if (c == '\n') {
            ++line;
            ++i;
            lineStart = i;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            while (i < text.size() && text[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            int depth = 0;
            while (i < text.size()) {
                if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '*') {
                    ++depth;
                    i += 2;
                } else if (text[i] == '*' && i + 1 < text.size() && text[i + 1] == '/') {
                    --depth;
                    i += 2;
                    if (depth == 0) {
                        break;
                    }
                } else {
                    if (text[i] == '\n') {
                        ++line;
                        lineStart = i + 1;
                    }
                    ++i;
                }
            }
            continue;
        }
        if (identStart(c)) {
            const std::size_t from = i;
            while (i < text.size() && identChar(text[i])) {
                ++i;
            }
            push(TokenKind::Ident, from, i);
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c)) != 0 ||
            (c == '.' && i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1])) != 0)) {
            const std::size_t from = i;
            if (c == '0' && i + 1 < text.size() && (text[i + 1] == 'x' || text[i + 1] == 'X')) {
                i += 2;
                while (i < text.size() && (std::isxdigit(static_cast<unsigned char>(text[i])) != 0 || text[i] == '.')) {
                    ++i;
                }
            } else {
                while (i < text.size() && (std::isdigit(static_cast<unsigned char>(text[i])) != 0 || text[i] == '.')) {
                    ++i;
                }
                if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
                    ++i;
                    if (i < text.size() && (text[i] == '+' || text[i] == '-')) {
                        ++i;
                    }
                    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i])) != 0) {
                        ++i;
                    }
                }
            }
            while (i < text.size() && (text[i] == 'i' || text[i] == 'u' || text[i] == 'f' || text[i] == 'h')) {
                ++i;
            }
            push(TokenKind::Number, from, i);
            continue;
        }
        static constexpr std::string_view kTwo[] = {"++", "--", "+=", "-=", "*=", "/=", "%=", "==", "!=",
                                                    "<=", ">=", "->", "&&", "||", "&=", "|=", "^="};
        bool two = false;
        if (i + 1 < text.size()) {
            const std::string_view pair = text.substr(i, 2);
            for (const std::string_view t : kTwo) {
                if (pair == t) {
                    two = true;
                    break;
                }
            }
        }
        push(TokenKind::Punct, i, i + (two ? 2 : 1));
        i += two ? 2 : 1;
    }
    return out;
}

std::optional<std::int64_t> integerLiteral(const std::string& text) {
    if (text.empty() || text.find('.') != std::string::npos) {
        return std::nullopt;
    }
    std::string digits = text;
    while (!digits.empty() && (digits.back() == 'i' || digits.back() == 'u')) {
        digits.pop_back();
    }
    const bool hex = digits.size() > 2 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X');
    if (!hex && (digits.find_first_of("eEfh") != std::string::npos)) {
        return std::nullopt;
    }
    if (digits.empty()) {
        return std::nullopt;
    }
    char* end = nullptr;
    const long long v = std::strtoll(digits.c_str(), &end, hex ? 16 : 10);
    if (end == nullptr || *end != '\0') {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(v);
}

// Index of the token closing the bracket at `open` ('(' / '{' / '['), or tokens.size().
std::size_t matching(const std::vector<Token>& t, std::size_t open) {
    const std::string& o = t[open].text;
    const std::string c = o == "(" ? ")" : o == "{" ? "}" : "]";
    int depth = 0;
    for (std::size_t i = open; i < t.size(); ++i) {
        if (t[i].kind != TokenKind::Punct) {
            continue;
        }
        if (t[i].text == o) {
            ++depth;
        } else if (t[i].text == c) {
            if (--depth == 0) {
                return i;
            }
        }
    }
    return t.size();
}

struct Function {
    std::string name;
    std::size_t bodyOpen = 0;  // '{'
    std::size_t bodyClose = 0; // '}'
};

struct Loop {
    std::size_t forToken = 0;
    std::size_t bodyOpen = 0;
    std::size_t bodyClose = 0;
    std::uint64_t trips = 0;
    bool bounded = false;
};

class BodyChecker {
public:
    BodyChecker(const std::vector<Token>& tokens, const SafetyLimits& limits, std::size_t lineOffset,
                std::vector<ShaderDiagnostic>& out)
        : t_(tokens), limits_(limits), lineOffset_(lineOffset), out_(out) {}

    void run(SafetyReport& report, bool surface = false) {
        collectModuleScope();
        if (surface) {
            checkSurfaceNames();
        }
        for (std::size_t i = 0; i < t_.size(); ++i) {
            const Token& k = t_[i];
            if (k.kind == TokenKind::Ident && (k.text == "loop" || k.text == "while")) {
                error(k, fmt::format("'{}' is not allowed in a shader layer: write a for loop with a fixed bound "
                                     "(at most {} trips), e.g. for (var i = 0; i < 16; i++)",
                                     k.text, limits_.maxLoopTrips));
            }
            if (k.kind == TokenKind::Punct && k.text == "@" && i + 1 < t_.size() &&
                (t_[i + 1].text == "group" || t_[i + 1].text == "binding")) {
                error(k, "the engine declares every binding; read the scene with inputImage, the spectrum with "
                         "audioSpectrum, the sound with audioWaveform and your pass targets by name, and declare no @group or @binding");
            }
            if (k.kind == TokenKind::Ident && k.text == "var" && i + 2 < t_.size() && t_[i + 1].text == "<" &&
                (t_[i + 2].text == "storage" || t_[i + 2].text == "workgroup" || t_[i + 2].text == "uniform")) {
                error(k, fmt::format("var<{}> is not available to a shader layer; use private or function variables",
                                     t_[i + 2].text));
            }
            if (k.kind == TokenKind::Ident && k.text == "array" && i + 1 < t_.size() && t_[i + 1].text == "<") {
                checkArray(i);
            }
            if (k.kind == TokenKind::Ident && k.text == "for") {
                checkFor(i);
            }
        }
        report.loops = loops_.size();
        const char* entry = surface ? "surface" : "mainImage";
        const auto main = functions_.find(entry);
        if (main != functions_.end()) {
            std::set<std::string> visiting;
            report.workPerPixel = cost(main->second.bodyOpen + 1, main->second.bodyClose, visiting);
            if (report.workPerPixel > limits_.maxWorkPerPixel) {
                error(t_[main->second.bodyOpen],
                      fmt::format("the loops reached from {} run about {} times per pixel, more than the {} a "
                                  "shader layer may: use fewer or shorter loops (nested loops multiply)",
                                  entry, report.workPerPixel, limits_.maxWorkPerPixel));
            }
        }
    }

private:
    // ADR-3345: what a surface shader is given and may not do. A read of a neighbouring pixel or a dropped one would
    // break the lit shader round it (its own derivatives come after the call), and it has no picture or texture to read.
    void checkSurfaceNames() {
        std::set<std::string> own;
        for (std::size_t i = 0; i + 1 < t_.size(); ++i) {
            if (t_[i].text == "fn" || t_[i].text == "struct" || t_[i].text == "alias" || t_[i].text == "const" ||
                t_[i].text == "let" || t_[i].text == "var") {
                own.insert(t_[i + 1].text);
                if ((t_[i].text == "fn" || t_[i].text == "struct" || t_[i].text == "alias") && t_[i + 1].text != "surface" &&
                    isSurfaceName(t_[i + 1].text)) {
                    error(t_[i + 1], fmt::format("'{}' is declared by the engine in a surface shader; give yours another name",
                                                 t_[i + 1].text));
                }
            }
        }
        for (std::size_t i = 0; i < t_.size(); ++i) {
            const std::string& name = t_[i].text;
            if (t_[i].kind != TokenKind::Ident || own.contains(name) || (i > 0 && t_[i - 1].text == ".")) {
                continue;
            }
            if (name == "discard") {
                error(t_[i], "a surface shader may not discard; return an opacity (a see-through material fades by it)");
            } else if (name.starts_with("dpdx") || name.starts_with("dpdy") || name.starts_with("fwidth")) {
                error(t_[i], fmt::format("'{}' is not available in a surface shader; p.pixel is the size of a pixel on the "
                                         "surface in metres, for fading detail finer than it",
                                         name));
            } else if (name.starts_with("texture") || name == "inputImage" || name == "audioSpectrum" || name == "audioWaveform" ||
                       name == "linearSampler") {
                error(t_[i], fmt::format("'{}' is not available in a surface shader; the model's own textures are already in "
                                         "`base`, and sound reaches it through sys.audio, sys.beat and its INPUTS",
                                         name));
            }
        }
    }

    void error(const Token& at, std::string message) {
        ShaderDiagnostic d;
        d.line = lineOffset_ + at.line - 1;
        d.column = at.column;
        d.message = std::move(message);
        d.where = "body";
        out_.push_back(std::move(d));
    }

    void collectModuleScope() {
        int depth = 0;
        for (std::size_t i = 0; i < t_.size(); ++i) {
            const Token& k = t_[i];
            if (k.kind == TokenKind::Punct && (k.text == "{" || k.text == "(")) {
                ++depth;
            } else if (k.kind == TokenKind::Punct && (k.text == "}" || k.text == ")")) {
                --depth;
            }
            if (depth != 0 || k.kind != TokenKind::Ident) {
                continue;
            }
            if (k.text == "const" && i + 1 < t_.size() && t_[i + 1].kind == TokenKind::Ident) {
                // const NAME [: type] = VALUE ;
                std::size_t j = i + 2;
                while (j < t_.size() && t_[j].text != "=" && t_[j].text != ";") {
                    ++j;
                }
                if (j < t_.size() && t_[j].text == "=") {
                    std::size_t end = j + 1;
                    while (end < t_.size() && t_[end].text != ";") {
                        ++end;
                    }
                    if (auto v = integerValue(j + 1, end)) {
                        consts_[t_[i + 1].text] = *v;
                    }
                }
            }
            if (k.text == "fn" && i + 2 < t_.size() && t_[i + 1].kind == TokenKind::Ident && t_[i + 2].text == "(") {
                const std::size_t close = matching(t_, i + 2);
                std::size_t open = close;
                while (open < t_.size() && t_[open].text != "{") {
                    ++open;
                }
                if (open < t_.size()) {
                    functions_[t_[i + 1].text] = Function{t_[i + 1].text, open, matching(t_, open)};
                }
            }
        }
    }

    // [ '-' ] (integer literal | module const) | (i32|u32) '(' that ')'
    std::optional<std::int64_t> integerValue(std::size_t b, std::size_t e) const {
        if (b >= e) {
            return std::nullopt;
        }
        if ((t_[b].text == "i32" || t_[b].text == "u32") && e - b >= 3 && t_[b + 1].text == "(" && t_[e - 1].text == ")") {
            return integerValue(b + 2, e - 1);
        }
        if (t_[b].text == "-" && e - b == 2) {
            auto v = integerValue(b + 1, e);
            return v ? std::optional<std::int64_t>(-*v) : std::nullopt;
        }
        if (e - b != 1) {
            return std::nullopt;
        }
        if (t_[b].kind == TokenKind::Number) {
            return integerLiteral(t_[b].text);
        }
        if (t_[b].kind == TokenKind::Ident) {
            if (const auto it = consts_.find(t_[b].text); it != consts_.end()) {
                return it->second;
            }
        }
        return std::nullopt;
    }

    void checkArray(std::size_t at) {
        // array < T , N > : N is the last top-level element before the closing '>'.
        int depth = 0;
        std::size_t lastComma = 0;
        std::size_t close = 0;
        for (std::size_t j = at + 1; j < t_.size(); ++j) {
            if (t_[j].text == "<") {
                ++depth;
            } else if (t_[j].text == ">") {
                if (--depth == 0) {
                    close = j;
                    break;
                }
            } else if (t_[j].text == "," && depth == 1) {
                lastComma = j;
            } else if (t_[j].text == ";" || t_[j].text == "{") {
                break;
            }
        }
        if (close == 0 || lastComma == 0) {
            return; // a runtime-sized array: the compiler refuses it in this stage
        }
        const auto n = integerValue(lastComma + 1, close);
        if (n && *n > static_cast<std::int64_t>(limits_.maxArrayElements)) {
            error(t_[at], fmt::format("an array of {} elements is more than the {} a shader layer may hold per pixel",
                                      *n, limits_.maxArrayElements));
        }
    }

    void checkFor(std::size_t at) {
        Loop loop;
        loop.forToken = at;
        const auto refuse = [&](const std::string& why) {
            error(t_[at], fmt::format("this for loop has no bound the engine can read ({}); write it as "
                                      "for (var i = 0; i < N; i++) with N a number or a const of at most {}",
                                      why, limits_.maxLoopTrips));
        };
        if (at + 1 >= t_.size() || t_[at + 1].text != "(") {
            return; // not a loop statement; the compiler says what it is
        }
        const std::size_t close = matching(t_, at + 1);
        if (close >= t_.size()) {
            return;
        }
        std::size_t open = close + 1;
        if (open < t_.size() && t_[open].text == "{") {
            loop.bodyOpen = open;
            loop.bodyClose = matching(t_, open);
        } else {
            loop.bodyOpen = loop.bodyClose = close;
        }
        // The three clauses, split at the top-level semicolons.
        std::vector<std::pair<std::size_t, std::size_t>> parts;
        std::size_t from = at + 2;
        int depth = 0;
        for (std::size_t j = at + 2; j < close; ++j) {
            if (t_[j].text == "(" || t_[j].text == "[") {
                ++depth;
            } else if (t_[j].text == ")" || t_[j].text == "]") {
                --depth;
            } else if (t_[j].text == ";" && depth == 0) {
                parts.emplace_back(from, j);
                from = j + 1;
            }
        }
        parts.emplace_back(from, close);
        loop.trips = limits_.maxLoopTrips;
        if (parts.size() != 3) {
            refuse("it does not have three clauses");
            loops_.push_back(loop);
            return;
        }
        // init: var|let NAME [: type] = VALUE
        auto [ib, ie] = parts[0];
        if (ib >= ie || (t_[ib].text != "var" && t_[ib].text != "let") || ib + 1 >= ie ||
            t_[ib + 1].kind != TokenKind::Ident) {
            refuse("its first clause does not declare the counter");
            loops_.push_back(loop);
            return;
        }
        const std::string counter = t_[ib + 1].text;
        std::size_t eq = ib + 2;
        while (eq < ie && t_[eq].text != "=") {
            ++eq;
        }
        const auto start = eq < ie ? integerValue(eq + 1, ie) : std::nullopt;
        if (!start) {
            refuse(fmt::format("'{}' does not start at a number or a const", counter));
            loops_.push_back(loop);
            return;
        }
        // condition: NAME op BOUND, or BOUND op NAME
        auto [cb, ce] = parts[1];
        std::optional<std::int64_t> bound;
        std::string op;
        if (ce - cb >= 3 && t_[cb].text == counter) {
            op = t_[cb + 1].text;
            bound = integerValue(cb + 2, ce);
        } else if (ce - cb >= 3 && t_[ce - 1].text == counter) {
            const std::string flipped = t_[ce - 2].text;
            op = flipped == "<" ? ">" : flipped == ">" ? "<" : flipped == "<=" ? ">=" : flipped == ">=" ? "<=" : flipped;
            bound = integerValue(cb, ce - 2);
        }
        if (!bound || (op != "<" && op != "<=" && op != ">" && op != ">=")) {
            refuse(fmt::format("its condition does not compare '{}' with a number or a const by <, <=, > or >=", counter));
            loops_.push_back(loop);
            return;
        }
        // update: NAME++ | NAME-- | NAME += V | NAME -= V | NAME = NAME + V | NAME = NAME - V
        auto [ub, ue] = parts[2];
        std::optional<std::int64_t> step;
        if (ue - ub == 2 && t_[ub].text == counter && t_[ub + 1].text == "++") {
            step = 1;
        } else if (ue - ub == 2 && t_[ub].text == counter && t_[ub + 1].text == "--") {
            step = -1;
        } else if (ue - ub >= 3 && t_[ub].text == counter && (t_[ub + 1].text == "+=" || t_[ub + 1].text == "-=")) {
            if (auto v = integerValue(ub + 2, ue)) {
                step = t_[ub + 1].text == "+=" ? *v : -*v;
            }
        } else if (ue - ub >= 5 && t_[ub].text == counter && t_[ub + 1].text == "=" && t_[ub + 2].text == counter &&
                   (t_[ub + 3].text == "+" || t_[ub + 3].text == "-")) {
            if (auto v = integerValue(ub + 4, ue)) {
                step = t_[ub + 3].text == "+" ? *v : -*v;
            }
        }
        if (!step || *step == 0) {
            refuse(fmt::format("its last clause does not step '{}' by a fixed non-zero number", counter));
            loops_.push_back(loop);
            return;
        }
        const bool up = op == "<" || op == "<=";
        if ((up && *step < 0) || (!up && *step > 0)) {
            refuse(fmt::format("'{}' steps away from its bound", counter));
            loops_.push_back(loop);
            return;
        }
        std::int64_t span = up ? *bound - *start : *start - *bound;
        const std::int64_t stride = up ? *step : -*step;
        std::int64_t trips = 0;
        if (op == "<" || op == ">") {
            trips = span <= 0 ? 0 : (span + stride - 1) / stride;
        } else {
            trips = span < 0 ? 0 : span / stride + 1;
        }
        // The counter is the loop's alone: the body may read it, never write it.
        for (std::size_t j = loop.bodyOpen; j < loop.bodyClose; ++j) {
            if (t_[j].text != counter || t_[j].kind != TokenKind::Ident) {
                continue;
            }
            const std::string next = j + 1 < t_.size() ? t_[j + 1].text : std::string{};
            const bool written = next == "=" || next == "+=" || next == "-=" || next == "*=" || next == "/=" ||
                                 next == "%=" || next == "++" || next == "--" || next == "&=" || next == "|=" ||
                                 next == "^=" || (j > 0 && t_[j - 1].text == "&");
            if (written) {
                error(t_[j], fmt::format("the loop counter '{}' is changed inside the loop; only the for clause may "
                                         "step it",
                                         counter));
                break;
            }
        }
        if (static_cast<std::uint64_t>(trips) > limits_.maxLoopTrips) {
            error(t_[at], fmt::format("this for loop runs {} times, more than the {} one loop may", trips,
                                      limits_.maxLoopTrips));
        }
        loop.trips = static_cast<std::uint64_t>(std::max<std::int64_t>(trips, 0));
        loop.bounded = true;
        loops_.push_back(loop);
    }

    // Loop work in tokens [b, e): each loop its trips times its body's work, each call into a user function that
    // function's work, summed; at least 1.
    std::uint64_t cost(std::size_t b, std::size_t e, std::set<std::string>& visiting) {
        std::uint64_t total = 0;
        for (std::size_t i = b; i < e && i < t_.size(); ++i) {
            if (t_[i].kind != TokenKind::Ident) {
                continue;
            }
            if (t_[i].text == "for") {
                const auto it = std::find_if(loops_.begin(), loops_.end(), [&](const Loop& l) { return l.forToken == i; });
                if (it != loops_.end() && it->bodyClose > it->bodyOpen) {
                    const std::uint64_t inner = cost(it->bodyOpen + 1, it->bodyClose, visiting);
                    total = saturatingAdd(total, saturatingMul(it->trips, inner));
                    i = it->bodyClose;
                }
                continue;
            }
            if (i + 1 < t_.size() && t_[i + 1].text == "(") {
                const auto fn = functions_.find(t_[i].text);
                if (fn != functions_.end() && !visiting.contains(fn->first)) {
                    visiting.insert(fn->first);
                    const std::uint64_t inner = cost(fn->second.bodyOpen + 1, fn->second.bodyClose, visiting);
                    visiting.erase(fn->first);
                    if (inner > 1) {
                        total = saturatingAdd(total, inner);
                    }
                }
            }
        }
        return std::max<std::uint64_t>(total, 1);
    }

    static std::uint64_t saturatingMul(std::uint64_t a, std::uint64_t b) {
        if (a != 0 && b > UINT64_MAX / a) {
            return UINT64_MAX;
        }
        return a * b;
    }
    static std::uint64_t saturatingAdd(std::uint64_t a, std::uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }

    const std::vector<Token>& t_;
    const SafetyLimits& limits_;
    std::size_t lineOffset_;
    std::vector<ShaderDiagnostic>& out_;
    std::map<std::string, std::int64_t> consts_;
    std::map<std::string, Function> functions_;
    std::vector<Loop> loops_;
};

std::size_t lineOfOffset(const std::string& text, std::size_t offset) {
    return 1 + static_cast<std::size_t>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(std::min(offset, text.size())), '\n'));
}

// The source line and column of a header's JSON error, when the header is there and JSON says where.
std::optional<std::pair<std::size_t, std::size_t>> headerErrorPosition(const std::string& source, std::string& detail) {
    const std::size_t open = source.find("/*{");
    if (open == std::string::npos) {
        return std::nullopt;
    }
    const std::size_t close = source.find("}*/", open + 2);
    if (close == std::string::npos) {
        return std::pair<std::size_t, std::size_t>{lineOfOffset(source, open), 1};
    }
    const std::string header = source.substr(open + 2, close + 1 - (open + 2));
    try {
        (void)json::parse(header);
    } catch (const json::parse_error& e) {
        const std::size_t at = open + 2 + (e.byte > 0 ? e.byte - 1 : 0);
        const std::size_t lineStart = source.rfind('\n', at == 0 ? 0 : at - 1);
        detail = e.what();
        // Drop the library's "[json.exception.parse_error.101] parse error at line 1, column 5: " prefix.
        if (const std::size_t colon = detail.find(": "); colon != std::string::npos) {
            detail = detail.substr(colon + 2);
        }
        return std::pair<std::size_t, std::size_t>{lineOfOffset(source, at),
                                                   lineStart == std::string::npos ? at + 1 : at - lineStart};
    }
    return std::pair<std::size_t, std::size_t>{lineOfOffset(source, open), 1};
}

void checkHeaderLimits(const ParsedShader& parsed, const SafetyLimits& limits, std::size_t headerLine,
                       std::vector<ShaderDiagnostic>& out) {
    const auto add = [&](std::string message) {
        ShaderDiagnostic d;
        d.line = headerLine;
        d.where = "limits";
        d.message = std::move(message);
        out.push_back(std::move(d));
    };
    const ShaderDescription& desc = parsed.description;
    if (desc.inputs.size() > limits.maxInputs) {
        add(fmt::format("{} INPUTS, more than the {} a shader layer may have", desc.inputs.size(), limits.maxInputs));
    }
    if (desc.passes.size() > limits.maxPasses) {
        add(fmt::format("{} PASSES, more than the {} a shader layer may have (the output pass included)",
                        desc.passes.size(), limits.maxPasses));
    }
    std::size_t floats = 0;
    for (const PassDesc& pass : desc.passes) {
        if (pass.target.empty()) {
            continue;
        }
        floats += pass.floatFormat ? 1 : 0;
        for (const auto& [expr, axis] : {std::pair{pass.widthExpr, "WIDTH"}, std::pair{pass.heightExpr, "HEIGHT"}}) {
            // At a 4K frame and at a tiny one: a target may be as large as the frame's longer side, never larger.
            for (const auto& [w, h] : {std::pair<std::uint32_t, std::uint32_t>{3840, 2160}, {64, 36}}) {
                auto v = evaluateSizeExpression(expr, w, h);
                if (!v) {
                    add(fmt::format("pass '{}' {}: {}", pass.target, axis, v.error().message));
                    break;
                }
                const bool literal = expr.find('$') == std::string::npos;
                const std::uint32_t cap = literal ? limits.maxTargetSide : std::max(w, h);
                if (*v > cap) {
                    add(fmt::format("pass '{}' {} '{}' makes a target of {} pixels at a {}x{} frame; a pass target may "
                                    "be no larger than the frame{}",
                                    pass.target, axis, expr, *v, w, h,
                                    literal ? fmt::format(" (a fixed size at most {})", limits.maxTargetSide) : ""));
                    break;
                }
            }
        }
    }
    if (floats > limits.maxFloatTargets) {
        add(fmt::format("{} FLOAT pass targets, more than the {} a shader layer may have", floats, limits.maxFloatTargets));
    }
}

// ADR-3330: the scene-depth names. Used without "DEPTH" they are the compiler's "unresolved value", which does not say
// what to do; declared again with it they are a redefinition in code the author cannot see.
void checkSceneDepthNames(const std::vector<Token>& tokens, const ParsedShader& parsed, std::vector<ShaderDiagnostic>& out) {
    const auto text = [&](std::size_t i) { return i < tokens.size() ? std::string_view(tokens[i].text) : std::string_view{}; };
    const auto add = [&](const Token& at, std::string message) {
        ShaderDiagnostic d;
        d.line = parsed.bodyLineOffset + at.line - 1;
        d.column = at.line == 1 ? 0 : at.column; // body line 1 starts after the header, on the header's last line
        d.where = "body";
        d.message = std::move(message);
        out.push_back(std::move(d));
    };
    std::set<std::string_view> own; // names the body declares itself, anywhere
    for (const PassDesc& pass : parsed.description.passes) {
        own.insert(pass.target);
    }
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i].kind != TokenKind::Ident || !isSceneDepthName(tokens[i].text)) {
            continue;
        }
        const std::string_view before = i > 0 ? text(i - 1) : std::string_view{};
        if (parsed.description.depth && (before == "fn" || before == "struct" || before == "alias")) {
            add(tokens[i], fmt::format("'{}' is declared by the engine in a layer with \"DEPTH\": true; give yours another name",
                                       tokens[i].text));
        }
        const bool declares = before == "fn" || before == "struct" || before == "alias" || before == "let" || before == "var" ||
                              before == "const" || text(i + 1) == ":"; // `var<private> x: T`, and a parameter
        if (declares) {
            own.insert(tokens[i].text);
        }
    }
    if (parsed.description.depth) {
        return;
    }
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const Token& t = tokens[i];
        if (t.kind == TokenKind::Ident && isSceneDepthName(t.text) && !own.contains(t.text) && (i == 0 || text(i - 1) != ".")) {
            add(t, fmt::format("'{}' reads the scene's depth; add \"DEPTH\": true to the header", t.text));
            return; // one is enough: the fix is the same for all
        }
    }
}

} // namespace

json ShaderDiagnostic::toJson() const {
    json j{{"severity", severity}, {"message", message}, {"where", where}};
    j["line"] = line == 0 ? json(nullptr) : json(line);
    j["column"] = column == 0 ? json(nullptr) : json(column);
    return j;
}

json SafetyReport::toJson() const {
    json d = json::array();
    for (const auto& x : diagnostics) {
        d.push_back(x.toJson());
    }
    return json{{"ok", ok}, {"diagnostics", d}, {"workPerPixel", workPerPixel}, {"loops", loops}};
}

std::string SafetyReport::firstError() const {
    for (const auto& d : diagnostics) {
        if (d.severity == "error") {
            return d.line == 0 ? d.message : fmt::format("line {}: {}", d.line, d.message);
        }
    }
    return {};
}

SafetyReport checkShaderSafety(const std::string& source, const std::string& name, const SafetyLimits& limits) {
    SafetyReport report;
    const auto add = [&](std::size_t line, std::size_t column, std::string where, std::string message) {
        ShaderDiagnostic d;
        d.line = line;
        d.column = column;
        d.where = std::move(where);
        d.message = std::move(message);
        report.diagnostics.push_back(std::move(d));
    };
    if (source.size() > limits.maxSourceBytes) {
        add(0, 0, "limits",
            fmt::format("the source is {} bytes, more than the {} a shader layer may be", source.size(), limits.maxSourceBytes));
        return report;
    }
    if (source.find('\0') != std::string::npos) {
        add(0, 0, "limits", "the source contains a NUL byte");
        return report;
    }
    auto parsed = parseShaderSource(source, name);
    if (!parsed) {
        std::string message = parsed.error().message;
        // "shader 'x': " is ours to drop: the agent knows which shader it wrote.
        if (const std::string prefix = fmt::format("shader '{}': ", name); message.starts_with(prefix)) {
            message = message.substr(prefix.size());
        }
        std::size_t line = 0;
        std::size_t column = 0;
        std::string where = "header";
        if (message.find("mainImage") != std::string::npos) {
            where = "body";
        } else {
            std::string detail;
            if (auto at = headerErrorPosition(source, detail)) {
                line = at->first;
                column = message.find("invalid JSON header") != std::string::npos ? at->second : 0;
                if (!detail.empty() && message.find("invalid JSON header") != std::string::npos) {
                    message += ": " + detail;
                }
            }
        }
        add(line, column, where, message);
        return report;
    }
    const std::size_t headerLine = [&] {
        const std::size_t open = source.find("/*{");
        return open == std::string::npos ? std::size_t{0} : lineOfOffset(source, open);
    }();
    checkHeaderLimits(*parsed, limits, headerLine, report.diagnostics);
    const std::vector<Token> tokens = tokenize(parsed->body);
    BodyChecker(tokens, limits, parsed->bodyLineOffset, report.diagnostics).run(report, parsed->description.surface);
    checkSceneDepthNames(tokens, *parsed, report.diagnostics);
    report.ok = std::none_of(report.diagnostics.begin(), report.diagnostics.end(),
                             [](const ShaderDiagnostic& d) { return d.severity == "error"; });
    report.parsed = std::move(*parsed);
    return report;
}

std::size_t prologueLineCount(const std::string& moduleSource) {
    static const std::regex first(R"(^// avgen user shader '.*': (\d+) prologue lines;)");
    const std::string line = moduleSource.substr(0, moduleSource.find('\n'));
    std::smatch m;
    if (std::regex_search(line, m, first)) {
        return static_cast<std::size_t>(std::stoul(m[1].str()));
    }
    return 0;
}

std::optional<std::size_t> sourceLineForModuleLine(std::size_t moduleLine, std::size_t prologueLines,
                                                   const ParsedShader& parsed) {
    if (prologueLines == 0 || moduleLine <= prologueLines) {
        return std::nullopt;
    }
    const std::size_t bodyLine = moduleLine - prologueLines;
    const std::size_t bodyLines = 1 + static_cast<std::size_t>(std::count(parsed.body.begin(), parsed.body.end(), '\n'));
    if (bodyLine > bodyLines) {
        return std::nullopt;
    }
    return parsed.bodyLineOffset + bodyLine - 1;
}

namespace {

// ADR-3345: a surface body's own names are compiled with a prefix; the author's message has the names, and the columns,
// they wrote.
void unprefix(std::string& message, const std::string& moduleSource, std::size_t moduleLine, std::size_t& column) {
    for (std::size_t at = message.find(kSurfaceNamePrefix); at != std::string::npos; at = message.find(kSurfaceNamePrefix, at)) {
        message.erase(at, kSurfaceNamePrefix.size());
    }
    std::size_t from = 0;
    for (std::size_t l = 1; l < moduleLine && from != std::string::npos; ++l) {
        from = moduleSource.find('\n', from);
        from = from == std::string::npos ? from : from + 1;
    }
    if (from == std::string::npos) {
        return;
    }
    const std::string_view before = std::string_view(moduleSource).substr(from, column > 0 ? column - 1 : 0);
    std::size_t added = 0;
    for (std::size_t at = before.find(kSurfaceNamePrefix); at != std::string_view::npos;
         at = before.find(kSurfaceNamePrefix, at + kSurfaceNamePrefix.size())) {
        added += kSurfaceNamePrefix.size();
    }
    column -= std::min(added, column > 0 ? column - 1 : 0);
}

} // namespace

std::vector<ShaderDiagnostic> mapCompilerMessages(const std::string& compilerText, const std::string& moduleSource,
                                                  const ParsedShader& parsed) {
    static const std::regex message(R"(:(\d+):(\d+): (error|warning): (.*)$)");
    const std::size_t prologue = prologueLineCount(moduleSource);
    std::vector<ShaderDiagnostic> out;
    std::size_t from = 0;
    while (from <= compilerText.size()) {
        std::size_t to = compilerText.find('\n', from);
        if (to == std::string::npos) {
            to = compilerText.size();
        }
        const std::string line = compilerText.substr(from, to - from);
        std::smatch m;
        if (std::regex_search(line, m, message)) {
            ShaderDiagnostic d;
            d.severity = m[3].str();
            d.message = m[4].str();
            std::size_t column = static_cast<std::size_t>(std::stoul(m[2].str()));
            if (parsed.description.surface) {
                unprefix(d.message, moduleSource, static_cast<std::size_t>(std::stoul(m[1].str())), column);
            }
            const std::size_t moduleLine = static_cast<std::size_t>(std::stoul(m[1].str()));
            if (auto mapped = sourceLineForModuleLine(moduleLine, prologue, parsed)) {
                d.line = *mapped;
                d.column = column;
                // The body's first line starts after the header's "}*/" on the same source line, so a column there
                // counts from that point; every later line's columns are the source's own.
                if (moduleLine == prologue + 1) {
                    d.column = 0;
                }
                d.where = "body";
            } else {
                d.where = "generated";
                d.message += parsed.description.surface
                                 ? " (in the code the engine wraps the body in: check the INPUTS names and types, and that "
                                   "surface takes (p: SurfacePoint, base: Surface) and returns Surface)"
                                 : " (in the code the engine wraps the body in: check the INPUTS and PASSES names and types, "
                                   "and that mainImage takes (uv: vec2<f32>, fragCoord: vec2<f32>) and returns vec4<f32>)";
            }
            out.push_back(std::move(d));
        }
        from = to + 1;
    }
    if (out.empty() && !compilerText.empty()) {
        ShaderDiagnostic d;
        d.message = compilerText;
        d.where = "generated";
        out.push_back(std::move(d));
    }
    return out;
}

} // namespace avgen::shaders
