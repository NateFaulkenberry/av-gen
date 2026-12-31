#pragma once

// ADR-3423: what is on the clipboard, as the message box needs it. A small interface, so that everything above it is tested
// with a stand-in: only the macOS one (pasteboard.mm) reads the person's clipboard.
//
// What macOS 26 puts there (read in a virtual Mac):
//   a screenshot, Preview's Copy     public.png, public.tiff
//   Safari's Copy Image              public.tiff, with HTML and web archives; no plain text
//   words and pictures selected      plain text, HTML, RTF; no picture of its own
//   files copied in Finder           public.file-url (one item each), their names as plain text, AND their icon as a tiff

#include "core/error.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace avgen::platform {

struct PasteboardContents {
    std::vector<std::filesystem::path> files; // copied files, in order
    std::string text;                         // plain text ("": none)
    std::string urlName;                      // the name a browser gives the address it copied ("": none)
    bool picture = false;                     // it holds a picture's bytes
};

struct PasteboardPicture {
    std::vector<std::uint8_t> bytes;
    std::string extension; // "png", "jpg" or "gif": anything else is made a PNG
};

class Pasteboard {
public:
    virtual ~Pasteboard() = default;
    [[nodiscard]] virtual PasteboardContents look() = 0;
    // The picture's bytes; an error when it cannot be read.
    [[nodiscard]] virtual Result<PasteboardPicture> picture() = 0;
};

#ifdef __APPLE__
// The general pasteboard.
[[nodiscard]] std::unique_ptr<Pasteboard> systemPasteboard();
// Any picture ImageIO reads (a TIFF, a HEIC), as PNG bytes.
[[nodiscard]] Result<std::vector<std::uint8_t>> pictureAsPng(std::span<const std::uint8_t> bytes);
#endif

} // namespace avgen::platform
