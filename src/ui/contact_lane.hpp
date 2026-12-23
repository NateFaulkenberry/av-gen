#pragma once

// The timeline's Contacts lane (ADR-3234): the latest scan's contacts as marks on the time axis, and what a pointer
// is on. ImGui-free, so the drawing and the click read one answer and a test can check it.

#include "app/contact_scan.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ui {

struct ContactMark {
    double begin = 0.0;
    double end = 0.0;
    contact::Kind kind = contact::Kind::Foot;
    bool missed = false;
    std::uint32_t record = 0;
};

class ContactLane {
public:
    // Rebuilds the marks when the scan is another one. Null: none.
    bool refresh(std::shared_ptr<const app::ContactScan> scan);
    [[nodiscard]] const std::vector<ContactMark>& marks() const { return marks_; } // by when they begin
    // The marks that begin in [from, to): [first, last).
    [[nodiscard]] std::pair<std::size_t, std::size_t> between(double from, double to) const;
    // The mark that begins nearest to `at`, no further than `reach` seconds.
    [[nodiscard]] std::optional<std::size_t> nearest(double at, double reach) const;
    // "ash, left foot on moss, 12.31 s"
    [[nodiscard]] std::string label(std::size_t mark) const;

private:
    std::shared_ptr<const app::ContactScan> scan_;
    std::vector<ContactMark> marks_;
};

} // namespace avgen::ui
