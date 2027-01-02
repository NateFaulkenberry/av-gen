#pragma once

// ADR-3420: an answer an agent can read, however big the thing it asked about.
//
//   - `pageOf`: a list's rows from an offset, as many as fit.
//   - `firstPart`: a value cut to a number of characters, still valid JSON, with what was left out named by its place.
//   - `readPart`: one place in a value, whole when it fits, else a page of it.
//   - `HeldAnswers`: the answers one connection was sent only a part of, kept so that the rest can be read.
//
// A place is a JSON pointer (RFC 6901): "/result/routes/12". Nothing here knows a tool, a job or a session.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <deque>
#include <expected>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::api {

// The characters `value` takes as compact JSON.
[[nodiscard]] std::size_t jsonCharacters(const nlohmann::json& value);

struct Page {
    nlohmann::json items = nlohmann::json::array();
    std::optional<std::size_t> next; // the offset of the first item not sent
};
// The items from `offset`: at most `limit`, and as many as `budget` characters hold, but always one.
[[nodiscard]] Page pageOf(const std::vector<nlohmann::json>& items, std::size_t offset, std::size_t limit, std::size_t budget);

// `value` in at most `budget` characters (about: a wide object of long keys may pass it a little). An object keeps its
// keys where it can, and its warnings, errors and problems before anything else; a list keeps its first items; a long
// text its beginning. Every place something was left out is added to `leftOut` as {part, shown, of}, and of an object with
// few keys gone, `missing`: their names.
[[nodiscard]] nlohmann::json firstPart(const nlohmann::json& value, std::size_t budget, const std::string& place,
                                       std::vector<nlohmann::json>& leftOut);

// The places in `leftOut`, each once: a value cut twice says how much is left of all of it.
[[nodiscard]] nlohmann::json onePerPart(const std::vector<nlohmann::json>& leftOut);

// The value at `part` of `whole`: {part, value, nextOffset, total?, leftOut?}. A list or an object that does not fit comes
// in pages of its items (`offset` counts them), a long text in pages of its characters. Nothing when there is no such place.
inline constexpr std::size_t kPartCharacters = 20'000;
[[nodiscard]] std::optional<nlohmann::json> readPart(const nlohmann::json& whole, const std::string& part, std::size_t offset,
                                                     std::size_t budget = kPartCharacters);

// The tool that reads a part (api/session_tools.cpp), and its one-line answer for what `readPart` gave.
inline constexpr const char* kReadAnswerTool = "session.read_answer";
[[nodiscard]] std::string readAnswerSummary(const nlohmann::json& part);

// One connection's: whoever received the answer is the only one who can read the rest of it.
class HeldAnswers {
public:
    static constexpr std::size_t kMost = 8;
    static constexpr std::size_t kMostCharacters = 8'000'000; // of all of them; the newest is kept whatever its size
    static constexpr std::string_view kPrefix = "answer-";

    // Keeps the envelope, forgetting the oldest when there are too many. Returns its id.
    [[nodiscard]] std::string keep(nlohmann::json envelope, std::size_t characters);
    // `readPart` of a kept envelope, with its id; or why not, in words.
    [[nodiscard]] std::expected<nlohmann::json, std::string> read(const std::string& id, const std::string& part, std::size_t offset) const;

private:
    struct Held {
        std::string id;
        nlohmann::json envelope;
        std::size_t characters = 0;
    };
    mutable std::mutex mutex_;
    std::deque<Held> held_;
    std::size_t made_ = 0;
};

} // namespace avgen::api
