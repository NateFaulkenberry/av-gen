#include "params/creative_direction.hpp"

#include <algorithm>
#include <cctype>

namespace avgen::params {

namespace {

constexpr std::array<std::string_view, kDirectionFields> kKeys{"world", "mood", "look", "movement", "avoid"};
constexpr std::array<std::string_view, kDirectionFields> kLabels{"World", "Mood and story", "Look", "Movement", "Avoid"};

bool blank(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; });
}

} // namespace

std::string_view directionKey(DirectionField field) { return kKeys[static_cast<std::size_t>(field)]; }
std::string_view directionLabel(DirectionField field) { return kLabels[static_cast<std::size_t>(field)]; }

std::optional<DirectionField> directionFieldNamed(std::string_view key) {
    for (std::size_t i = 0; i < kKeys.size(); ++i) {
        if (kKeys[i] == key) {
            return static_cast<DirectionField>(i);
        }
    }
    return std::nullopt;
}

std::string_view directionStatusName(DirectionStatus status) {
    switch (status) {
    case DirectionStatus::Yours: return "yours";
    case DirectionStatus::Draft: return "draft";
    case DirectionStatus::Empty: break;
    }
    return "empty";
}

std::optional<std::size_t> directionLength(std::string_view text) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        std::size_t n = 0;
        if (c < 0x80) {
            n = 1;
        } else if (c >= 0xC2 && c <= 0xDF) {
            n = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            n = 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            n = 4;
        } else {
            return std::nullopt;
        }
        if (i + n > text.size()) {
            return std::nullopt;
        }
        for (std::size_t k = 1; k < n; ++k) {
            if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80) {
                return std::nullopt;
            }
        }
        i += n;
        ++count;
    }
    return count;
}

std::string directionTextProblem(std::string_view text) {
    const auto length = directionLength(text);
    if (!length) {
        return "the text is not valid UTF-8";
    }
    if (*length > kDirectionLimit) {
        return "the text is " + std::to_string(*length) + " characters; a field holds at most " +
               std::to_string(kDirectionLimit);
    }
    for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if ((u < 0x20 && c != '\n' && c != '\t') || u == 0x7F) {
            return "the text holds a control character";
        }
    }
    return {};
}

DirectionStatus CreativeDirection::status(DirectionField field) const {
    const Entry& e = entry(field);
    if (e.text.empty()) {
        return DirectionStatus::Empty;
    }
    return e.draft ? DirectionStatus::Draft : DirectionStatus::Yours;
}

bool CreativeDirection::empty() const {
    return std::all_of(entries_.begin(), entries_.end(), [](const Entry& e) { return e.text.empty(); });
}

Result<void> CreativeDirection::setByPerson(DirectionField field, std::string text) {
    if (auto problem = directionTextProblem(text); !problem.empty()) {
        return fail("{}: {}", directionLabel(field), problem);
    }
    if (blank(text)) {
        text.clear();
    }
    at(field) = Entry{std::move(text), false};
    return {};
}

bool CreativeDirection::keep(DirectionField field) {
    Entry& e = at(field);
    if (e.text.empty() || !e.draft) {
        return false;
    }
    e.draft = false;
    return true;
}

DirectionDraftOutcome CreativeDirection::applyDrafts(const std::vector<std::pair<DirectionField, std::string>>& drafts) {
    DirectionDraftOutcome out;
    // The whole request is read before anything is written, so one refusal never leaves a half-written field.
    CreativeDirection next = *this;
    for (const auto& [field, given] : drafts) {
        if (status(field) == DirectionStatus::Yours) {
            out.refused.push_back({field, std::string(directionLabel(field)) +
                                              " holds the person's own text; an agent may not change it. Say what you "
                                              "would change in your reply instead."});
            continue;
        }
        if (auto problem = directionTextProblem(given); !problem.empty()) {
            out.refused.push_back({field, std::string(directionLabel(field)) + ": " + problem});
            continue;
        }
        std::string text = blank(given) ? std::string{} : given;
        next.at(field) = Entry{text, !text.empty()};
        out.applied.push_back(field);
    }
    *this = std::move(next);
    return out;
}

CreativeDirection CreativeDirection::restoreKeepingPerson(const CreativeDirection& current, const CreativeDirection& snapshot,
                                                          std::vector<DirectionField>* kept) {
    CreativeDirection out = snapshot;
    for (std::size_t i = 0; i < kDirectionFields; ++i) {
        const auto field = static_cast<DirectionField>(i);
        if (current.status(field) == DirectionStatus::Yours && current.entry(field) != snapshot.entry(field)) {
            out.at(field) = current.entry(field);
            if (kept != nullptr) {
                kept->push_back(field);
            }
        }
    }
    return out;
}

nlohmann::json CreativeDirection::toJson() const {
    if (empty()) {
        return nullptr;
    }
    nlohmann::json out = nlohmann::json::object();
    for (std::size_t i = 0; i < kDirectionFields; ++i) {
        const auto field = static_cast<DirectionField>(i);
        if (status(field) == DirectionStatus::Empty) {
            continue;
        }
        out[std::string(kKeys[i])] = {{"text", entry(field).text},
                                      {"status", std::string(directionStatusName(status(field)))}};
    }
    return out;
}

namespace {

// One field's entry from its JSON, or why not.
Result<CreativeDirection::Entry> readEntry(DirectionField field, const nlohmann::json& value) {
    if (!value.is_object()) {
        return fail("creativeDirection.{} must be an object {{text, status}}", directionKey(field));
    }
    for (const auto& [key, v] : value.items()) {
        (void)v;
        if (key != "text" && key != "status") {
            return fail("creativeDirection.{}: '{}' is not a key it takes (text, status)", directionKey(field), key);
        }
    }
    const auto text = value.find("text");
    if (text == value.end() || !text->is_string()) {
        return fail("creativeDirection.{}.text must be a string", directionKey(field));
    }
    const auto status = value.find("status");
    if (status == value.end() || !status->is_string() ||
        (status->get<std::string>() != "yours" && status->get<std::string>() != "draft")) {
        return fail("creativeDirection.{}.status must be \"yours\" or \"draft\"", directionKey(field));
    }
    CreativeDirection::Entry e{text->get<std::string>(), status->get<std::string>() == "draft"};
    if (auto problem = directionTextProblem(e.text); !problem.empty()) {
        return fail("creativeDirection.{}: {}", directionKey(field), problem);
    }
    if (blank(e.text)) {
        e = {};
    }
    return e;
}

} // namespace

Result<CreativeDirection> CreativeDirection::fromJson(const nlohmann::json& block) {
    CreativeDirection out;
    if (block.is_null()) {
        return out;
    }
    if (!block.is_object()) {
        return fail("creativeDirection must be an object of fields (world, mood, look, movement, avoid)");
    }
    for (const auto& [key, value] : block.items()) {
        const auto field = directionFieldNamed(key);
        if (!field) {
            return fail("creativeDirection: '{}' is not a field (world, mood, look, movement, avoid)", key);
        }
        auto e = readEntry(*field, value);
        if (!e) {
            return std::unexpected(e.error());
        }
        out.at(*field) = std::move(*e);
    }
    return out;
}

CreativeDirection CreativeDirection::fromJsonLenient(const nlohmann::json& block, std::vector<std::string>& problems) {
    CreativeDirection out;
    if (block.is_null()) {
        return out;
    }
    if (!block.is_object()) {
        problems.emplace_back("creativeDirection is not an object; the creative direction was left empty");
        return out;
    }
    for (const auto& [key, value] : block.items()) {
        const auto field = directionFieldNamed(key);
        if (!field) {
            problems.push_back("creativeDirection: '" + key + "' is not a field; it was left out");
            continue;
        }
        auto e = readEntry(*field, value);
        if (!e) {
            problems.push_back(e.error().message + "; the field was left empty");
            continue;
        }
        out.at(*field) = std::move(*e);
    }
    return out;
}

} // namespace avgen::params
