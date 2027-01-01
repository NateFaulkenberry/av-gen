#pragma once

// American spelling (owner, 1 Jan 2027: everything a person reads is spelled the American way). The words are in
// american_words.inc; tools/ci/american.py reads the same list and checks the texts.

#include <string>
#include <string_view>

namespace avgen {

// Small letters; each word spelled the American way: "Colour of the centre" gives "color of the center".
[[nodiscard]] std::string american(std::string_view text);

// The same with the capitals as they are: "Tilt shift Centre" gives "Tilt shift Center". A word with a capital inside stays.
[[nodiscard]] std::string americanName(std::string_view text);

// What was typed in a search box is in `text`, as it was typed or spelled the American way; capitals do not count.
[[nodiscard]] bool foundIn(std::string_view text, std::string_view typed);

} // namespace avgen
