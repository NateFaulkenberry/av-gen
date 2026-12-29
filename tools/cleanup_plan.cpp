// Prints what the automatic clean-up would do to a project, and does nothing to it (ADR-3385).
//   avgen_cleanup_plan <project folder> <least|balanced|more>
// One line a file on stdout (action, bytes, reason, path); the totals on stderr.

#include "app/project_cleanup_scan.hpp"

#include <fmt/format.h>

#include <chrono>
#include <cstdio>
#include <map>

int main(int argc, char** argv) {
    using namespace avgen::app::cleanup;
    const auto level = argc == 3 ? levelFromName(argv[2]) : std::nullopt;
    if (!level) {
        fmt::print(stderr, "usage: avgen_cleanup_plan <project folder> <least|balanced|more>\n");
        return 2;
    }
    const auto start = std::chrono::steady_clock::now();
    auto facts = scanProject(argv[1], {});
    if (!facts) {
        fmt::print(stderr, "{}\n", facts.error().message);
        return 1;
    }
    LinkCache cache;
    const auto plan = planProject(argv[1], *facts, *level, cache);
    if (!plan || !plan->refused.empty()) {
        fmt::print(stderr, "nothing would be removed: {}\n", plan ? plan->refused : plan.error().message);
        for (const std::string& p : facts->problems) {
            fmt::print(stderr, "  {}\n", p);
        }
        return 1;
    }
    std::fputs(planText(*plan).c_str(), stdout);
    std::map<std::pair<std::string, std::string>, std::pair<std::size_t, std::uint64_t>> by;
    for (const Item& i : plan->items) {
        auto& [n, bytes] = by[{actionName(i.action), i.reason.starts_with("used by") ? "used by a source that stays" : i.reason}];
        ++n;
        bytes += i.bytes;
    }
    for (const auto& [k, v] : by) {
        fmt::print(stderr, "{:5} {:6} {:9.1f} MB  {}\n", k.first, v.first, static_cast<double>(v.second) / 1e6, k.second);
    }
    fmt::print(stderr, "{}: round {}, {:.2f} GB now, {:.2f} GB after ({:.1f} s)\n", levelName(*level), plan->round,
               static_cast<double>(plan->bytesBefore()) / 1e9, static_cast<double>(plan->bytesAfter()) / 1e9,
               std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    return 0;
}
