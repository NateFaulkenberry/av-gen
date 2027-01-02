#include "app/message_text.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>

namespace avgen::app {
namespace {

struct Point {
    char32_t c = 0;
    std::size_t size = 0; // 0: not well formed
};

Point decode(std::string_view s, std::size_t at) {
    const auto byte = [&](std::size_t i) { return i < s.size() ? static_cast<unsigned char>(s[i]) : 0u; };
    const unsigned a = byte(at);
    if (a < 0x80) {
        return {a, 1};
    }
    const std::size_t n = a >= 0xF0 ? 4 : a >= 0xE0 ? 3 : 2;
    if (a < 0xC2 || a > 0xF4 || at + n > s.size()) {
        return {};
    }
    char32_t c = a & (0xFFu >> (n + 1));
    for (std::size_t i = 1; i < n; ++i) {
        if ((byte(at + i) & 0xC0u) != 0x80u) {
            return {};
        }
        c = (c << 6) | (byte(at + i) & 0x3Fu);
    }
    constexpr std::array<char32_t, 5> least{0, 0, 0x80, 0x800, 0x10000};
    if (c < least[n] || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) {
        return {};
    }
    return {c, n};
}

bool in(char32_t c, char32_t a, char32_t b) { return c >= a && c <= b; }

bool pictograph(char32_t c) { return in(c, 0x1F000, 0x1FAFF) || in(c, 0x2190, 0x2BFF) || c == 0x00A9 || c == 0x00AE || c == 0x203C || c == 0x2049; }

// The name of a character that does not show as what it is; nullptr for one that does.
const char* hiddenName(char32_t c) {
    if (c == '\n' || c == '\t') {
        return nullptr;
    }
    switch (c) {
    case 0x000D: return "carriage return";
    case 0x001B: return "escape";
    case 0x007F: return "delete";
    case 0x00A0: return "no-break space";
    case 0x00AD: return "soft hyphen";
    case 0x034F: return "joiner";
    case 0x061C: return "right to left mark";
    case 0x115F: case 0x1160: case 0x3164: case 0xFFA0: return "blank letter";
    case 0x17B4: case 0x17B5: return "blank vowel";
    case 0x1680: return "wide space";
    case 0x200B: return "zero width space";
    case 0x200C: return "zero width non-joiner";
    case 0x200D: return "zero width joiner";
    case 0x200E: return "left to right mark";
    case 0x200F: return "right to left mark";
    case 0x2028: return "line separator";
    case 0x2029: return "paragraph separator";
    case 0x202A: case 0x202D: case 0x2066: return "left to right";
    case 0x202B: case 0x202E: case 0x2067: return "right to left";
    case 0x202C: case 0x2069: return "end of direction";
    case 0x2068: return "direction change";
    case 0x202F: return "narrow space";
    case 0x205F: return "narrow space";
    case 0x2060: return "word joiner";
    case 0x2800: return "blank pattern";
    case 0x3000: return "wide space";
    case 0xFEFF: return "zero width space";
    default: break;
    }
    if (c < 0x20 || in(c, 0x80, 0x9F)) {
        return "control character";
    }
    if (in(c, 0x2000, 0x200A)) {
        return "look-alike space";
    }
    if (in(c, 0x2061, 0x206F) || in(c, 0xFFF0, 0xFFFB) || in(c, 0x1D173, 0x1D17A)) {
        return "invisible character";
    }
    if (in(c, 0x180B, 0x180F) || in(c, 0xFE00, 0xFE0F) || in(c, 0xE0100, 0xE01EF)) {
        return "invisible variant";
    }
    if (in(c, 0xE0000, 0xE0FFF)) {
        return "hidden letter";
    }
    if (in(c, 0xE000, 0xF8FF) || c >= 0xF0000) {
        return "private character";
    }
    if (in(c, 0xFDD0, 0xFDEF) || (c & 0xFFFE) == 0xFFFE) {
        return "not a character";
    }
    return nullptr;
}

} // namespace

std::vector<TextPiece> markHidden(std::string_view text, const std::function<bool(char32_t)>& drawable) {
    std::vector<TextPiece> out;
    char32_t before = 0;  // the last character that shows
    bool variant = false; // it has its one variant selector
    const auto plain = [&](std::string_view s) {
        if (out.empty() || out.back().marked) {
            out.push_back({});
        }
        out.back().text += s;
    };
    for (std::size_t i = 0; i < text.size();) {
        const Point p = decode(text, i);
        if (p.size == 0) {
            out.push_back({fmt::format("broken byte {:02X}", static_cast<unsigned char>(text[i])), true});
            ++i;
            before = 0;
            continue;
        }
        const std::string_view bytes = text.substr(i, p.size);
        i += p.size;
        // An emoji's own parts: one selector after it, and the joiner between two of them.
        if ((p.c == 0xFE0F || p.c == 0xFE0E) && !variant && (pictograph(before) || in(before, '0', '9') || before == '#' || before == '*')) {
            variant = true;
            plain(bytes);
            continue;
        }
        if (p.c == 0x200D && pictograph(before) && pictograph(decode(text, i).c)) {
            plain(bytes);
            before = 0;
            continue;
        }
        const char* name = hiddenName(p.c);
        if (name == nullptr && drawable && p.c != '\n' && p.c != '\t' && !drawable(p.c)) {
            name = "not in the font:";
        }
        if (name != nullptr) {
            out.push_back({fmt::format("{} U+{:04X}", name, static_cast<std::uint32_t>(p.c)), true});
            before = 0;
            continue;
        }
        plain(bytes);
        before = p.c;
        variant = false;
    }
    return out;
}

std::size_t hiddenCount(const std::vector<TextPiece>& pieces) {
    return static_cast<std::size_t>(std::count_if(pieces.begin(), pieces.end(), [](const TextPiece& p) { return p.marked; }));
}

std::string hiddenLine(std::size_t count) {
    return count == 0   ? std::string{}
           : count == 1 ? std::string("1 hidden character is marked in the text.")
                        : fmt::format("{} hidden characters are marked in the text.", count);
}

bool plainUtf8(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const Point p = decode(text, i);
        if (p.size == 0 || p.c == 0) {
            return false;
        }
        i += p.size;
    }
    return true;
}

std::size_t characterCount(std::string_view utf8) {
    return static_cast<std::size_t>(std::count_if(utf8.begin(), utf8.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0u) != 0x80u; }));
}

std::string programName(std::string_view claimed) {
    std::string out;
    std::size_t count = 0;
    for (std::size_t i = 0; i < claimed.size() && count < 40;) {
        const Point p = decode(claimed, i);
        if (p.size == 0) {
            ++i;
            continue;
        }
        const std::string_view bytes = claimed.substr(i, p.size);
        i += p.size;
        const bool space = p.c == ' ' || p.c == '\n' || p.c == '\t';
        if ((space && (out.empty() || out.back() == ' ')) || hiddenName(p.c) != nullptr || p.c == '"' || p.c == 0x201C || p.c == 0x201D) {
            continue;
        }
        out += space ? std::string_view(" ") : bytes;
        ++count;
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

} // namespace avgen::app
