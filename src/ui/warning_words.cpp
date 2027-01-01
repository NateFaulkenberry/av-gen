#include "ui/warning_words.hpp"

#include "ui/kit/property_row_logic.hpp"

#include <algorithm>
#include <span>
#include <utility>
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

std::string fileTroubleInWords(std::string_view message) {
    constexpr std::string_view kReading = "scene file '";
    while (message.starts_with(kReading)) { // "scene file 'a.scene.json': " may come more than once
        const std::size_t end = message.find("': ", kReading.size());
        if (end == std::string_view::npos) {
            break;
        }
        message.remove_prefix(end + 3);
    }
    const std::size_t stop = std::max(message.find("cannot read") == std::string_view::npos ? 0 : message.find("cannot read") + 1,
                                      message.find("cannot open") == std::string_view::npos ? 0 : message.find("cannot open") + 1);
    const std::size_t open = stop == 0 ? std::string_view::npos : message.find('\'', stop);
    const std::size_t close = open == std::string_view::npos ? open : message.find('\'', open + 1);
    if (close == std::string_view::npos) {
        return std::string(message);
    }
    const std::string_view path = message.substr(open + 1, close - open - 1);
    return "It needs " + std::string(path.substr(path.find_last_of('/') + 1)) + ", and that file can't be read.";
}

namespace {

// What a reaction follows, as a person says it: "the beat". A name there is no word for keeps its own.
std::string sourceInWords(std::string_view source) {
    if (source.starts_with("stem.")) {
        const std::string_view rest = source.substr(5);
        return "the stem " + std::string(rest.substr(0, rest.find('.')));
    }
    if (source.starts_with("control.")) {
        return "the control " + std::string(source.substr(8));
    }
    if (source.starts_with("beat.") || source.starts_with("grid.")) {
        return "the beat";
    }
    if (source.starts_with("audio.") || source.starts_with("response.")) {
        static constexpr std::pair<std::string_view, const char*> kHeard[] = {
            {"bass", "the bass"}, {"low", "the low notes"}, {"mid", "the mids"}, {"high", "the highs"}, {"treble", "the highs"},
            {"rms", "the loudness"}, {"level", "the loudness"}, {"loudness", "the loudness"}, {"onset", "the onsets"}, {"beat", "the beat"}};
        const std::string_view last = source.substr(source.find('.') + 1);
        for (const auto& [name, words] : kHeard) {
            if (last == name) {
                return words;
            }
        }
    }
    return std::string(source);
}

// The value a reaction moves, as Inspect names it, and what it belongs to: "cManual's Emissive".
std::string targetInWords(std::string_view path) {
    std::vector<std::string_view> parts;
    for (std::size_t from = 0; from <= path.size();) {
        const std::size_t slash = std::min(path.find('/', from), path.size());
        parts.push_back(path.substr(from, slash - from));
        from = slash + 1;
    }
    if (parts.size() < 2) {
        return std::string(path);
    }
    const std::string value = kit::readableLabel(std::string(parts.back()), std::string(path));
    const bool whole = parts.size() == 2 && (parts[0] == "scene" || parts[0] == "camera");
    const std::string owner = whole ? "the " + std::string(parts[0]) : std::string(parts.size() > 2 ? parts[1] : parts[0]);
    return owner + "'s " + value;
}

// Why, where the engine is certain of it. The rule's name ends its sentence: "[zero-amount]".
const char* causeInWords(std::string_view line) {
    static constexpr std::pair<std::string_view, const char*> kCause[] = {
        {"[zero-amount]", "Its amount is zero."},
        {"[flat-chain]", "Its settings give the same value whatever it hears."},
        {"[overridden-by-replace]", "Another reaction sets the same value after it."}};
    for (const auto& [rule, words] : kCause) {
        if (line.ends_with(rule)) {
            return words;
        }
    }
    return nullptr;
}

} // namespace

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
    } else if (const auto unbound = line.find(" modulation route(s) could not be bound"); unbound != std::string::npos) {
        const std::string_view before = std::string_view(line).substr(0, unbound);
        const std::string_view count = before.substr(before.find_last_of(' ') == std::string_view::npos ? 0 : before.find_last_of(' ') + 1);
        plain = "What they follow, or what they change, is not in this project.";
        row.title = std::string(count) + " reactions don't work";
        if (count == "1") {
            plain = "What it follows, or what it changes, is not in this project.";
            row.title = "A reaction doesn't work";
        }
    } else if (const auto targets = line.find("timeline: unknown targets: "); targets != std::string::npos) {
        const auto count = std::ranges::count(std::string_view(line).substr(targets), ',') + 1;
        plain = count == 1 ? "What it changes is not in this project." : "What they change is not in this project.";
        row.title = count == 1 ? "A timeline track doesn't work" : std::to_string(count) + " timeline tracks don't work";
    } else if (line.starts_with("feeds.")) {
        plain = find(kFeeds);
        row.title = line.starts_with("feeds.beat") ? "The beat follows the whole song" : "A reaction follows the whole song";
    } else if (const auto nothing = line.find(") does nothing: "); nothing != std::string::npos) {
        const auto label = line.find(" (");
        const char* what = line.starts_with("route ") ? "A reaction" : line.starts_with("track ") ? "A timeline track" : line.starts_with("effect ") ? "An effect" : nullptr;
        if (what != nullptr && label < nothing) {
            const std::string_view about = std::string_view(line).substr(label + 2, nothing - label - 2);
            const std::size_t arrow = about.find(" -> ");
            std::string which(about);
            if (arrow != std::string_view::npos) {
                which = "From " + sourceInWords(about.substr(0, arrow)) + " to " + targetInWords(about.substr(arrow + 4));
            } else if (line.starts_with("track ")) {
                which = "On " + targetInWords(about);
            }
            const char* cause = causeInWords(line);
            row.title = std::string(what) + " does nothing";
            row.under = cause != nullptr ? which + ". " + cause : which;
            if (which.starts_with("From ") || which.starts_with("On ")) {
                which[0] = static_cast<char>(which[0] - 'A' + 'a');
                row.sentence = std::string(what) + " " + which + " does nothing." + (cause != nullptr ? std::string(" ") + cause : "");
            } else {
                row.sentence = row.title + ": " + row.under;
            }
            return row;
        }
    }
    if (plain == nullptr) {
        return std::nullopt;
    }
    row.under = plain;
    row.sentence = row.title + ": " + row.under;
    return row;
}

} // namespace avgen::ui
