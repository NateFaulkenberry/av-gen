#pragma once

// How a date is written wherever a person reads one: the month first, as in "Jan 1" and "Jan 1, 2027". Names of files
// and stamps that programs read keep their own forms.

#include <array>
#include <cstddef>
#include <ctime>
#include <string>

namespace avgen {

[[nodiscard]] inline std::string dateText(const std::tm& day, bool withYear = false) {
    static constexpr std::array<const char*, 12> kMonths{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (day.tm_mon < 0 || day.tm_mon > 11) {
        return {};
    }
    std::string text = std::string(kMonths[static_cast<std::size_t>(day.tm_mon)]) + " " + std::to_string(day.tm_mday);
    return withYear ? text + ", " + std::to_string(day.tm_year + 1900) : text;
}

} // namespace avgen
