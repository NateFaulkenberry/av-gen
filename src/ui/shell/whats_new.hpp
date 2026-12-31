#pragma once

// Help > What's New (ADR-3418): what changed, version by version, from the file the package carries
// (Resources/whats-new.json, written by tools/ci/whats_new.py from the titles on main). Plain text only.

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::kit {
class ModalPolicy;
}

namespace avgen::ui::shell {

struct WhatsNewEntry {
    std::string version; // "0.3.142"
    std::string date;    // "2026-12-30"
    std::string text;
};

// Newest first. Entries with a missing field, a wrong version or control characters are left out; any other text gives none.
[[nodiscard]] std::vector<WhatsNewEntry> parseWhatsNew(std::string_view json);
// The file beside this program, or empty (a copy built from source has none).
[[nodiscard]] std::vector<WhatsNewEntry> loadWhatsNew(const std::filesystem::path& executable);

// -1, 0 or 1 for "MAJOR.MINOR.PATCH", each part a number; what follows a '+' is not compared. Empty when either is not a version.
[[nodiscard]] std::optional<int> compareVersions(std::string_view a, std::string_view b);
// Whether a start of `now` after a start of `before` ("" = never) is worth saying: only a higher, published number is.
[[nodiscard]] bool versionRose(std::string_view before, std::string_view now);

class WhatsNewDialog {
public:
    // `before`: the version this person had, or empty; a line marks where its changes begin.
    void open(std::vector<WhatsNewEntry> entries, std::string before);
    void draw(kit::ModalPolicy& modals);

private:
    bool wanted_ = false;
    int frames_ = 0; // since it opened
    std::vector<WhatsNewEntry> entries_;
    std::string before_;
};

} // namespace avgen::ui::shell
