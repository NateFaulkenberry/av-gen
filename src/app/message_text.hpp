#pragma once

// The text of a message from another program, as a person can check it (ADR-3471): what the screen would not show, or show
// as something else, is named. No UI.

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app {

// A stretch of text as it is, or one character that is marked: its name and code ("zero width space U+200B").
struct TextPiece {
    std::string text;
    bool marked = false;
};
// `drawable` says whether the screen's font has the character; one it does not have is marked by its code. Joined, the
// unmarked pieces and the marked characters are exactly `text`: nothing is left out.
[[nodiscard]] std::vector<TextPiece> markHidden(std::string_view text, const std::function<bool(char32_t)>& drawable = {});
[[nodiscard]] std::size_t hiddenCount(const std::vector<TextPiece>& pieces);
// "2 hidden characters are marked in the text." ("" for none).
[[nodiscard]] std::string hiddenLine(std::size_t count);

// Well-formed UTF-8 (no overlong forms, no surrogates) without a zero byte.
[[nodiscard]] bool plainUtf8(std::string_view text);
[[nodiscard]] std::size_t characterCount(std::string_view utf8);
// What a program calls itself, on one line: nothing hidden, no quotation marks, at most 40 characters. "" when nothing is left.
[[nodiscard]] std::string programName(std::string_view claimed);

} // namespace avgen::app
