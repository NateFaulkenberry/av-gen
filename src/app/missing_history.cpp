#include "app/missing_history.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <utility>

namespace avgen::app {

std::string particleWord(std::string_view systemName) {
    // What a name may hold, and the word for it.
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 36> kWords{{
        {"mist", "mist"},         {"fog", "fog"},           {"haze", "haze"},           {"smoke", "smoke"},
        {"steam", "steam"},       {"rain", "rain"},         {"raindrops", "rain"},      {"snow", "snow"},
        {"snowflakes", "snow"},   {"spray", "spray"},       {"splash", "splashes"},     {"splashes", "splashes"},
        {"foam", "foam"},         {"dust", "dust"},         {"sand", "sand"},           {"ash", "ash"},
        {"ember", "embers"},      {"embers", "embers"},     {"spark", "sparks"},        {"sparks", "sparks"},
        {"fire", "fire"},         {"flame", "flames"},      {"flames", "flames"},       {"firefly", "fireflies"},
        {"fireflies", "fireflies"}, {"leaf", "leaves"},     {"leaves", "leaves"},       {"petal", "petals"},
        {"petals", "petals"},     {"pollen", "pollen"},     {"spore", "spores"},        {"spores", "spores"},
        {"bubble", "bubbles"},    {"bubbles", "bubbles"},   {"confetti", "confetti"},   {"glitter", "glitter"},
    }};
    std::string token;
    std::string found;
    const auto close = [&] {
        for (const auto& [name, word] : kWords) {
            if (token == name) {
                found = word; // the last one: "fire_smoke" is smoke
            }
        }
        token.clear();
    };
    bool lower = false;
    for (const char ch : systemName) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalpha(c) == 0 || (std::isupper(c) != 0 && lower)) {
            close(); // "valleyMist" is two words
        }
        if (std::isalpha(c) != 0) {
            token.push_back(static_cast<char>(std::tolower(c)));
        }
        lower = std::islower(c) != 0;
    }
    close();
    return found.empty() ? "particles" : found;
}

std::vector<std::string> missingFrom(const UnplayedHistory& history) {
    std::vector<std::string> out;
    const auto add = [&out](std::string word) {
        if (std::ranges::find(out, word) == out.end()) {
            out.push_back(std::move(word));
        }
    };
    if (history.clouds) {
        add("clouds");
    }
    if (history.frames) {
        add("frame effects");
    }
    bool unnamed = false; // last among the particles
    for (const std::string& name : history.particles) {
        std::string word = particleWord(name);
        if (word == "particles") {
            unnamed = true;
        } else {
            add(std::move(word));
        }
    }
    if (unnamed) {
        add("particles");
    }
    if (history.motionBlur) {
        add("motion blur");
    }
    return out;
}

} // namespace avgen::app
