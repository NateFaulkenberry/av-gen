#pragma once

// Help > About AV Gen (ADR-3415): which version this is, in words, and as text to paste into a report.

#include <string>

namespace avgen::ui::kit {
class ModalPolicy;
}

namespace avgen::ui::shell {

struct AboutFacts {
    std::string version;   // "0.3.142", "0.3.142+local" (api::version().engine)
    std::string revision;  // 12 characters
    std::string date;      // the commit's day, "2026-12-30", or empty
    std::string buildType; // Release, Debug
    std::string system;    // "macOS 27.3, Apple M3 Max", or empty
};

// "2026-12-30" -> "30 Dec 2026"; anything else as it is.
[[nodiscard]] std::string dayInWords(const std::string& iso);
// "Built from 4f31c02ab9de, 30 Dec 2026."
[[nodiscard]] std::string aboutBuiltFrom(const AboutFacts& facts);
// What the part after a '+' means, in one sentence; empty for a published number.
[[nodiscard]] std::string aboutVersionNote(const std::string& version);
// The lines Copy Details puts on the clipboard.
[[nodiscard]] std::string aboutReport(const AboutFacts& facts);

class AboutDialog {
public:
    void open() { wanted_ = true; }
    void draw(kit::ModalPolicy& modals, const AboutFacts& facts);

private:
    bool wanted_ = false;
};

} // namespace avgen::ui::shell
