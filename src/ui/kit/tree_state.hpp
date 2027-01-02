#pragma once

// Which headings are open (ADR-3443). One store for every tree of values in Studio, kept in Dear ImGui's layout file
// beside the dock arrangement: per person, never in the project, and it outlives a selection, a tab and a restart.
// Only what somebody opened or closed is kept; everything else has its panel's default.

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace avgen::ui::kit {

class TreeState {
public:
    [[nodiscard]] bool open(std::string_view key, bool byDefault) const;
    void set(const std::string& key, bool open);
    // Forgets every heading whose key starts with `prefix`: they go back to their default.
    void forget(std::string_view prefix);
    // Any key with this prefix that somebody opened.
    [[nodiscard]] bool anyOpen(std::string_view prefix) const;
    [[nodiscard]] std::uint64_t revision() const { return revision_; }

    // The layout file's lines, "1 <key>" for open and "0 <key>" for closed.
    void readLine(std::string_view line);
    void write(const std::function<void(const std::string& line)>& out) const;
    void clear();

private:
    std::map<std::string, bool, std::less<>> said_;
    std::uint64_t revision_ = 1;
};

[[nodiscard]] TreeState& treeState();
// Keeps `treeState()` in the current ImGui context's settings file. Once per context, before its first frame.
void keepTreeStateInLayout();

} // namespace avgen::ui::kit
