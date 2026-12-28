#include "params/approved_list.hpp"

#include "params/creative_direction.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace avgen::params {

namespace {

std::string trimmed(std::string_view text) {
    const auto space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    while (!text.empty() && space(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && space(text.back())) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

std::string lowered(std::string text) {
    std::ranges::transform(text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// Why `text` cannot be kept, or empty.
std::string problemWith(std::string_view text, std::size_t limit) {
    if (text.empty()) {
        return "it is empty";
    }
    const auto length = directionLength(text);
    if (!length) {
        return "it is not valid UTF-8";
    }
    if (*length > limit) {
        return fmt::format("it is {} characters; at most {} are kept", *length, limit);
    }
    for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if ((u < 0x20 && c != '\n' && c != '\t') || u == 0x7F) {
            return "it holds a control character";
        }
    }
    return {};
}

// The number in "a12", or 0 when it is not such an id.
int numberOf(std::string_view id) {
    int n = 0;
    if (id.size() < 2 || id.size() > 9 || id.front() != 'a') {
        return 0;
    }
    const auto [end, ec] = std::from_chars(id.data() + 1, id.data() + id.size(), n);
    return ec == std::errc{} && end == id.data() + id.size() && n > 0 ? n : 0;
}

} // namespace

const ApprovedThing* ApprovedList::find(std::string_view id) const {
    const auto it = std::ranges::find(items_, id, &ApprovedThing::id);
    return it == items_.end() ? nullptr : &*it;
}

Result<ApprovedThing> ApprovedList::approve(std::string thing, std::string words, std::string picture, std::string at) {
    thing = trimmed(thing);
    words = trimmed(words);
    if (const std::string why = problemWith(thing, kApprovedThingLimit); !why.empty()) {
        return fail("the name of the thing cannot be kept: {}", why);
    }
    if (const std::string why = problemWith(words, kApprovedWordsLimit); !why.empty()) {
        return fail("the person's words cannot be kept: {}", why);
    }
    const std::string name = lowered(thing);
    const auto same = std::ranges::find_if(items_, [&](const ApprovedThing& a) { return lowered(a.thing) == name; });
    if (same != items_.end()) {
        *same = ApprovedThing{same->id, std::move(thing), std::move(words), std::move(picture), std::move(at)};
        return *same;
    }
    if (items_.size() >= kApprovedMost) {
        return fail("{} things are approved already, the most a project keeps", items_.size());
    }
    int last = 0;
    for (const ApprovedThing& a : items_) {
        last = std::max(last, numberOf(a.id));
    }
    items_.push_back(ApprovedThing{fmt::format("a{}", last + 1), std::move(thing), std::move(words), std::move(picture), std::move(at)});
    return items_.back();
}

bool ApprovedList::withdraw(std::string_view id) {
    return std::erase_if(items_, [&](const ApprovedThing& a) { return a.id == id; }) > 0;
}

nlohmann::json ApprovedList::toJson() const {
    if (items_.empty()) {
        return nullptr;
    }
    nlohmann::json out = nlohmann::json::array();
    for (const ApprovedThing& a : items_) {
        nlohmann::json one{{"id", a.id}, {"thing", a.thing}, {"words", a.words}, {"at", a.at}};
        if (!a.picture.empty()) {
            one["picture"] = a.picture;
        }
        out.push_back(std::move(one));
    }
    return out;
}

ApprovedList ApprovedList::fromJsonLenient(const nlohmann::json& block, std::vector<std::string>& problems) {
    ApprovedList out;
    if (block.is_null()) {
        return out;
    }
    if (!block.is_array()) {
        problems.emplace_back("approved is not a list; nothing is marked as approved");
        return out;
    }
    for (std::size_t i = 0; i < block.size(); ++i) {
        const nlohmann::json& one = block[i];
        const auto text = [&](const char* key) {
            const auto it = one.is_object() ? one.find(key) : one.end();
            return one.is_object() && it != one.end() && it->is_string() ? it->get<std::string>() : std::string{};
        };
        ApprovedThing a{text("id"), trimmed(text("thing")), trimmed(text("words")), text("picture"), text("at")};
        if (numberOf(a.id) == 0 || out.find(a.id) != nullptr || !problemWith(a.thing, kApprovedThingLimit).empty() ||
            !problemWith(a.words, kApprovedWordsLimit).empty() || out.items_.size() >= kApprovedMost) {
            problems.push_back(fmt::format("approved: entry {} cannot be read; it was left out", i + 1));
            continue;
        }
        out.items_.push_back(std::move(a));
    }
    return out;
}

} // namespace avgen::params
