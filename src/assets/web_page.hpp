#pragma once

// What a web page says, from its bytes (ADR-3430): the text in order, and beside each piece of it the links and pictures
// that are there. For web.read_page; the fetching is assets/web_fetch.
//
// The bytes come from anybody. So:
//   - one pass from front to back, with no recursion and nothing read twice; what is kept is bounded by the page's size
//     and by the numbers below;
//   - nothing is run, followed or fetched: a script, a refresh and a frame are only skipped or listed as an address;
//   - text a person would not see stays out where the page itself says so: comments, scripts, styles, templates, noscript,
//     `hidden`, an inline style of display:none and its like, a closed dialog, and characters that show nothing. What only a
//     style sheet hides is not known here;
//   - every string that leaves is valid UTF-8, whatever the page claimed to be.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::assets {

inline constexpr std::size_t kWebPiece = 2'000;          // a piece's text is cut near this
inline constexpr std::size_t kWebPieceLinks = 20;        // ... and holds this many links and pictures at most
inline constexpr std::size_t kWebPieceImages = 8;
inline constexpr std::size_t kWebPieceAddresses = 6'000; // ... and about this many characters of them
inline constexpr std::size_t kWebPageLinks = 5'000;      // in the whole page; the rest are left out
inline constexpr std::size_t kWebPageImages = 2'000;
inline constexpr std::size_t kWebPagePieces = 100'000;
inline constexpr std::size_t kWebAddress = 2'048;        // a longer address on a page is left out

struct WebPageLink {
    std::string text;
    std::string url;
};
struct WebPageImage {
    std::string url; // the largest the page offers in a form that is not WebP, AVIF or JPEG XL
    std::string alt;
    int width = 0; // as the page states it; 0 when it does not
    int height = 0;
};
struct WebPagePiece {
    std::string before; // what stands between this piece and the one before it: a blank line, a line's end, or nothing
    std::string text;   // plain text with "# ", "- ", "1. ", " | " between a row's cells and ``` around code
    std::vector<WebPageLink> links;
    std::vector<WebPageImage> images;
};
struct WebPage {
    std::string title;
    std::string image;   // the picture the page names for itself (og:image)
    std::vector<WebPagePiece> pieces; // a menu's links come last, without text
    bool scripts = false; // it has scripts, so what they would write is missing
    bool cut = false;     // more links, pictures or pieces than are kept
};

// `contentType` as the server said it, `url` where the bytes came from. The error is one sentence for the model.
[[nodiscard]] std::expected<WebPage, std::string> readWebPage(std::span<const std::uint8_t> bytes, std::string_view contentType,
                                                              const std::string& url);

// `reference` as `base` means it, made plain ASCII outside the host. Empty when it is not an http or https address or is too long.
[[nodiscard]] std::string resolveWebAddress(const std::string& base, std::string_view reference);

// "example.org" of "https://example.org:8443/a": for showing.
[[nodiscard]] std::string siteOfWebAddress(std::string_view url);

} // namespace avgen::assets
