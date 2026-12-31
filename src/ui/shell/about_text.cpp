#include "ui/shell/about.hpp"

#include <fmt/format.h>

#include <array>
#include <cstdlib>

namespace avgen::ui::shell {

namespace {

// "2026-12-30" -> "30 Dec 2026"; anything else as it is.
std::string dayInWords(const std::string& iso) {
    static constexpr std::array<const char*, 12> kMonths{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (iso.size() != 10 || iso[4] != '-' || iso[7] != '-') {
        return iso;
    }
    const int month = std::atoi(iso.substr(5, 2).c_str());
    if (month < 1 || month > 12) {
        return iso;
    }
    return fmt::format("{} {} {}", std::atoi(iso.substr(8, 2).c_str()), kMonths[static_cast<std::size_t>(month - 1)],
                       iso.substr(0, 4));
}

} // namespace

std::string aboutBuiltFrom(const AboutFacts& facts) {
    if (facts.date.empty()) {
        return fmt::format("Built from {}.", facts.revision);
    }
    return fmt::format("Built from {}, {}.", facts.revision, dayInWords(facts.date));
}

std::string aboutVersionNote(const std::string& version) {
    const std::size_t plus = version.find('+');
    if (plus == std::string::npos) {
        return {};
    }
    if (version.substr(plus) == "+local") {
        return "This copy was built here: it has changes of its own, or comes from a branch.";
    }
    return "This copy was built without the project's history, so its last number is not known.";
}

std::string aboutReport(const AboutFacts& facts) {
    std::string out = fmt::format("AV Gen {}\n{} ({})\n", facts.version, aboutBuiltFrom(facts), facts.buildType);
    if (!facts.system.empty()) {
        out += facts.system + "\n";
    }
    return out;
}

} // namespace avgen::ui::shell
