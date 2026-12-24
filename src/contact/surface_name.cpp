#include "contact/surface_name.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace avgen::contact {

namespace {

// Lower-case words: split at anything that is not a letter and where a small letter meets a capital.
std::vector<std::string> words(std::string_view name) {
    std::vector<std::string> out;
    std::string word;
    char last = 0;
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalpha(u) == 0) {
            if (!word.empty()) {
                out.push_back(std::exchange(word, {}));
            }
        } else {
            if (std::isupper(u) != 0 && std::islower(static_cast<unsigned char>(last)) != 0 && !word.empty()) {
                out.push_back(std::exchange(word, {}));
            }
            word += static_cast<char>(std::tolower(u));
        }
        last = c;
    }
    if (!word.empty()) {
        out.push_back(std::move(word));
    }
    return out;
}

// (written, meant). A plural or a synonym maps to the plain word.
using Word = std::pair<std::string_view, std::string_view>;
constexpr auto kMaterials = std::to_array<Word>({
    {"moss", "moss"},       {"mossy", "moss"},      {"grass", "grass"},     {"grassy", "grass"},   {"lawn", "grass"},
    {"sand", "sand"},       {"sandy", "sand"},      {"beach", "sand"},      {"dune", "sand"},      {"snow", "snow"},
    {"snowy", "snow"},      {"ice", "ice"},         {"icy", "ice"},         {"mud", "mud"},        {"muddy", "mud"},
    {"dirt", "soil"},       {"soil", "soil"},       {"earth", "soil"},      {"rock", "rock"},      {"rocks", "rock"},
    {"rocky", "rock"},      {"stone", "rock"},      {"stones", "rock"},     {"boulder", "rock"},   {"cliff", "rock"},
    {"gravel", "gravel"},   {"pebble", "gravel"},   {"pebbles", "gravel"},  {"wood", "wood"},      {"wooden", "wood"},
    {"plank", "wood"},      {"planks", "wood"},     {"bark", "wood"},       {"log", "wood"},       {"metal", "metal"},
    {"steel", "metal"},     {"iron", "metal"},      {"concrete", "concrete"}, {"asphalt", "concrete"}, {"tile", "tile"},
    {"tiles", "tile"},      {"glass", "glass"},     {"water", "water"},     {"leaves", "leaves"},  {"leaf", "leaves"},
    {"carpet", "carpet"},   {"crystal", "crystal"},
});
constexpr auto kPlants = std::to_array<std::string_view>({
    "plant", "plants",  "grass",   "fern",   "ferns", "flower",   "flowers",   "bush",   "bushes", "shrub",
    "reed",  "reeds",   "leaf",    "leaves", "foliage", "weed",   "weeds",     "mushroom", "mushrooms", "fungus",
    "fungi", "sapling", "clover",  "ivy",    "vine",  "vines",    "cactus",    "tree",   "trees",  "palm"});
constexpr auto kSolids = std::to_array<std::string_view>({"rock",  "rocks", "stone", "stones", "boulder", "cliff", "ground",
                                                   "floor", "terrain", "path", "log",   "stump",  "crystal", "wall"});
constexpr auto kSaysNothing = std::to_array<std::string_view>({
    "m",    "mat",   "mi",     "mtl",      "material", "materials", "default", "lambert", "phong", "principled", "bsdf", "shader",
    "mesh", "plane", "cube",   "cylinder", "sphere",   "icosphere", "object",  "node",    "geo",   "lod",        "low",  "high"});

bool has(std::span<const std::string_view> list, std::string_view word) {
    return std::find(list.begin(), list.end(), word) != list.end();
}

} // namespace

std::string_view materialWord(std::string_view name) {
    // The last such word is the noun: "mossy rock" is rock, "forest grass" is grass.
    const std::vector<std::string> all = words(name);
    for (auto it = all.rbegin(); it != all.rend(); ++it) {
        for (const Word& w : kMaterials) {
            if (w.first == *it) {
                return w.second;
            }
        }
    }
    return {};
}

std::string tidyName(std::string_view name) {
    std::string out;
    for (const std::string& w : words(name)) {
        if (!has(kSaysNothing, w)) {
            out += (out.empty() ? "" : " ") + w;
        }
    }
    return out;
}

std::string surfaceName(std::string_view material, std::string_view node, std::string_view fallback) {
    for (const std::string_view name : {material, node}) {
        if (const std::string_view word = materialWord(name); !word.empty()) {
            return std::string(word);
        }
    }
    for (const std::string_view name : {material, node}) {
        if (std::string tidy = tidyName(name); !tidy.empty()) {
            return tidy;
        }
    }
    return std::string(fallback);
}

Growth growthFromName(std::string_view name) {
    const std::vector<std::string> all = words(name);
    for (auto it = all.rbegin(); it != all.rend(); ++it) {
        if (has(kSolids, *it)) {
            return Growth::Solid; // "grass_ground", "palm_log"
        }
        if (has(kPlants, *it)) {
            return Growth::Plant;
        }
    }
    return Growth::Unknown;
}

} // namespace avgen::contact
