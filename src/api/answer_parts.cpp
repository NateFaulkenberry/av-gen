#include "api/answer_parts.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <numeric>

namespace avgen::api {

using nlohmann::json;

namespace {

// What an agent must hear of whatever else is cut.
bool mattersMost(std::string_view key) {
    constexpr std::array<std::string_view, 8> kKeys{"verdict",  "error",       "errors",    "warnings",
                                                    "problems", "diagnostics", "gpuErrors", "findings"};
    return std::ranges::find(kKeys, key) != kKeys.end();
}

std::string at(const std::string& place, const std::string& key) {
    std::string out = place + "/";
    for (const char c : key) {
        out += c == '~' ? std::string("~0") : c == '/' ? std::string("~1") : std::string(1, c);
    }
    return out;
}

json gap(const std::string& place, std::size_t shown, std::size_t of) {
    return json{{"part", place}, {"shown", shown}, {"of", of}};
}

// Moves `at` back to the start of a UTF-8 character.
std::size_t characterStart(const std::string& text, std::size_t at) {
    while (at > 0 && at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) {
        --at;
    }
    return std::min(at, text.size());
}

// The bytes of `text` from `from` whose JSON takes at most `budget` characters; at least one character.
std::size_t textEnd(const std::string& text, std::size_t from, std::size_t budget) {
    std::size_t end = characterStart(text, std::min(text.size(), from + std::max<std::size_t>(budget, 8)));
    while (end > from + 8 && jsonCharacters(text.substr(from, end - from)) > budget) {
        end = characterStart(text, from + (end - from) * 3 / 4);
    }
    return end > from ? end : text.size();
}

json firstOfObject(const json& value, std::size_t budget, const std::string& place, std::vector<json>& leftOut) {
    struct Entry {
        const std::string* key;
        const json* value;
        std::size_t size; // with its key
        bool first;
    };
    std::vector<Entry> entries;
    for (auto it = value.begin(); it != value.end(); ++it) {
        entries.push_back({&it.key(), &it.value(), jsonCharacters(it.value()) + it.key().size() + 4, mattersMost(it.key())});
    }
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        return a.first != b.first ? a.first : a.size < b.size;
    });
    json out = json::object();
    std::size_t remaining = budget;
    std::size_t shown = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const Entry& e = entries[i];
        const std::size_t share = e.first ? remaining * 2 / 3 : remaining / (entries.size() - i);
        constexpr std::size_t kSmallest = 120; // room for a value that says something
        if (e.size <= share || (e.first && e.size <= remaining) || (e.size <= kSmallest * 2 && e.size <= remaining)) {
            out[*e.key] = *e.value;
            remaining -= e.size;
        } else if (e.value->is_primitive() && !e.value->is_string()) {
            continue;
        } else if (share >= kSmallest + e.key->size()) {
            json part = firstPart(*e.value, share - e.key->size() - 4, at(place, *e.key), leftOut);
            remaining -= std::min(remaining, jsonCharacters(part) + e.key->size() + 4);
            out[*e.key] = std::move(part);
        } else {
            continue;
        }
        ++shown;
    }
    if (shown < entries.size()) {
        json g = gap(place, shown, entries.size());
        constexpr std::size_t kNamed = 12;
        if (entries.size() - shown <= kNamed) {
            for (const Entry& e : entries) {
                if (!out.contains(*e.key)) {
                    g["missing"].push_back(*e.key);
                }
            }
        }
        leftOut.push_back(std::move(g));
    }
    return out;
}

} // namespace

json onePerPart(const std::vector<json>& leftOut) {
    json out = json::array();
    for (const json& g : leftOut) {
        const auto same = std::find_if(out.begin(), out.end(), [&](const json& o) { return o["part"] == g["part"]; });
        if (same == out.end()) {
            out.push_back(g);
            continue;
        }
        (*same)["of"] = std::max((*same)["of"].get<std::size_t>(), g["of"].get<std::size_t>());
        (*same)["shown"] = std::min((*same)["shown"].get<std::size_t>(), g["shown"].get<std::size_t>());
        for (const json& name : g.value("missing", json::array())) {
            (*same)["missing"].push_back(name);
        }
        if (same->contains("missing") && (*same)["missing"].size() != (*same)["of"].get<std::size_t>() - (*same)["shown"].get<std::size_t>()) {
            same->erase("missing"); // not all of them could be named
        }
    }
    return out;
}

std::size_t jsonCharacters(const json& value) { return value.dump(-1, ' ', false, json::error_handler_t::replace).size(); }

Page pageOf(const std::vector<json>& items, std::size_t offset, std::size_t limit, std::size_t budget) {
    Page page;
    std::size_t used = 0;
    std::size_t i = offset;
    for (; i < items.size() && page.items.size() < limit; ++i) {
        const std::size_t size = jsonCharacters(items[i]) + 1;
        if (!page.items.empty() && used + size > budget) {
            break;
        }
        used += size;
        page.items.push_back(items[i]);
    }
    if (i < items.size()) {
        page.next = i;
    }
    return page;
}

json firstPart(const json& value, std::size_t budget, const std::string& place, std::vector<json>& leftOut) {
    if (jsonCharacters(value) <= budget) {
        return value;
    }
    if (value.is_object()) {
        return firstOfObject(value, budget, place, leftOut);
    }
    if (value.is_array()) {
        json out = json::array();
        std::size_t used = 2;
        for (std::size_t i = 0; i < value.size(); ++i) {
            const std::size_t size = jsonCharacters(value[i]) + 1;
            if (used + size > budget) {
                if (i == 0 && value[i].is_structured() && budget > 200) {
                    out.push_back(firstPart(value[i], budget - used, at(place, "0"), leftOut));
                }
                break;
            }
            used += size;
            out.push_back(value[i]);
        }
        if (out.size() < value.size()) {
            leftOut.push_back(gap(place, out.size(), value.size()));
        }
        return out;
    }
    if (value.is_string()) {
        const auto& text = value.get_ref<const std::string&>();
        const std::size_t end = textEnd(text, 0, budget);
        leftOut.push_back(gap(place, end, text.size()));
        return text.substr(0, end);
    }
    return value;
}

std::optional<json> readPart(const json& whole, const std::string& part, std::size_t offset, std::size_t budget) {
    const json* value = nullptr;
    try {
        const json::json_pointer pointer(part);
        if (!whole.contains(pointer)) {
            return std::nullopt;
        }
        value = &whole.at(pointer);
    } catch (const json::exception&) {
        return std::nullopt;
    }
    json out{{"part", part}, {"nextOffset", nullptr}};
    std::vector<json> leftOut;
    if (value->is_string()) {
        const auto& text = value->get_ref<const std::string&>();
        const std::size_t from = characterStart(text, offset);
        const std::size_t end = from >= text.size() ? text.size() : textEnd(text, from, budget);
        out["value"] = text.substr(from, end - from);
        out["total"] = text.size();
        if (end < text.size()) {
            out["nextOffset"] = end;
        }
    } else if (value->is_structured()) {
        const std::size_t total = value->size();
        json items = value->is_array() ? json::array() : json::object();
        std::size_t used = 2;
        std::size_t i = std::min(offset, total);
        for (auto it = std::next(value->begin(), static_cast<std::ptrdiff_t>(i)); it != value->end(); ++it, ++i) {
            const std::string key = value->is_array() ? std::to_string(i) : it.key();
            const std::size_t size = jsonCharacters(*it) + (value->is_array() ? 1 : key.size() + 4);
            if (!items.empty() && used + size > budget) {
                break;
            }
            used += size;
            json one = size > budget ? firstPart(*it, budget, at(part, key), leftOut) : *it;
            if (value->is_array()) {
                items.push_back(std::move(one));
            } else {
                items[key] = std::move(one);
            }
        }
        out["value"] = std::move(items);
        out["total"] = total;
        if (i < total) {
            out["nextOffset"] = i;
        }
    } else {
        out["value"] = *value;
    }
    if (!leftOut.empty()) {
        out["leftOut"] = std::move(leftOut);
    }
    return out;
}

std::string readAnswerSummary(const json& part) {
    std::string out = fmt::format("part '{}'", part.value("part", std::string{}));
    if (part.contains("total")) {
        out += fmt::format(" of {}", part["total"].dump());
    }
    out += part["nextOffset"].is_null() ? std::string("; there is no more of it") : fmt::format("; go on with offset {}", part["nextOffset"].dump());
    return out;
}

std::string HeldAnswers::keep(json envelope, std::size_t characters) {
    const std::lock_guard lock(mutex_);
    held_.push_back({fmt::format("{}{}", kPrefix, ++made_), std::move(envelope), characters});
    const auto total = [&] {
        return std::accumulate(held_.begin(), held_.end(), std::size_t{0}, [](std::size_t n, const Held& h) { return n + h.characters; });
    };
    while (held_.size() > 1 && (held_.size() > kMost || total() > kMostCharacters)) {
        held_.pop_front();
    }
    return held_.back().id;
}

std::expected<json, std::string> HeldAnswers::read(const std::string& id, const std::string& part, std::size_t offset) const {
    const std::lock_guard lock(mutex_);
    const auto it = std::ranges::find(held_, id, &Held::id);
    if (it == held_.end()) {
        return std::unexpected(fmt::format("'{}' is not kept here: only the last {} large answers you received are. Make the call again if "
                                           "it only reads; a change it made stands",
                                           id, kMost));
    }
    auto out = readPart(it->envelope, part, offset);
    if (!out) {
        return std::unexpected(fmt::format("'{}' has no part '{}': the warning that came with it lists its parts, and an empty `part` "
                                           "is all of it",
                                           id, part));
    }
    (*out)["id"] = id;
    return *out;
}

} // namespace avgen::api
