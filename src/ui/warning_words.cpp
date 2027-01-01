#include "ui/warning_words.hpp"

#include "ui/kit/property_row_logic.hpp"

#include <algorithm>
#include <span>
#include <vector>

namespace avgen::ui {

// A parameter's path in words, short enough for a row: "crane-a, position". The whole path is its tooltip.
std::string pathInWords(std::string_view path) {
    std::vector<std::string_view> parts;
    for (std::size_t from = 0; from <= path.size();) {
        const std::size_t slash = std::min(path.find('/', from), path.size());
        parts.push_back(path.substr(from, slash - from));
        from = slash + 1;
    }
    if (parts.size() < 2) {
        return std::string(path);
    }
    std::string leaf = kit::readableLabel(std::string(parts.back()), std::string(path));
    std::string out;
    for (std::size_t i = parts.size() > 2 ? 1 : 0; i + 1 < parts.size(); ++i) {
        out += (out.empty() ? "" : ", ") + std::string(parts[i]);
    }
    if (leaf.size() > 1 && leaf[0] >= 'A' && leaf[0] <= 'Z' && (leaf[1] < 'A' || leaf[1] > 'Z')) {
        leaf[0] = static_cast<char>(leaf[0] - 'A' + 'a');
    }
    return out + ", " + leaf;
}

// What a person reads for the engine's own warnings. The engine's words stay in the log and the
// project's state, for agents.
std::optional<WarningWords> warningWords(const std::string& line) {
    WarningWords row;
    struct Said {
        std::string_view part;
        const char* plain;
    };
    static constexpr Said kStem[] = {
        {"does not match the mix", "This stem doesn't line up with the song. It may belong to another song, or start at another time."},
        {"lies wholly outside the mix", "This stem plays before the song starts or after it ends. Check when it starts."},
        {"outside its own span", "This stem doesn't play for the whole song. Where it has no sound, nothing follows it."},
        {"every sample is silent", "This stem has no sound in it, so nothing follows it."},
        {"not finite numbers", "This file is damaged."},
        {"cannot be decoded", "This file can't be read."},
        {"may not line up with the mix", "This stem may not line up with the song. Listen to both, and check when the stem starts."},
        {"it lines up with the mix", "This stem fits the song better when it starts at another time."},
        {"is not valid or is used twice", "Its short name was taken or can't be used, so it has a new one. Reactions that used the old name may follow another stem."}};
    static constexpr Said kStems[] = {
        {"may not line up with the mix", "They may not line up with the song. Listen to both, and check when the stems start."},
        {"do not fit the mix", "They don't line up with the song. They may belong to another song or version, or start at another time."},
        {"fit the mix", "They fit the song better when they start at another time."}};
    static constexpr Said kFeeds[] = {
        {"there is no stem or input source", "It was set to a stem or an input that isn't there."},
        {"no contact rule", "It was set to a touch in the scene that never happens."},
        {"no beat was found", "No beat was found in the stem it was set to."}};
    const auto find = [&](std::span<const Said> all) -> const char* {
        const auto it = std::ranges::find_if(all, [&](const Said& s) { return line.find(s.part) != std::string::npos; });
        return it != all.end() ? it->plain : nullptr;
    };
    const char* plain = nullptr;
    if (line.starts_with("stem '")) {
        plain = find(kStem);
        const std::size_t colon = line.find("): ") != std::string::npos ? line.find("): ") + 1 : line.find("': ") + 1;
        row.title = "Stem" + line.substr(4, colon - 4);
    } else if (line.starts_with("the stems ")) {
        plain = find(kStems);
        row.title = "The stems";
    } else if (line.starts_with("feeds.")) {
        plain = find(kFeeds);
        row.title = line.starts_with("feeds.beat") ? "The beat follows the whole song" : "A reaction follows the whole song";
    } else if (const auto nothing = line.find(") does nothing: "); nothing != std::string::npos) {
        const auto label = line.find(" (");
        const char* what = line.starts_with("route ") ? "A reaction" : line.starts_with("track ") ? "A timeline track" : line.starts_with("effect ") ? "An effect" : nullptr;
        if (what != nullptr && label < nothing) {
            row.title = std::string(what) + " does nothing";
            row.under = line.substr(label + 2, nothing - label - 2);
            if (const auto arrow = row.under.find(" -> "); arrow != std::string::npos) {
                row.under = row.under.substr(0, arrow + 4) + pathInWords(std::string_view(row.under).substr(arrow + 4));
            }
            return row;
        }
    }
    if (plain == nullptr) {
        return std::nullopt;
    }
    row.under = plain;
    return row;
}

} // namespace avgen::ui
