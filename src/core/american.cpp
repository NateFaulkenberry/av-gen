#include "core/american.hpp"

#include <algorithm>
#include <array>
#include <cctype>

namespace avgen {
namespace {

struct Spelling {
    std::string_view british;
    std::string_view american;
    bool whole; // no ending may follow
};

#define AVGEN_WORD(british, american)
#define AVGEN_WHOLE(british, american)
#define AVGEN_NOT_ISE(word)

constexpr Spelling kSpellings[] = {
#undef AVGEN_WORD
#undef AVGEN_WHOLE
#define AVGEN_WORD(british, american) {british, american, false},
#define AVGEN_WHOLE(british, american) {british, american, true},
#include "core/american_words.inc"
};

constexpr std::string_view kNotIse[] = {
#undef AVGEN_WORD
#undef AVGEN_WHOLE
#undef AVGEN_NOT_ISE
#define AVGEN_WORD(british, american)
#define AVGEN_WHOLE(british, american)
#define AVGEN_NOT_ISE(word) word,
#include "core/american_words.inc"
};

#undef AVGEN_WORD
#undef AVGEN_WHOLE
#undef AVGEN_NOT_ISE

// As in tools/ci/american.py.
constexpr std::array<std::string_view, 13> kPrefixes{"", "un", "re", "mis", "dis", "multi", "over", "under", "pre", "non", "water", "de", "in"};
constexpr std::array<std::string_view, 10> kIseEndings{"e", "es", "ed", "ing", "er", "ers", "able", "ation", "ations", "ational"};

std::string wordOf(const std::string& word) {
    for (const Spelling& s : kSpellings) {
        for (const std::string_view prefix : kPrefixes) {
            if (word.starts_with(prefix) && std::string_view(word).substr(prefix.size()).starts_with(s.british) &&
                (!s.whole || word.size() == prefix.size() + s.british.size())) {
                return std::string(prefix) + std::string(s.american) + word.substr(prefix.size() + s.british.size());
            }
        }
    }
    for (const std::string_view ending : kIseEndings) {
        if (word.size() < ending.size() + 5 || !word.ends_with(ending) ||
            word.compare(word.size() - ending.size() - 2, 2, "is") != 0) {
            continue;
        }
        const std::string stem = word.substr(0, word.size() - ending.size() - 2);
        const auto listed = [&](std::string_view s) { return std::ranges::find(kNotIse, std::string(s) + "ise") != std::end(kNotIse); };
        const bool again = stem.starts_with("un") || stem.starts_with("re");
        if (stem == "improv" || listed(stem) || (again && listed(std::string_view(stem).substr(2)))) {
            return word;
        }
        return stem + "iz" + std::string(ending);
    }
    return word;
}

bool holds(std::string_view text, std::string_view part) {
    return !std::ranges::search(text, part, [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            }).empty();
}

} // namespace

std::string american(std::string_view text) {
    std::string out;
    std::string word;
    for (const char c : text) {
        if (std::isalpha(static_cast<unsigned char>(c)) != 0) {
            word += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            continue;
        }
        out += wordOf(word) + c;
        word.clear();
    }
    return out + wordOf(word);
}

std::string americanName(std::string_view text) {
    std::string out;
    std::string word;
    const auto put = [&] {
        const bool first = !word.empty() && std::isupper(static_cast<unsigned char>(word[0])) != 0;
        if (std::any_of(word.begin() + (first ? 1 : 0), word.end(), [](char c) { return std::isupper(static_cast<unsigned char>(c)) != 0; })) {
            out += word;
        } else if (!word.empty()) {
            std::string now = american(word);
            if (first) {
                now[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(now[0])));
            }
            out += now;
        }
        word.clear();
    };
    for (const char c : text) {
        if (std::isalpha(static_cast<unsigned char>(c)) != 0) {
            word += c;
        } else {
            put();
            out += c;
        }
    }
    put();
    return out;
}

bool foundIn(std::string_view text, std::string_view typed) {
    return typed.empty() || holds(text, typed) || holds(text, american(typed));
}

} // namespace avgen
